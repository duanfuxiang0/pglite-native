# PGlite 架构对比调研报告：pglite-native（我们） vs 上游 PGlite vs Oliphaunt

> 历史文档，保留当时的设计和测试结论。当前行为以[架构审查](architecture.md)和[回归记录](regress-known-failures.md)为准。

> 调研日期：2026-11-29（同日追加 Oliphaunt 深读）
> 本地代码：`~/pglite`（fork of electric-sql/pglite），其中 `postgres-pglite/` 是 electric-sql/postgres-pglite 的 fork
> 上游 PGlite：GitHub clone 因网络失败，改用 GitHub API + raw 拉取 main 分支材料（原始材料未入库）
> Oliphaunt：git clone 三次均因网络中断（仓库约 78MB），已按备选方案用 codeload tarball 解压到 **`~/work/oliphaunt`**（main 分支源码快照，无 .git 历史；未动 `~/work/pglite`）。本报告对 Oliphaunt 的描述基于实际源码与文档。

---

## TL;DR

**上游「支持其他语言」的实质**：不是原生库、也不是官方 Python/Rust/Swift 绑定。官方跨语言路径是 `@electric-sql/pglite-socket`——把 PGlite 以 PostgreSQL wire protocol 暴露在 TCP/Unix socket 上，任何语言用标准 Postgres 驱动连接；客户端库本身仍只有 TypeScript。官方 Rust/Python 绑定 issue（#470、#226）至今仍 open；PR #842「libpglite」只是 WASM 模块库化重构（仍是 WASM，其提交我们 fork 已包含）。

**Oliphaunt 的实质**：一个独立于上游的单人开源项目（MIT，120 star），把 **PostgreSQL 18.4 原生编译进单个 `liboliphaunt.so`**（与我们同形态！），但会话模型走**真 FE/BE wire protocol**（patch libpq 加 host I/O 回调 + socketpair + 专用 backend 线程），协议保真度 100%；其上长出了 Rust/TS/Swift/Kotlin/React Native/WASIX 全套 SDK。它不是 pglite 的 fork，而是从「在 Rust 里跑 postgres.wasm」的尝试演化成的自研原生路线。

**对我们的核心结论**：Oliphaunt 用独立实现验证了我们「原生 .so 内嵌真 PostgreSQL」路线的正确性和市场需求，但也意味着这个生态位不再是我们独占；它与我们最关键的技术差异是**会话/IO 模型**（真 wire protocol vs 我们的单用户模式 + TEXT hook），这直接决定了协议能力和绑定生态的上限。它的 patch 策略（21 个边缘小 patch）和 host-IO 方案值得我们认真借鉴，甚至可以直接改造我们的 RFC 0007 路线。

---

## 一、我们的架构：pglite-native 一页纸

（依据：`~/pglite/postgres-pglite/pglite-native/docs/architecture.md`、`code-boundary.md`、`build.sh`、`pglite/includes/pglite.h`、`rfcs/`）

### 定位

把 PostgreSQL 17.5 编译成**原生共享库 `libpglite.so`**（当前 `dist/lib/pglite.so` 实测 67MB，带调试符号），形态对标 SQLite：调用方通过 C API 在**同一进程内**打开数据库、执行 SQL、取结果，不起独立 postgres 服务进程。单进程、单实例（同一进程只能打开一个 prefix）、单会话。

### 构建方式（`postgres-pglite/build.sh`，5 步）

1. `./configure --with-template=emscripten ...`（复用 WASM 时代的 emscripten Makefile 模板路径，但实际编译器是 **gcc**，`LDFLAGS_SL=-shared`，产出原生 ELF）
2. 生成 headers
3. `make PORTNAME=emscripten PGLITE_BUILD_MODE=so` 只编译 `.so` 所需组件（跳过 src/bin 等）
4. `make -C src/backend install-pglite` 链接为 `pglite.so` 安装到 `dist/`
5. 跑 `native-tests/`

关键宏：`__PGLITE__`（所有 pglite 改造路径）、`PGLITE_NATIVE_BUILD`（native 与 WASM 的差异点）。

### 代码组织：单编译单元组装

`pglite-native/pg_main.c` 是唯一编译入口，通过 `#include` 内联组装：`src/backend/tcop/postgres.c` + `pgl_mains.c`（单用户会话管理）+ `pgl_initdb.c`（内联 `bin/initdb/initdb.c`）+ `pgl_interactive_one.c` + `pgl_capi.c`（C API，1441 行）+ 若干 `.h`（stubs/tools/os/sjlj）。全部胶水代码约 4000 行。这样所有模块共享 `postgres.c` 的 static 变量（`exec_simple_query`、`MessageContext` 等），避开符号导出问题。PG 上游文件的 patch 面被刻意压小（printtup.c、ipc.c、elog.c、initdb.c 等 6 个文件，见 `code-boundary.md`）。

### 运行时模型

- **单用户模式**：复用 PostgreSQL `--single` 路径，输出走 `DestDebug`。
- **结果传输（Protocol Hook）**：在 `printtup.c`/`debugtup` 注入 `pglite_proto_emit_*` 调用（`src/backend/utils/pglite_proto_hook.c`），把 RowDescription/DataRow/CommandComplete 以结构化 C 回调交给 API 层；全局单例 hook，v1 仅 TEXT 格式。
- **proc_exit 拦截**：`ipc.c` 里用 setjmp/longjmp 把 FATAL/退出转为非本地返回，进程不死。
- **内嵌 initdb**：`popen`/`pclose` 重定向到 `/tmp` 文件，`pgl_initdb_main()` 生成 bootstrap SQL → `BootstrapModeMain()` 执行；once-guard，只能跑一次。
- **错误处理两层**：PG 层 `PG_TRY/PG_CATCH`（`pgl_sjlj.c` 设 `PG_exception_stack`）+ C API 层 `pglite_run_sql_with_hook` 捕获后 `clear_error()` 复位后端状态。
- **存储**：真实文件系统上的 PGDATA（RFC 0011 把 data_dir 与 runtime_dir 拆分）。
- **并发**：无。所有 SQL 同步阻塞执行，重入被显式拒绝（`t_reentrant_exec_rejected`）。

### API 面（`pglite/includes/pglite.h`，124 行）

`pglite_open/close`、`pglite_connect/disconnect`、`pglite_exec`（逐行回调）、`pglite_query/query_ex`（全量结果集）、`pglite_prepare/execute_prepared/statement_close`（SQL 层 PREPARE/EXECUTE 实现，不走 extended protocol）、`pglite_result_*`/`pglite_value_*` 访问器（TEXT only，int/double 由 strtol 系解析）、`pglite_free_error`。opaque handle + `PGLITE_API` 可见性宏，天然适合 FFI。

### 治理与规划

`rfcs/` 0001–0021 已成体系：运行时契约与状态机（0001）、退出/FATAL/非本地返回（0002）、durability（0003）、teardown/reopen（0004）、async/timeout（0005）、shmem 政策（0006）、host ABI（0007）、bootstrap 布局（0008）、native runtime 布局（0011）、native shell（0021，目标 `pglite /path/to/db` + `\dt` 等元命令 + `-c/-f`；目前仓库里只有 2026-03 留下的 `pglite-shell/*.o` 旧产物，shell 源码不在当前树中，属规划中/未完成状态）。`native-tests/` 有 20+ 个独立 C 测试程序覆盖契约。

值得注意：fork 历史里包含上游 `tdrz/libpglite` 分支的提交（`bdf499f rename pglite main to pgl_startup`、`1d88faa more simplifications`），即我们已经吃进了上游 WASM 库化重构的成果。

---

## 二、上游架构：electric-sql/pglite 一页纸（重点：多语言怎么实现的）

（依据：main 分支 README、docs/、`packages/` 树、CHANGELOG、releases、issues/PRs）

### 定位

「WASM 版 Postgres + TypeScript 客户端库」，跑在 **browser / Node.js / Bun / Deno**，gzip 后约 3.7MB。当前 `@electric-sql/pglite@0.6.1`（PostgreSQL **19.0**，2026-11-23 发布）。pnpm monorepo。

### WASM 构建与运行时模型

- 构建分两段：Docker + emsdk 编译 `postgres-pglite` 子模块得到 WASM 产物（`pglite.wasm`、`initdb.wasm`、`pglite.data`——initdb 模板数据目录的打包文件），再构建 TS 包。产物也可从 CI 下载。
- Emscripten **单进程单线程**；复用 PostgreSQL 单用户模式；client 与 WASM 之间通过自定义 `/dev/blob` 设备 + `addFunction` 回调（`pglite_socket_write/read`）搬运 **FE/BE wire protocol 字节流**，协议解析在 TS 侧（`@electric-sql/pg-protocol`）。
- 单连接；`query()`/`exec()`/事务 API；`live queries`（查询订阅）；多 tab 通过 Web Worker。

### 存储层（VFS 抽象，`packages/pglite/src/fs/`）

MemoryFS（默认，全内存）、NodeFS（真实文件）、IdbFS（`idb://`，整库加载进内存、每个 query 后把变更文件刷进 IndexedDB）、OPFS AHP（`opfs-ahp://`，access handle pool，仅 Worker 内）、实验性 MemfsFrontendFS（内存前端 + 可插拔 `StorageBackend`）/ Memfs2OpfsFS。提供 `relaxedDurability` 模式把刷盘异步化。

### 扩展机制（两层）

每个 Postgres 扩展 = **backend 部分**（编译成 WASM side module 的 tarball，`bundlePath`）+ **frontend 部分**（TS glue：`Extension.setup()` 返回 `emscriptenOpts / namespaceObj / init / close`）。官方维护庞大的扩展目录并逐个发 npm 包：pgvector、PostGIS、AGE、pgmq、pgaudit、hypopg、pg_ivm、pgtap、pg_uuidv7、pg_textsearch、pg_repack、pg_partman、pg_hashids、plpgsql_check、ICU 等（2026-11-23 批量发布 0.1.0）。另有 `pglite-tools`（pg_dump）、`pglite-prepopulatedfs`（预填充数据目录加速冷启动）、`pglite-repl`（浏览器 REPL 组件）、react/vue hooks、`pglite-sync`（与 Electric sync 集成）。

### 「支持其他语言」的真相（按机制分三类）

1. **官方：pgwire socket 服务器（唯一正式的跨语言机制）**。`@electric-sql/pglite-socket`（当前 0.3.0）提供 `PGLiteSocketServer` 和 CLI `pglite-server`：把 PGlite 实例以标准 PostgreSQL wire protocol 暴露在 TCP 或 Unix socket 上，**任何语言的标准 Postgres 驱动**（psql、postgres.js、SQLx……）都能连。内置多路复用器支持多并发连接（单连接之上）；不支持 SSL（需 `PGSSLMODE=disable`）；`--run "npm run dev" --include-database-url` 可把 PGlite 当开发期 Postgres 替代品注入 `DATABASE_URL`。另外 0.5.13 起有 `createPgConfig()` 兼容 node-postgres（仍是 JS 生态）。
2. **官方：没有原生多语言绑定**。Rust bindings（issue #470，2024-12 开）和 Python client（issue #226，2024-08 开）至今仍 open。名为 **[DRAFT] libpglite 的 PR #842**（2025-11 开，2026-01 后无更新）做的只是 WASM 模块库化：环境变量从 argv 改走 `ENV`、`pglite main` 改名 `pgl_startup`、不自动调用 main、I/O 回调改名 `pglite_socket_*`——**产物仍是 WASM**，不是原生 .so。（我们的 fork 已包含该分支的提交。）
3. **社区：真正的原生多语言发生在上游之外**，即第三章的 Oliphaunt（另有 `kshcherban/pglite-rust-bindings` 等在 WASI runtime 里跑上游 `postgres.wasm` 的小项目）。

### 上游性能特征

官方 benchmark（M2 MacBook Air）：内存模式下 wa-sqlite 更快，但 PGlite 单行 CRUD 写更快（有 WAL）；瓶颈在 fsync/刷 VFS（IndexedDB/OPFS），故有 relaxed durability。WASM 本身相对原生有固定开销；换来的是浏览器可跑和 3.7MB 分发体积。

---

## 三、Oliphaunt 架构深读（基于 `~/work/oliphaunt` 实际源码）

### 3.1 项目概况与成熟度

- **仓库**：`f0rr0/oliphaunt`，MIT，2025-09-27 创建，main 约 144 个提交，**基本单人项目**（f0rr0 139 个提交 + 两个 release bot）；120 stars / 12 forks / 21 open issues；最近 push 2026-10-27。
- **规模**：约 3400 个文件；227 个 Rust、242 个 TS、78 个 C/H（不含 third-party）、27 个 Swift、30 个 Kotlin 源文件；450+ 个测试相关文件。
- **发布**：release-please 按产品独立发版，最近一轮 2026-10-09：`liboliphaunt-native 0.3.3`、`oliphaunt-swift 0.8.2`、`oliphaunt-kotlin 0.3.3`、`oliphaunt-react-native 0.3.2`、WASIX 系列 0.2–0.3、7 个扩展 artifact 0.3.2。**全部 <1.0**，C ABI 已演进到 v12（源码注释明确 v10/v11 记录不再代表当前 ABI），处于快速演进期。
- **工程化**：Moon 任务图 + affectedness CI + Maestro 移动端 E2E + sealed carrier 校验 + 每产品 `release.toml`；文档密度极高（`src/docs/architecture/`、`src/docs/maintainers/` 下几十篇契约文档，含专门的 PGlite API 对比报告）。
- **PG 版本**：PostgreSQL **18.4**（官方源码 tarball + sha256 pin，`src/third-party/postgres/source.toml`）。

### 3.2 总体结构：两个运行时家族

```
src/
├── native/     原生 PostgreSQL：runtime(C ABI) / rust-bindings / mobile-bindings(UniFFI)
│               / node-addon / broker / postgres-tools / sdks(rust,ts,swift,kotlin,react-native)
├── wasix/      WASIX(Wasmer) PostgreSQL：runtime(单backend) / postmaster(真并发)
│               / browser-host / node-addon / pgwire-server / sdks(rust,ts)
├── query/      运行时无关的查询层（rust + ts，OID 编解码）
├── extensions/ 扩展 catalog/recipes/artifacts（contrib 32 个 + external 7 个）
└── database-resources/  cluster seeds、ICU 数据
```

「native」与「wasix」是两个独立产品家族，不共享运行时实现，只共享词汇表（storage/lifecycle 契约）和物理格式语义；跨家族迁移走标准 pg_dump/restore。

### 3.3 native 家族：liboliphaunt 怎么做的（与我们直接对位）

**构建**（`src/native/runtime/bin/build-postgres18-linux.sh`，1800+ 行）：
1. 下载并校验 PG 18.4 官方 tarball，`postgres/series` 顺序打 **21 个小 patch**（每个 1–13KB）；
2. 经典 `./configure`（`--with-icu --without-llvm ...`）+ `make`，全量对象加 `-fPIC -DOLIPHAUNT_EMBEDDED` 重编；
3. 把 liboliphaunt 自己的 C 源码（`src/native/runtime/src/liboliphaunt_*.c`，约 300KB：archive/tar/fs/protocol/process/static_extensions 等）与**全部 backend objfiles + libpgcommon_srv.a + libpgport_srv.a** 用 `cc -shared -Wl,-z,defs` 链接成**单个 `liboliphaunt.so`**；
4. 覆盖 7 个目标：linux x64/arm64、macos arm64、windows x64、android arm64/x86_64、iOS XCFramework。

**这与我们「单个 .so 内嵌完整 PostgreSQL」的形态完全相同**，但实现路线不同：他们**不**做 `#include` 单编译单元组装，而是正常构建 PG、在链接期收拢所有对象；patch 全部落在边缘边界（libpq、tcop、ipc），不动执行器。

**会话/IO 模型（关键差异）**——patch 0001/0002（合计约 8KB）：
- patch 0001 在 `be-secure.c` 的 `secure_raw_read/write` 和 `pqcomm.c` 里加 `port->oliphaunt_io` host I/O 回调；
- patch 0002 新增 `oliphaunt_embedded_main()`：做 standalone 初始化（`InitStandaloneProcess` → shmem → `InitProcess`），然后创建 **socketpair**、构造 `ClientSocket`、`whereToSendOutput = DestRemote`、发标准 `AuthenticationOk`，进入**正常 PostgresMain 远程协议循环**；backend 跑在 **liboliphaunt 的专用 pthread** 上，前端发 Terminate 时函数返回。
- 结果：**协议路径与真实 PostgreSQL 完全一致**——extended query protocol、参数绑定、binary format、COPY 状态、CancelRequest、ReadyForQuery 边界全部是原生行为。SDK 文档明确「PostgreSQL runs on liboliphaunt's backend pthread」。

**C ABI（`include/oliphaunt.h`，ABI v12）**：刻意**字节级**——`oliphaunt_init/detach/close`（generation-guarded close 防 stale 异步清理杀掉新租约）、`oliphaunt_exec_protocol`（自有响应）、`oliphaunt_exec_protocol_raw_stream`（回调流式 + 有界队列）、`oliphaunt_exec_simple_query`、`oliphaunt_cancel`、物理 `oliphaunt_backup/restore`（含 streaming 变体）、静态扩展注册、`_with_error` 变体（给异步 FFI 调度器用，错误在 native worker 上捕获进调用方存储，避免 TLS 串话）。**类型编解码不在 C 层**，由各语言 SDK 的共享 query 包（`src/query/rust`、`src/query/ts`）按 OID 处理。

**存储与生命周期契约**：managed root = `.oliphaunt.json`（descriptor：schema/engineFamily/pgdata/postgresMajor/physicalFormat）+ `pgdata/`；C 运行时只校验不初始化（不跑 initdb、不认领裸 PGDATA），新 root 由 SDK 用打包的 **cluster seed** 水合（免 initdb 首开）；root 旁路租约锁；物理备份是带 manifest 的 tar，restore 只进新/空目录、原子发布。Direct（进程内）/ **Broker**（SDK 拥有的 helper 子进程，隔离 + 多实例）/ **Server**（打包真 postgres 进程，给连接串）三种模式。

### 3.4 各语言绑定怎么实现

| 绑定 | 机制 |
|---|---|
| **Rust**（`sdks/rust` + `rust-bindings`） | 手写 FFI 直连 C ABI；同步 `Oliphaunt`（direct 调用不排队，PG 在其 backend 线程跑）+ `AsyncOliphaunt`（常驻 owner 线程 + futures）；direct/broker/server 三模式 |
| **TypeScript**（`sdks/ts` + `node-addon`） | Node-API（N-API）addon 直连 native runtime；Promise 形态；broker/server 同 Rust |
| **Swift / Kotlin**（`mobile-bindings`） | **UniFFI 0.32** 生成桥（Rust SDK 之上），Swift async/throwing 工厂、Kotlin suspend 工厂 + 专用串行 owner；Android AAR（16KB page 对齐）、Swift XCFramework |
| **React Native** | npm 包 + 复用 Swift/Kotlin 原生集成 |
| **WASIX TS/Rust**（`wasix/sdks`） | 打补丁的 Wasmer JS host（browser realm / node-api / worker 三种 placement）；Rust 侧 Wasmer 嵌入式 |
| **C/C++/其他** | `liboliphaunt.so` + `oliphaunt.h` 直接用（C ABI 即产品） |

### 3.5 WASIX 家族（对照 PGlite 的 WASM 路线）

- 单 backend 产品 `liboliphaunt-wasix`：PG 18.4 编到 WASIX，patch 掉并发观察者/worker/进程创建，宿主是（打过补丁的）Wasmer；内存 FS 为默认存储。
- **postmaster 产品**（`wasix/postmaster`）：**真并发**——postmaster.wasm 监听 TCP，用 WASIX 的 vfork+execv 为每个连接起一个独立 Wasmer backend 实例，重挂共享内存；这是 PGlite 单连接模型做不到的形态。
- AOT：按平台 crate 分发 wasmer 预编译产物（首跑免 JIT）；发布物是 fail-closed 校验的 zstd sealed carrier。
- `pgwire-server`：把 WASIX 库以 pgwire 暴露（当前单客户端、无 TLS、无 cancel），对标上游 pglite-socket。

### 3.6 扩展、数据资源与工具

- **contrib**：PG18 自带 32 个扩展打成 per-family/per-target carrier（记录每个成员的嵌套路径/字节数/校验和，消费方按需选取）。
- **external**（7 个，独立版本化 artifact）：vector(pgvector)、postgis、pgtap、pg_hashids、pg_ivm、pg_textsearch、pg_uuidv7。
- 桌面经 `$libdir` + `CREATE EXTENSION` 动态加载；**移动端静态注册**（patch 0006 静态扩展 loader + `oliphaunt_register_static_extensions`，首开前注册后不可变）——这是 Apple 平台禁 dlopen 的合规解法。
- cluster seeds（免 initdb）+ ICU 数据独立打包；`postgres-tools` 提供打包的 initdb/pg_dump 等真二进制。

### 3.7 与 PGlite 的关系

不是 pglite fork。仓库里有专门的《PGlite and Oliphaunt public API comparison》（2026-08，对照 PGlite 0.5.4）：目标是让 PGlite 应用可迁移（`query/exec/transaction/execProtocolRaw` 语义对齐），但明确不做 `PGliteInterface` 的结构化实现；listen/notify、结构化 `execProtocol` 是他们自认的缺口。项目前身是作者在 pglite issue #470 下讨论的 pglite-oxide（在 Rust 里跑 postgres.wasm），后放弃 WASM-in-JS 路线转向自研原生 + WASIX 双家族。

### 3.8 风险面（诚实评估）

- **单人项目**，巴士因子 1；120 star 尚属早期关注。
- 全部产品 **<1.0**，C ABI 一年内经 v10→v12， breaking change 是常态。
- WASIX postmaster、iOS/Android 真机 E2E 等重型能力依赖其 CI 持续运转，社区验证少。
- 构建链重（Moon + Bun + Cargo + SwiftPM + Gradle + Maestro），非 JS/Rust 背景的贡献者门槛高。

---

## 四、逐层对比表（三方）

| 维度 | pglite-native（我们） | 上游 PGlite | Oliphaunt |
|---|---|---|---|
| **PG 版本** | 17.5 | 19.0 | 18.4 |
| **产物形态** | 原生 `libpglite.so`（约 67MB 带调试符号）+ `share/` | `pglite.wasm`+`initdb.wasm`+`pglite.data`，gzip 约 3.7MB | 原生 `liboliphaunt.so`（7 平台）+ WASIX carrier + 全套 SDK 包 |
| **构建系统** | `build.sh`：gcc + configure（emscripten 模板）+ make，单编译单元 `#include` 组装 | Docker + emsdk 编 WASM；pnpm/tsup 编 TS | 官方 tarball + 21 patch，`configure && make` 后链接期收拢全部 objfiles；Moon 编排 |
| **PG patch 策略** | 宏隔离的内联修改（6 个上游文件）+ 单编译单元共享 static | 同我们的 WASM 血统（同源 fork） | 21 个边缘小 patch（libpq/tcop/ipc 边界），不动执行器 |
| **会话/IO 模型** | 单用户模式 + `DestDebug` + printtup hook | 单用户模式 + `/dev/blob`，FE/BE 字节流经 TS 解析 | **真 FE/BE 协议**：libpq host-IO 回调 + socketpair + 专用 backend 线程 |
| **协议能力** | TEXT-only 行回调；SQL 层 PREPARE；无 binary/extended/COPY/cancel | 完整协议（TS 侧实现），binary/typed rows、live queries | 完整原生协议：extended、binary、cancel、COPY 状态、ReadyForQuery 边界 |
| **C/宿主 ABI** | `pglite.h`：结构化结果 API（行/列访问器） | 无 C ABI（TS 库） | `oliphaunt.h` v12：字节级 wire protocol + 生命周期/备份/取消，类型层在 SDK |
| **语言生态** | C API，FFI 可用但无官方 binding | 官方仅 TS/JS；跨语言靠 pglite-socket | Rust/TS/Swift/Kotlin/React Native/WASIX/C 官方 SDK（UniFFI + N-API + 手写 FFI） |
| **存储层** | 真实文件系统 PGDATA | VFS：MEMFS/NodeFS/IndexedDB/OPFS-AHP/可插拔 | native：真实 PGDATA（managed root + descriptor + seed 免 initdb）；WASIX：内存 FS/目录/IndexedDB/OPFS |
| **连接与并发** | 单实例单会话，同步阻塞，重入拒绝 | 单连接；socket 模式多路复用（有限） | direct/broker 单会话串行（事务钉住会话）；server 模式正常多会话；WASIX postmaster 真并发多 backend |
| **错误处理** | setjmp/longjmp 拦 proc_exit + 双层 PG_TRY/PG_CATCH | Emscripten runtime 管理 exit | proc_exit guard patch + 协议级恢复（ReadyForQuery 后才允许复用）+ `_with_error` 异步安全变体 |
| **扩展** | 基本无机制（pgtap/pg_ivm/vector 源码遗产） | WASM side module tarball + TS glue，官方目录 20+ | contrib carrier（32 个）+ 7 个独立版本化 external artifact；桌面动态加载、移动端静态注册 |
| **备份/工具** | 无 | dumpDataDir / pg_dump（WASM 工具） | C ABI 物理 backup/restore（manifest tar）；打包 initdb/pg_dump 真二进制 |
| **分发/版本** | 无发布物（本地构建） | npm，0.6.x，成熟发版流水线 | 每产品独立 semver（均 <1.0），npm/crates/Maven/SwiftPM/GitHub carrier |
| **治理/成熟度** | RFC 0001–0021 + 契约测试；个人项目 | Electric 公司背书，社区大 | 单人项目 + 重度工程化 CI；120 star，快速演进 |
| **部署场景** | 原生应用嵌入、本地测试库、调试 shell | 浏览器/local-first/边缘、Node 测试、开发期 PG 替代 | 桌面/移动应用嵌入（Tauri/Electron/RN/iOS/Android）、测试、离线工具 |

---

## 五、结论与建议（修订版）

### 结论（三条）

1. **「原生 .so 内嵌真 PostgreSQL」这条路线被独立验证，但生态位不再独占。** 上游 PGlite 的官方多语言仍然只是 TS + pgwire socket（原生绑定 issue 两年未动）；而 Oliphaunt 已经把我们设想中的终局（一个 C ABI 的 .so + 各语言 SDK + 扩展 artifact + 移动平台分发）做成了 0.x 产品，且工程完成度很高。它的 120 star 说明需求真实存在。我们的差异化从「唯一做这件事的人」变成「另一套实现」，必须回答「为什么选我们」。

2. **与 Oliphaunt 最关键的技术差异是会话/IO 模型，而这一点它明显更优。** 同样把全部 PG 对象链进一个 .so，它用 8KB 的 libpq patch 换来 100% 协议保真（extended protocol、binary、cancel、COPY、标准驱动的全部行为），backend 在独立线程、宿主线程不被阻塞；我们用单用户模式 + printtup hook，被锁死在 TEXT-only、同步阻塞、无 cancel 的 v1 约束里，RFC 0007 想解决的问题它已经在代码里解决了。**谁的路更可持续**：论工程路线，它的 patch 面更小、协议层零自研、升级 PG 只需重打 21 个边缘 patch，长期维护成本结构优于我们「单编译单元 + 内联改造」；论项目风险，它单人、<1.0、ABI 一年三跳，而我们跟着 PG 上游 git 树演进、RFC 契约治理、构建只要 gcc+make。短期内它的路线更健康；我们的可持续性是「简单 + 贴近上游源码树」，这个优势只有在保持小而稳时才成立。

3. **我们仍然独有的资产**：与上游 PGlite 同仓库的 WASM/native 双形态血统（pglite-wasm 就在树里，理论上可一份 patch 双产物）；完全无 Rust/Node 工具链依赖的极简构建；中文开发者场景与自有产品的可控性；以及 RFC 体系下把「嵌入式运行时契约」显式化的治理方式（Oliphaunt 靠文档契约，我们有状态机级的 RFC）。但这些是「护城河候选」，不是现状——现状是功能面全面落后（无 binary、无 cancel、无扩展机制、无发布物、无 shell）。

### 值得借鉴（按优先级，已按「可直接抄」排序）

1. **libpq host-IO 回调方案（Oliphaunt patch 0001/0002，共约 8KB）**：在 `secure_raw_read/write` 加 host 回调 + 嵌入式入口函数走真 PostgresMain 远程协议循环。这可以直接替代/升级我们 RFC 0007 的 host ABI 路线：一次改造同时获得 extended protocol、binary format、参数绑定、cancel 和标准驱动兼容，而不是继续在 printtup hook 上扩展 TEXT 协议。这是本次调研最有价值的单项发现。
2. **Managed root + descriptor + generation-guarded close**（`.oliphaunt.json` 五字段 descriptor、root 校验清单、sibling 租约锁）：与我们 RFC 0004/0011 的方向一致且已产品化，可直接参照其校验规则。
3. **Cluster seed 免 initdb**：首开从打包 seed 水合 PGDATA 而不是跑 bootstrap，冷启动和「initdb 只能跑一次」的老大难一起缓解（上游 prepopulatedfs 同思路）。
4. **物理 backup/restore C API**（manifest tar + 原子发布 + 只进空目录）：嵌入式场景刚需，我们的 API 面完全没有。
5. **扩展的移动端静态注册模式**与 contrib carrier 打包（如果我们未来做移动端）。
6. **上游侧仍值得借鉴**：pgwire socket 服务模式（我们做了第 1 条后几乎免费获得）、relaxed durability 语义。

### 建议的下一步（供决策）

- 短期：把 RFC 0007 的实现路线改为「host-IO + 真协议」（参照 Oliphaunt patch 0001/0002/0009/0014，均为小 patch），printtup hook 保留为兼容层；这是追平协议能力的最短路径。
- 中期：完成 RFC 0021 shell、定义 managed-root descriptor、出一个 strip 后的 release .so + Rust crate（bindgen 到 `pglite.h`）——在 Oliphaunt 尚未覆盖「极简构建 + PG 源码树内演进」叙事前占位。
- 持续：跟踪 Oliphaunt 的版本与 ABI 演进（它若 1.0 且稳定，「与其竞争不如兼容」——例如让我们的 host ABI 与 `oliphaunt.h` 对齐——也是一个选项）；跟踪上游 PG 19 rebase。

### 不确定与未核实事项

- 上游 PGlite clone 失败，上游部分基于 GitHub API/raw 拉取的 main 分支材料（原始材料未入库）。
- Oliphaunt 因网络原因以 tarball 快照落地 `~/work/oliphaunt`（无 .git 历史；用户后续网络好转可 `git clone` 覆盖）。其内容已按实际源码核对（构建脚本、patches、`oliphaunt.h`、各 README/契约文档），但**未实际构建运行**；`liboliphaunt.so` 的实际体积、运行时性能无实测数据。
- Oliphaunt WASIX postmaster、移动端 E2E 的真实稳定性仅依据其文档与 CI 配置判断，未经第三方验证。
- 「用户听说上游支持其他语言」的具体出处未能定位；官方（pglite-socket）与社区（Oliphaunt）两条最可能来源均已覆盖。
- RFC 0021 native shell 的完成度：仓库中仅有 2026-03 的旧 `.o` 产物，无 shell 源码，按「规划中」处理。

---

## 后续（2026-11-30）

本报告的“下一步建议”已被细化并修订为可执行路线图，见
[`plan-2026-11-30-embedded-postgres-v2.md`](./plan-2026-11-30-embedded-postgres-v2.md)。
修订要点：新增对本仓库的实测审计（10,893 导出符号、96 个未解析符号、25 个测试中 3 个失败、263 条编译告警、无有效 perf 数据），
并把“借鉴 Oliphaunt”落到具体的 patch 系列、C API 分层与 Phase 0–4 验收标准上。

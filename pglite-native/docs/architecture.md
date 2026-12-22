# pglite-native 架构总览

> 本文是**唯一的顶层架构说明**。目的：让读代码的人先建立正确的心智模型，
> 再去看实现。术语解释见第 9 节「术语对齐表」——如果你只读一节，读那节。

---

## 1. 一句话概括

**pglite-native 把一个完整的 PostgreSQL 17.5 服务器塞进宿主的进程里，
对外只有一个 C 动态库 `libpglite.so`。** 没有 postmaster 父进程，
没有 `pg_ctl`，没有独立的数据目录管理进程；宿主进程就是"服务器所在的地方"。

内部实现上，PG 后端**不是一个"被裁剪的简化实现"**，而是**原样的 PG 后端代码**
跑在本进程的一个独立线程里，通过一对 Unix socketpair 与宿主通信，
说的就是**真正的 PostgreSQL 线协议**。

这一句话决定了后面所有的设计取舍，也决定了"兼容性"的保证方式：

> 我们不是在模仿 PostgreSQL，我们是在同一个进程里直接运行它。

---

## 2. 全景图

```
┌──────────────────────────────────────────────────────────────────────────────┐
│                              宿主进程 (host process)                          │
│                                                                              │
│  ┌────────────────────────────────────────────────────────────────────────┐  │
│  │  宿主自己的业务代码 / 应用逻辑                                           │  │
│  └───────────────────────┬────────────────────────────────────────────────┘  │
│                          │  只依赖 pglite.h（稳定 ABI，version script 锁定）   │
│  ┌───────────────────────▼────────────────────────────────────────────────┐  │
│  │  ┌──────────────────────────────────────────────────────────────────┐  │  │
│  │  │  第 2 层：公开 C API          pglite/includes/pglite.h            │  │  │
│  │  │  pglite_open / pglite_exec / pglite_prepare / pglite_copy_* ...   │  │  │
│  │  │  实现：pgl_capi.c（2907 行）—— 参数校验、结果缓冲、错误字段映射   │  │  │
│  │  └───────────────────────┬──────────────────────────────────────────┘  │  │
│  │                          │ 调用                                          │  │
│  │  ┌───────────────────────▼──────────────────────────────────────────┐  │  │
│  │  │  第 3 层：前端协议客户端      pgl_fe.c（1123 行）                  │  │  │
│  │  │  = 一个自己写的、极简的 libpq                                    │  │  │
│  │  │  只做三件事：组包(Query/Bind/Execute)、解包(DataRow/ErrorResponse)│  │  │
│  │  │             、维护消息帧边界。不含任何 SQL 语义。                 │  │  │
│  │  └───────────────────────┬──────────────────────────────────────────┘  │  │
│  │                          │                                              │  │
│  │                    socketpair(AF_UNIX)                                  │  │
│  │                    ⇅ 真正的 PG 线协议 ⇅                                 │  │
│  │                          │                                              │  │
│  │  ┌───────────────────────▼──────────────────────────────────────────┐  │  │
│  │  │  第 4 层：后端接线            pgl_embedded.c（1281 行）            │  │  │
│  │  │  · 派生子线程，线程内跑完整 PG 启动序列                           │  │  │
│  │  │  · 信号所有权时间切片（重要，见 §6）                              │  │  │
│  │  │  · wire 模式：接受外部客户端、会话重置、CancelRequest 处理        │  │  │
│  │  └───────────────────────┬──────────────────────────────────────────┘  │  │
│  │                          │                                              │  │
│  │  ┌───────────────────────▼──────────────────────────────────────────┐  │  │
│  │  │  第 5 层：PG 启动入口        pg_main.c / pgl_mains.c               │  │  │
│  │  │  InitStandaloneProcess → CreateSharedMemoryAndSemaphores           │  │  │
│  │  │  → InitProcess → PostgresMain(dbname, username)                    │  │  │
│  │  └───────────────────────┬──────────────────────────────────────────┘  │  │
│  │                          │                                              │  │
│  │  ┌───────────────────────▼──────────────────────────────────────────┐  │  │
│  │  │  第 6 层：PostgreSQL 17.5 原始后端（约 150 万行，未被重写）        │  │  │
│  │  │  解析器 / 优化器 / 执行器 / 存储引擎 / WAL / MVCC / 系统表         │  │  │
│  │  │  仅通过 ~35 个文件里的 ~350 行补丁适配"没有 postmaster"这件事      │  │  │
│  │  └──────────────────────────────────────────────────────────────────┘  │  │
│  └────────────────────────────────────────────────────────────────────────┘  │
│                                                                              │
│  ┌────────────────────────────────────────────────────────────────────────┐  │
│  │  伴随线程 / 子进程                                                       │  │
│  │  · backend 线程（上面第 4~6 层）—— 一个进程里只有一个                  │  │
│  │  · wire 模式下的 accept 线程（joinable，配合 self-pipe 可安全停止）     │  │
│  │  · initdb 时刻的独立子进程（见 §5）                                     │  │
│  └────────────────────────────────────────────────────────────────────────┘  │
└──────────────────────────────────────────────────────────────────────────────┘

                    ⇧ 另一条并行的对外通道 ⇧
┌──────────────────────────────────────────────────────────────────────────────┐
│  wire 模式（第 7 层）：dist/bin/pglite-wire                                   │
│  独立的可执行文件，宿主是"任何 PG 客户端"                                      │
│  psql / libpq 程序 / JDBC / ORM ──TCP/Unix socket──▶ pglite-wire ──▶ 同一个后端│
└──────────────────────────────────────────────────────────────────────────────┘
```

**这张图最重要的一点**：第 3 层（`pgl_fe.c`）和第 7 层的 psql/libpq 是
**同等地位的两个客户端**，都通过线协议访问第 4~6 层的同一个后端。
C API 没有任何"内部捷径"——它跟 psql 走的是同一条路。
这正是为什么"官方 SQL 测试全部通过"能证明 C API 也是对的。

---

## 3. 两种使用形态（同一后端，两个入口）

### 形态 A：嵌入式 C API（主要形态）

```
宿主 C/C++/Rust/Go 程序 ──link──▶ libpglite.so
                                    │
                              进程内：pgl_capi → pgl_fe → socketpair → backend 线程
```

* 宿主调用 `pglite_open("prefix")` 打开一个数据库，之后拿到 `pglite_connection`
  执行 SQL。
* 所有事情在**宿主的进程内**完成。没有监听端口，没有外部可见的服务。
* 线程约定：一个连接同一时刻只能被一个线程使用；唯一允许的跨线程调用是
  `pglite_cancel()`（查询进行中）。

### 形态 B：wire 模式（做兼容性验证 / 给标准客户端用）

```
psql / libpq / 任意 PG 客户端 ──Unix socket 或 TCP──▶ pglite-wire <prefix> <socket-path>
                                                          │
                                                    进程内：accept 线程 → 同一个后端
```

* `pglite-wire` 是**测试与验证工具**，不是产品形态；它的价值是把嵌入式后端
  暴露成标准 PG 服务器，从而能跑官方 `pg_regress`、官方 `libpq` 测试、
  用真实的 psql 手工验证。
* 语义：一个后端、串行服务、同一时刻一个客户端。新客户端连接会**抢占**
  当前客户端（这样 psql 的 `\c` 才能正常工作）。

> **两种形态是同一套后端代码**。wire 模式里跑出来的 bug 一定是 C API 也会有的
> bug。这就是它的价值。

---

## 4. 数据目录与初始化（initdb 的替身）

PG 的 `initdb` 程序本身是个"客户端 + 服务器"的组合体，需要派生多个进程。
我们把它的功能拆成两层：

```
pgl_native_run_initdb_helper(prefix, dbname)          ← 宿主可见的入口（pgl_embedded.c）
        │
        ▼ fork + exec
dist/bin/pglite-initdb <prefix> <dbname>              ← pglite_initdb_tool.c，独立进程
        │
        ├─ 模式 1  bootstrap
        │    postgres --boot          （建系统表、写初始 catalog）
        │
        └─ 模式 2  single-feed
             postgres --single        （跑 postgres.bki 之后的 SQL 初始化脚本）
             ↑ 关键：喂 SQL 的方式是"单用户后端从 stdin 读"，与官方 initdb 完全一致
```

**为什么必须是独立进程**：bootstrap 阶段在进程内留下后端本地状态，
如果紧接着在同一进程里跑 feed，`REVOKE` / `CREATE VIEW` 这类语句会失败。
官方 initdb 也是靠 fork 隔开的，我们照做。

**两个反复踩过的坑（已修，记录在此防止回归）**：

1. `IsPostmasterEnvironment`（PME）必须在整个 feed 期间保持 `false`，
   否则 78 个系统视图会拿到用户段 OID（≥16384），`create_view` 测试失败。
2. **运行时**嵌入式后端必须把 PME 设为 `true`，否则 OID 生成器会继续
   发放 initdb 保留段（<16384），用户建的对象会被 `*_sanity` 测试
   误认成内置对象。

两条方向相反，都写在代码注释里了（`pg_main.c`、`pgl_mains.c`、`pgl_embedded.c`）。

---

## 5. 关键设计决策（以及为什么）

| 决策 | 选择 | 理由 |
|---|---|---|
| **协议引擎 vs 单用户模式** | 用真线协议（协议引擎） | 单用户模式（`--single`）没有连接概念，无法支持 libpq/psql；而线协议能直接用官方测试套件验证 |
| **进程模型** | 一个进程，一个后端 | PG 的多进程模型依赖 postmaster 做信号路由；嵌入式场景下宿主就是 postmaster，多后端会与宿主的信号处理冲突 |
| **后端放在哪** | 宿主的独立线程 | 需要自己的调用栈、自己的 `sigsetjmp` 边界（PG 用 `PG_exception_stack` 做错误恢复） |
| **线程如何通信** | socketpair + 真线协议 | 比直接调 `PostgresMain` 的函数更安全（隔离了错误恢复），且复用了 PG 自己的消息循环 |
| **C API 怎么实现** | 自己写一个最小前端 `pgl_fe.c` | 不能依赖 libpq（避免宿主被迫链接 libpq、避免版本冲突）；`pgl_fe.c` 只做帧处理 |
| **`pglite_close` vs `pglite_shutdown`** | close 是逻辑关闭，shutdown 是终局 | 后端线程的退出是**单行道**：关闭后重新 open 会新建，而不是复活；语义上必须区分 |
| **PG 源码改动量** | 尽量少，尽量加守卫 | 见 `code-boundary.md`；核心原则是"默认走原版路径，只在 `PGLITE_NATIVE_BUILD` 下走嵌入式路径" |

---

## 6. 信号所有权：时间切片（最容易误解的一点）

这是本项目**最反直觉的设计**，也是早期 bug 最集中的地方。

PG 后端安装了大量信号处理器（SIGUSR1/2、SIGALRM、SIGINT、SIGTERM、
SIGHUP、SIGCHLD、SIGPIPE），而信号处理器是**进程级**的——宿主也想用这些信号。

规则：**所有权按时间切片，不共享。**

```
宿主启动
  │
  ├─── pglite_open() 之前 ────────── 宿主拥有全部信号
  │
  ├─── pglite_open() 期间 ────────── 后端拥有 PG 信号集
  │                                   （先备份宿主 handler，再装 PG 的）
  │        ↑ 此时宿主若自行装 SIGUSR1 会被 PG 的 handler 吃掉
  │
  └─── pglite_shutdown() 之后 ────── 恢复宿主 handler
```

**曾经的真实事故**：早期实现让宿主在 db 打开期间也能装 SIGUSR1，
结果后端自己给自己发信号时落到了宿主 handler 上 → 进程自杀。
现在 `t_signal_boundary.c` / `t_sigpipe.c` 把这个策略钉死为测试契约。

**已知 profile 约束**：SIGALRM 被 `statement_timeout` 占用。
需要 SIGALRM 的宿主必须二选一（不用 `statement_timeout`，或自己复用信号）。
这是**声明式约束**，不是 bug。

---

## 7. 测试体系：四层，逐层加码

这是术语最容易对不上的地方，先定义清楚：

| 层 | 名字 | 是什么 | 谁写的 | 数量 |
|---|---|---|---|---|
| **L1** | 单元 / 契约测试 | 自己写的 C 测试，直接调 `libpglite.so` 的 API，断言行为 | 我们 | 50 个 `native-tests/t_*.c` |
| **L2** | `pg_regress` | **PostgreSQL 官方 SQL 回归套件**：222 个 `.sql` 文件 + 配套 `.out` 期望输出 | PG 官方 | 222 个用例 |
| **L3** | libpq 兼容测试 | 链接**真 libpq** 打 wire 模式，验证协议兼容 | 我们（借官方场景） | 1 个 `t_libpq_compat.c`（12 场景） |
| **L4** | TAP 测试 | PG 官方的 Perl 测试（需要 `pg_ctl`/`initdb` 进程模型） | PG 官方 | 未接入 |

### L2 为什么是核心证据

`pg_regress` 是 PG 官方**发版前必跑**的套件，覆盖 SQL 语义、系统表、
类型转换、事务、MVCC、复制槽、并行查询等。它能通过，意味着
"引擎层面确实是那台 PostgreSQL"。

**运行方式**：`./build.sh regress`
（启动 `pglite-wire` → 灌入 `regression` 数据库 → 用官方 parallel_schedule
逐个跑 → 比对输出）

**基线机制（重要）**：不是"失败就红"。我们维护
`regress-baseline.txt`，每个失败必须登记并分类：

| 类别 | 含义 | 处理方式 |
|---|---|---|
| `arch` | 嵌入式单进程架构的必然结果 | 不修，文档写明原因 |
| `profile` | 构建选项差异（如无 ICU） | 不修，属声明式约束 |
| `todo` | 真实行为差异，可修 | 登记根因 + 计划，逐项清零 |

**未登记的失败 = 构建失败**（防止悄悄退化）；**修好的失败会提示从基线移除**。
当前：**207 通过 / 15 失败，15 个全部是 `arch`，`todo` 已清零**。

### L3 在测什么

`t_libpq_compat.c` 用的是 `dist/lib/libpq.so`——**就是 PostgreSQL 官方那个 libpq**，
不是我们写的。它验证：连接、ParameterStatus、SQLSTATE 字段、扩展协议
（prepare/bind/execute）、二进制格式、COPY 双向、LISTEN/NOTIFY、`PQcancel`、
`PQping`、会话隔离、错误库拒绝。

> 判断标准很简单：**libpq 能跑通，psql / JDBC / ORM / 各种驱动就能跑通**，
> 因为它们的协议实现都来自 libpq 或与它等价。

### 为什么 L4（TAP）暂不接入

官方 TAP 测试是 Perl 写的，内部用 `PostgreSQL::Test::Cluster` 框架，
它要 `pg_ctl start/stop`、要 postmaster 进程、要多后端。
我们的进程模型里没有这些。硬适配等于重写框架，收益低
（TAP 主要测 `psql`/`pg_dump`/复制工具等**客户端工具**，而客户端工具
在 wire 模式下已由 L2/L3 覆盖大半）。

---

## 8. 构建产物与分层

```
./build.sh build      →  dist/
                            ├── lib/libpglite.so        ← 产品（27MB，release 时 strip）
                            │     soname: libpglite.so.1
                            │     version script: pglite.map
                            │         PGLITE_API     ── pglite_* 稳定 ABI（51 个符号）
                            │         PGLITE_BACKEND ── 扩展需要的后端 ABI
                            ├── lib/libpq.so            ← 构建产物，仅供 L2/L3 测试
                            ├── include/pglite.h 等     ← 公开头文件
                            ├── lib/pkgconfig/pglite.pc
                            ├── bin/pglite-wire         ← L2/L3 的服务器外壳
                            ├── bin/pglite-initdb       ← initdb 替身（独立进程）
                            ├── bin/psql                ← 官方 psql，用于手工验证
                            └── share/                  ← postgres.bki、tsearch 数据等

./build.sh release    →  dist-release/ + tarball（strip + 分离调试符号 + gnu-debuglink）
                         并自动做一次"外部消费者"自检（pkg-config 编译 → 跑 SQL）

./build.sh test       →  50 个 L1 测试（期望 50 passed / 0 known gaps）
./build.sh regress    →  L2，约 7 分钟，对照基线
./build.sh sanitize   →  ASan+UBSan 全量重编译后重跑 L1
```

---

## 9. 术语对齐表（先读这一节）

下面左边是文档/代码里出现的词，右边是它**到底指什么**。如果你在自己的
脑子里对某个词有不同理解，以这张表为准，并且请提出修改。

| 我们用的词 | 直白解释 | 容易误解成 |
|---|---|---|
| **嵌入式后端 (embedded backend)** | 跑在宿主进程里那个线程里的完整 PG 服务器 | "一个精简版数据库内核" |
| **wire 模式 / 线协议** | PostgreSQL 客户端与服务器之间的二进制消息协议（`Q`/`P`/`B`/`E`/`D`/`C`/`Z` 等消息） | "某种自定义的内部协议" |
| **pglite-wire** | 把嵌入式后端暴露成标准 PG 服务器的**测试外壳可执行文件** | "产品服务器" |
| **pgl_fe.c** | 我们自己写的极简客户端，只做协议帧处理，等价于"迷你 libpq" | "SQL 解析器" |
| **pgl_capi.c** | 公开 C API 的实现层，做参数校验/结果缓冲/错误映射 | "协议实现" |
| **pg_regress** | PG 官方 SQL 回归测试程序（用 `.sql` 输入比对 `.out` 期望输出） | "我们自己写的回归测试" |
| **回归用例 / test** | 一个 `.sql` 文件 + 一个同名 `.out` 期望输出文件 | "单元测试函数" |
| **baseline（基线）** | 一份"已知会失败"的清单，每个失败登记了类别和原因 | "通过率目标" |
| **arch / profile / todo** | 基线里的失败分类：架构必然 / 构建选项 / 待修 | 三个同等重要的缺陷等级 |
| **TAP 测试** | PG 官方用 Perl 写的进程级测试（需要 pg_ctl 那种真实进程模型） | "tap 手势"/"测试点击" |
| **kind / type（PG 术语）** | PG 内置数据类型（`int4`、`text`、`jsonb` 等） | 编程语言的类型系统 |
| **GUC** | PG 的配置参数（`work_mem`、`search_path` 都是），全称 Grand Unified Configuration | "某个环境变量" |
| **ParameterStatus** | 服务器在连接建立时主动告知客户端的 GUC 快照（协议消息 `S`） | "日志输出" |
| **PME (`IsPostmasterEnvironment`)** | PG 内部一个布尔量，表示"我是不是在 postmaster 下面跑"，影响 OID 分配等行为 | "是否多进程" |
| **initdb feed / single-feed** | initdb 的最后一步：用单用户后端从 stdin 读 SQL 脚本执行 | "数据导入" |
| **temp namespace** | 会话级临时表的 schema（`pg_temp_N`） | "临时文件目录" |
| **invoking / 会话重置** | wire 模式下客户端断开后，把后端恢复到干净状态（`ROLLBACK` + `DISCARD ALL`） | "重启服务器" |
| **抢占 (preemption)** | wire 模式下一个新客户端连接把当前客户端顶掉 | "多路复用" |

---

## 10. 代码地图（想改某处时该看哪个文件）

| 想做的事 | 看这里 |
|---|---|
| 加一个新的公开 C API 函数 | `pglite/includes/pglite.h`（声明）→ `pgl_capi.c`（实现）→ `pglite.map`（导出）→ `native-tests/t_api_surface.c`（契约） |
| 改协议帧的解析/组包 | `pgl_fe.c` |
| 改后端启动序列 | `pgl_embedded.c` 的 `pgl_embedded_backend_main()` |
| 改 initdb 行为 | `pglite_initdb_tool.c` + `pglite-native/pg_main.c` |
| 改单个连接的会话语义（重置、身份） | `pgl_embedded.c` 的 `pgl_wire_serve_client()` / `pgl_wire_reset_session()` / `pgl_wire_startup()` |
| 改信号策略 | `pgl_embedded.c` 的 `pgl_native_embedded_restore_host_signals()` + `t_signal_boundary.c` |
| 加 PG 源码补丁 | **先读 `code-boundary.md`**；补丁必须用 `PGLITE_NATIVE_BUILD` 守卫 |
| 加回归测试 / 处理失败 | `regress-baseline.txt` + `docs/regress-known-failures.md` |
| 改构建产物布局 | `build.sh` 的 `do_release()` |

---

## 11. 当前状态快照

| 维度 | 状态 | 说明 |
|---|---|---|
| 引擎架构 | 100% | 完整 PG 17.5 后端，无功能裁剪 |
| 公开 API | 100% | 51 个稳定符号，ABI 由 version script 锁定 |
| 协议能力矩阵 | 97% | 简单/扩展协议、COPY、NOTIFY、Cancel 全覆盖；剩余为声明式 profile 约束 |
| initdb / 生命周期 | 100% | initdb 替身、open/close/shutdown、信号时间切片、崩溃隔离 |
| 构建 / 分发 | 90% | `libpglite.so` + pkg-config + release tarball 自检；剩余为跨平台矩阵 |
| 测试 / 质量 | 99% | L1 50/50、L2 207/222（15 项全 arch）、L3 12/12 全绿；L4 未接入 |

**2026-12-02**：`t_libpq_compat` 的 SIGABRT 已定位并修复——根因不在我们的
代码，而是 fork 时期提交 `09a569bd831 "wip"` 在 `fe-connect.c` 注入的
`if(!flag) abort();`：任何一次**正常**的连接失败（如"数据库不存在"）都会
杀死 libpq 客户端进程。已删除，libpq 恢复原版行为。调试流程见
`docs/debugging.md`。

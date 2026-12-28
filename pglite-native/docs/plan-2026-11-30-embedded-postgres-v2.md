# pglite-native v2 规划：现状审计、深度对比与重架构路线

> 历史文档，保留当时的设计和测试结论。当前行为以[架构审查](architecture.md)和[回归记录](regress-known-failures.md)为准。

> 日期：2026-11-30
> 范围：`postgres-pglite/pglite-native`（纯 C、原生 `libpglite.so`）
> 基线：PostgreSQL 17.5（`configure.ac`），`git describe` = `REL_17_5-89`
> 关联文档：
> - `docs/architecture.md`（现状描述，部分内容已过时）
> - `docs/code-boundary.md`（边界定义，基线仍写着 REL_16_STABLE）
> - `docs/research-2026-11-29-architecture-comparison.md`（三方对比）
> - `rfcs/0001`–`0021`
>
> 本文不是“再写一遍对比报告”，而是回答三个问题：
> 1. 我们现在真实处在什么位置（用可复现的事实，而不是设计意图）；
> 2. 要做到“纯 C + 不牺牲 PostgreSQL 兼容性 + 兼容标准 pg 接口”，架构上必须改什么；
> 3. 从今天到目标，按什么顺序做、每步的验收标准是什么。

---

## 0. 结论摘要（TL;DR）

### 0.1 一句话判断

当前 `pglite-native` 是一个**能跑通基本 SQL 的原型**，但它的会话/结果模型（单用户模式 + `DestDebug` + printtup hook）在架构上**封死了**“完整 PostgreSQL 兼容”这条路。继续在现有 hook 上补 binary、COPY、cancel、protocol，会得到一个越来越像“半个 libpq”的自研协议层，维护成本高于收益。

**正确的下一步不是“把 v1 的功能补全”，而是把引擎的会话模型换成真实的 FE/BE 协议后端**：内部跑真正的 `PostgresMain()` 远程协议循环，宿主通过 socketpair（或 host I/O 回调）+ 专用后端线程与它通信。这样 extended protocol、binary、COPY、cancel、LISTEN/NOTIFY、标准驱动兼容性一次性全部拿到，而不是逐项自研。

这与 2026-11-29 报告对 Oliphaunt 的判断一致，但本文进一步给出**纯 C 的落地方式**和**迁移顺序**。

### 0.2 事实基线（Phase 0 审计时，2026-11-30 上午）

| 项目 | 实测结果 |
|---|---|
| PG 版本 | 17.5（不是 17.9；AGENTS.md 的 “REL_17_9” 与树内版本不一致） |
| 产物 | `dist/lib/pglite.so` 69,305,928 bytes，未 strip |
| 动态导出符号 | **10,893** 个（`nm -D --defined-only`） |
| `DT_NEEDED` | 只有 `libc.so.6`；`libxml2/libxslt/zlib/libm` **没有记录** |
| 未解析符号 | `ldd -r` 报 **96** 个（`xml*`、`deflate*`、`sin/cos/...`），靠宿主可执行文件补 |
| 上游 patch 面 | 相对 `REL_17_5`：`src/pglite/pglite-native/native-tests` 共 **158 文件，+9912/−1263** |
| 胶水代码 | `pglite-native/*.c|*.h` 共 **4,053 行**（单编译单元 `#include` 组装） |
| 测试 | 25 个测试二进制：**22 pass / 3 fail** |
| 失败项 | `t_contract_statement_timeout`、`t_contract_timeout_guc_reject`、`t_contract_close_reopen_isolation` |
| 编译器告警 | 对 native 单编译单元加 `-Wall -Wextra`：**263 条 warning**（含 20 条未知 `#pragma warning`） |
| 性能基线（`-F` 关闭 fsync） | initdb 冷启动 ~148ms；单行 INSERT ~2.56ms/op；`SELECT 1` ~13µs/op；10 万行×2 列结果 ~53ms |
| “性能测试” | `native-example/perf_simple.c` 的 INSERT SQL 本身是错的（`generate_series` 没有 `id` 别名），错误被忽略，输出 COUNT=0 / MAX=null，**至今没有有效性能数据** |

> 说明：`make test` 会过滤掉 `t_contract_*`，所以看起来是绿的；`./build.sh` 会统计全部 `t_*.c`，当前默认构建应当是失败退出。这是“测试诚实性”问题，不是小事。

### 0.3 三个根因（后面所有问题都从这里长出来）

1. **会话模型错位**：`pgl_run_single_user_session_internal()` 走 `--single`，输出目标是 `DestDebug`，结果靠 `printtup.c` 里的 hook 旁路出来。`--single` 是给 initdb/灾备用的调试模式，不是客户端协议模型。它天然没有：extended protocol、binary、portal、COPY 状态机、ReadyForQuery 边界、cancel、notification 队列。
2. **生命周期没有闭环**：`pglite_close()` 只释放句柄，不停止后端、不 `proc_exit_prepare`、不关 PGDATA、不清理锁文件；`pglite_open()` 用 static `initialized` 直接“假装重开”。所以 `close → open` 后 TEMP 表、GUC 会话状态会泄漏（已有测试失败为证）。
3. **构建/ABI 没有产品化**：单编译单元 `#include postgres.c + initdb.c + libpq 片段`，用宏 `FRONTEND`/`PGL_MAIN` 反复切换；`-Wno-*` 关掉一半告警；`.so` 导出 1 万多个符号、缺 `DT_NEEDED`、没有 version script/soname/strip。它能在本机测试里跑，是因为测试程序额外链接了 `-lxslt -lxml2 -lz -lm -rdynamic`，把缺口遮住了。

### 0.4 Phase 0 执行结果（2026-11-30 晚）

Phase 0（止血）+ Phase 0.5（bin 工具链前置）已完成并验证：

| 项目 | Phase 0 前 | Phase 0 后 |
|---|---|---|
| `./build.sh` 默认路径 | 3 个失败（含 close/reopen） | **49 pass / 0 known gap（含 ASan+UBSan 全绿）**（timeout 两项留待协议引擎） |
| 测试套件 | `make test` 过滤 contract，假绿 | `all` 构建全部测试；`build.sh` 显式报告 known gap |
| `.so` 未解析符号 | 96 | **0**（`ldd -r`） |
| `DT_NEEDED` | 只有 libc | **libxml2 / libz / libm / libc** |
| SONAME | 无 | **pglite.so** |
| 链接保护 | 无 | **`-Wl,-z,defs`** |
| initdb | 进程内，post-bootstrap feed 从未执行（缺 `pg_views`/`information_schema`/REVOKE） | **`dist/bin/pglite-initdb` 两阶段 out-of-process**：bootstrap → checkpoint → fresh single-feed 进程 |
| 默认权限 | 跳过两条 REVOKE | **恢复**；`t_security_defaults` 验证 template1/template0/pg_largeobject |
| close → open | TEMP/GUC 泄漏（测试失败） | **`ROLLBACK; DISCARD ALL` 分离执行**，测试通过 |
| fsync | 硬编码 `-F` 关闭 | 默认 `fsync=on`，`PGLITE_FSYNC=off` 显式放松 |
| 假 MD5 认证 | 编译进 `.so` | **删除**（`pgl_interactive_one.c` 移除，仅保留 `clear_error`） |
| `strncmp(..., PATH_MAX)` 越界读 | 有 | 改为 `strcmp` |
| 性能脚本 | SQL 错误、忽略返回、硬编码路径 | 有效：0.42ms/单行 INSERT、0.010ms/SELECT 1、41.8ms/10 万行×2 列；initdb 冷启动 ~1.6s（完整 feed） |

新增文件：
- `pglite-native/pgl_error.c`：只保留 `clear_error()`。
- `pglite-native/pglite_initdb_tool.c`：`--initdb` / `--single-feed` 两阶段 helper。
- `native-tests/t_security_defaults.c`：initdb 默认权限回归测试。
- `native-tests/t_initdb_completeness.c`：验证 pg_views / information_schema / plpgsql / template0 / postgres 全部存在。
- `pglite-native/docs/plan-2026-11-30-embedded-postgres-v2.md`（本文）。

Phase 0 期间发现并修正的两个隐藏前提（原计划未覆盖）：
1. **`dist/bin/initdb` 不可用**：bin 工具链到了系统 libpq；已通过 soname/rpath 修复，并新增 `pglite-initdb` 作为正式 initdb 入口。
2. **bootstrap 的脏页不会自动落盘**：进程内看起来正常，是因为一直活着；一旦换进程读 PGDATA 就是空库。helper 在 bootstrap 后显式 `ShutdownXLOG(0,0)`，再 exec 新的 single-feed 进程。

**Phase 1 首个里程碑（同日）**：真实 `PostgresMain()` 协议引擎已跑通。

- `src/backend/tcop/postgres.c` 的 `PostgresMain`/`PostgresSingleUserMain` 在 native 构建下通过 `PGLITE_EMBEDDED_PROTOCOL` 编译（不再被 `PGL_MAIN` 排除）。
- 新增 `pglite-native/pgl_embedded.c`：standalone 初始化 → socketpair → `pq_init` + `DestRemote` → `PostgresMain()`，跑在专用 pthread 上。
- Terminate 路径在 embedded 下 **返回** 而不是 `proc_exit`，由 `pgl_native_prepare_shutdown()` 做 checkpoint + 直接 `shmdt`/`shmctl(IPC_RMID)`（避免 bootstrap 后的 sinval PANIC）。
- `native-tests/t_protocol_poc.c` 用最小 C FE 验证：startup handshake、Simple Query、错误恢复（SQLSTATE 22012）、**extended Parse/Bind/Execute（text + binary int4）**。
- **FE 客户端已库化**（同日第二步）：新增 `pglite/includes/pglite-protocol.h` + `pglite-native/pgl_fe.c`，提供 `pglite_protocol_open/query_ex/query/close`、列元数据回调、行回调、SQLSTATE、command tag；`native-tests/t_protocol_api.c` 验证简单查询、多行、零行元数据、错误恢复、command tag。
- **FE 客户端自审修复**（同日第三步）：
  - 修掉每行 `calloc/free` 的分配churn：RowDescription/DataRow 缓冲区现在随查询复用（降低 10k+ 行开销）。
  - 修掉 RowDescription 解析的越界读风险：`strnlen` 限界 + `i+18` 检查。
  - 测试补齐：NULL vs 空字符串、bytea 十六进制、1 万行、current_database、零行元数据、command tag。
- **公开 API 默认切协议引擎**（同日第四步）：
  - `pglite_open` 选择协议引擎，`pglite_connect` 启动/复用常驻后端；旧单用户查询路径随后删除。
  - `pglite_query_ex` / `pglite_exec` / `pglite_prepare` / `pglite_execute_prepared` / `pglite_statement_close` 全部走 `pglite_protocol_*`。
  - `pglite_disconnect` 发 `ROLLBACK; DISCARD ALL` 后保持后端常驻；`pglite_close` 只释放句柄，进程退出时 `atexit` 停后端。
  - 新增 `pglite_engine_name()` 诊断；`native-tests/t_protocol_engine_api.c` 验证协议公开 API（结果、exec、prepare、NULL/空串、错误恢复、callback abort 后恢复、close→open）。
  - **验证结果：协议引擎下 30 个测试全部通过（28 pass + 2 known gap）**。
- **旧引擎删除 + cancel/timeout + FE 解析单测**（同日第五步）：
  - 删除 `pglite_run_sql_with_hook`、全部 hook builder、`PGLITE_ENGINE` 开关、`t_hook_guard`；`pgl_capi.c` 1794 → ~1300 行；`pglite_proto_*` 死符号清零。
  - `pglite_cancel()` 通过跨线程 `QueryCancelPending + SetLatch` 实现；`t_cancel_api` 验证运行中查询可被取消且会话可继续。
  - 恢复 native 的真实 timeout 机制（`insert_timeout` 只对 WASM stub）；`statement_timeout` 转正。
  - `transaction_timeout` / `idle_*` / `client_connection_check_interval` 仍无安全支持，改为**显式拒绝**（`set_config_option` 层），`t_contract_timeout_guc_reject` 转正。
  - 新增 `t_fe_parser`：socketpair 喂畸形 RowDescription/DataRow/ErrorResponse，覆盖限界读与 abort 排空。
  - **验证结果：31 个测试全部通过，0 known gap。**
- **Signal boundary**（同日第六步）：
  - 后端启动前保存宿主对 `SIGUSR1/SIGUSR2/SIGINT/SIGTERM/SIGHUP/SIGCHLD` 的 disposition，startup 完成后恢复；`pglite_cancel` 不依赖 SIGINT。
  - 修掉 `StatementTimeoutHandler`/`LockTimeoutHandler` 的 `kill(MyProcPid, SIGINT)`：embedded 下改为直接置 `QueryCancelPending`/`ProcDiePending` + `SetLatch`，避免宿主 SIGINT 被 PG 接管时自杀。
  - `t_signal_boundary` 验证宿主 handler 在 open/connect/query/close 全程不被偷；`statement_timeout` 仍工作。
  - 仍保留：`SIGALRM` 归 `statement_timeout`（宿主若使用 SIGALRM 会冲突），`SIGPIPE` 被后端忽略。
- **COPY OUT / COPY IN**（同日第七步）：
  - FE 实现 `CopyOutResponse/CopyData/CopyDone` 与 `CopyInResponse/CopyData/CopyDone/CopyFail` 状态机。
  - 公开 API：`pglite_copy_out(conn, sql, cb, arg, &err)`、`pglite_copy_in(conn, sql, source, arg, &err)`。
  - 支持 text / CSV / binary（binary 按原始字节透传，签名 `PGCOPY\n\377\r\n\0` 已验证）。
  - `t_copy_api` 覆盖：CSV 导入两段、COPY (query) TO STDOUT、binary 导出、表不存在、消费方 abort、COPY IN 校验错误、source abort、以及 query API 仍显式拒绝 COPY。
  - **验证结果：33 个测试全部通过，0 known gap。**
- **Extended query params API**（同日第八步）：
  - 新增 `pglite_protocol_exec_params()`：Parse/Bind/Describe/Execute/Sync，支持 text/binary 参数、text/binary 结果、NULL 参数、任意引号内容（不再拼 SQL literal）。
  - `t_extended_api` 验证：`$1+$2`、`O'Brien`、NULL、binary int4 参数/结果、错误 SQLSTATE 22P02 后恢复。
  - 公开 `pglite_prepare/execute_prepared` 目前仍走 SQL 层 PREPARE/EXECUTE；下一步可切到该 API。
- **Prepared API 切 extended params**（同日第九步）：
  - `pglite_prepare` 仍用 SQL `PREPARE` 做校验，并保存原始 SQL；`pglite_execute_prepared` 改用 `pglite_protocol_exec_params`（Parse/Bind/Describe/Execute/Sync）。
  - 参数不再经 `quote_literal` 拼 SQL：`O'Brien`、空串、NULL 都按参数传递；错误后同一 statement 可继续用。
  - `pglite_statement_close` 仍 `DEALLOCATE` 服务端名字；后续可优化为复用命名 statement 的 Parse。
- **分批查询 + 多结果集**（同日第十步）：
  - `pglite_query_batch()`：服务端 `DECLARE ... CURSOR` + `FETCH FORWARD N`，逐批回调；支持参数；自带事务，错误/回调 abort 自动 `ROLLBACK`。
  - `pglite_query_all()`：每条语句一个 `pglite_result`，包含 SELECT 结果集和 command-only 结果（command tag）；`pglite_free_results()` 释放数组。
  - FE 新增 `command_cb`（`CommandComplete`），`pglite_protocol_query_ex2/read_response_ex` 暴露。
  - `t_batch_api` 覆盖 10 行/4 批、参数、空结果、abort、SQL 错误、非法 batch size；`t_multi_result_api` 覆盖 3 个 SELECT、CREATE/INSERT/SELECT、错误无部分结果、恢复。
  - **验证结果：36 个测试全部通过，0 known gap。**
- **LISTEN/NOTIFY**（同日第十一步）：
  - FE 解析 `NotificationResponse`（'A'）进队列；`pglite_protocol_notify_poll` 出队。
  - 公开 API：`pglite_notify_listen` / `pglite_notify_unlisten` / `pglite_notify_poll`；查询/执行完成后自动 drain 并调用回调。
  - `t_notify_api` 覆盖 LISTEN → NOTIFY → 回调、quoted channel、UNLISTEN 停止、非法 channel、队列排空。
  - 注意：当前为同会话 LISTEN/NOTIFY；跨会话需要 wire/server 模式。
- **Wire 模式**（同日第十二步）：
  - `pglite_wire_start(conn, socket_path, &err)` 在 Unix socket 上 accept 一个标准客户端，转发 FE/BE 字节到嵌入式 backend；`pglite_wire_stop()` 停止。
  - 启动包由 wire 层处理：trust auth、`AuthenticationOk` + `ParameterStatus` + `BackendKeyData` + `ReadyForQuery`；CancelRequest 无响应关闭。
  - 会话结束后向 backend 发送 Terminate 并排空，保持会话可用。
  - `t_wire_mode` 用最小 FE 客户端验证 startup、simple query、错误后关闭；**psql 实测**：`psql "host=/tmp port=55432 dbname=template1 user=postgres" -c "SELECT 1+1"` 返回 2。
  - 限制：单客户端、串行；psql 需要 socket 路径形如 `.s.PGSQL.<port>`（当前 API 直接接受任意 socket path，psql 兼容需目录/port 映射，后续补便捷入口）。
- **生命周期硬化**（同日第十三步）：
  - **数据目录锁**：`<prefix>/.pglite.lock` + `flock(EX|NB)`，open 获取、terminal shutdown 释放；第二个进程 open 得到明确 "locked by another process"。`t_root_lock` 用 fork 子进程验证。
  - **terminal shutdown**：`pglite_shutdown()` 停后端（Terminate → ShutdownXLOG checkpoint → shmdt/IPC_RMID → join）→ 释放锁 → 恢复宿主信号 → 单程门（本进程不可再 open）。`t_terminal_shutdown` 验证 checkpoint、postmaster.pid 清除、**子进程读到持久数据**。
  - **崩溃检测**：后端线程记录 exited；所有协议入口统一走 `pglite_proto_fail()`，后端死亡 → runtime BROKEN + "embedded backend terminated unexpectedly"，后续调用快速失败不挂死；BROKEN 下 shutdown 仍可用。`t_backend_crash` 用 debug kill 钩子驱动 FATAL/proc_exit 边界。
  - 已知瑕疵：debug-kill 拆除路径仍会打印一条 `PANIC: could not find entry in sinval array`（进程不死、API 正确），proc_exit 回调链在 embedded 线程里未完全清理，列入后续。
  - **验证结果：41 个测试全部通过，0 known gap。**
- **Round A：API 完整性**（同日第十四步）：
  - 结构化错误字段：FE 捕获 severity/detail/hint/position；公开 `pglite_error_sqlstate/message/detail/hint/position(conn)`，操作开始时清空、失败时填充。
  - 二进制取值：`pglite_query_ex2(format=1)`（extended 单语句二进制结果）、`pglite_value_length/bytes`、`pglite_result_column_format`；bytea 原始字节 NUL 安全。
  - prepared 全参数控制：`pglite_param{value,len,format,type_oid}` + `pglite_execute_prepared_params()`；binary 参数/结果 round-trip 验证。
  - **COPY 文件/PROGRAM 安全边界**：`pglite_copy_out/in` 只接受 STDOUT/STDIN（引号感知扫描，拒绝 `TO '/path'`、`FROM '/path'`、`PROGRAM`）；`query_all`/`query_batch` 显式拒绝 COPY（此前会让协议失步甚至挂死——审查发现的真实缺口）。
  - 线程契约写入 `pglite.h`（单连接串行，cancel 例外）。
  - **验证结果：44 个测试全部通过，0 known gap。**
- **Round B：initdb/生命周期完整性**（同日第十五步）：
  - **managed root descriptor**：initdb 成功后原子写入 `pglite.json`（schema/engineFamily/pgdata/postgresMajor/physicalFormat，字节精确）；open 校验 descriptor + PG_VERSION==17 + pg_control 非空 + pg_wal 目录 + base 非符号链接；裸目录/损坏 descriptor/缺失 descriptor 全部明确拒绝（stderr 带原因）。
  - **initdb 失败清理**：fresh initdb 失败时递归删除半成品 `base/`（只删本次创建的），修复原因后可重试成功。
  - **损坏目录**：截断 pg_control → open 阶段快速拒绝，不再等到后端 PANIC。
  - 测试教训：fork 子进程必须在父进程 open **之前**，否则继承 terminal-closed 标志/锁 fd 造成假性通过；descriptor 测试改为两个一次性子进程（close 后锁仍持有，复用同进程会绕过校验）。
  - **验证结果：47 个测试全部通过，0 known gap。**
- **Round C：引擎收尾**（同日第十六步）：
  - **sinval PANIC 根因修复**：旧 `__PGLITE__` patch 在 `SharedInvalBackendInit` 里跳过了 `pgprocnos[]` 注册，而 `CleanupInvalidationState` 未同步 → 退出必 PANIC。修复：注册幂等恢复（保留"不报错 slot 复用"的容错），cleanup 在 embedded 下容忍缺失条目。`t_backend_crash` 现在断言 stderr **无 PANIC**。
  - **SIGPIPE 归还宿主**：加入保存/恢复清单；backend `secure_raw_write`、FE 写、wire 转发、Terminate 全部改 `MSG_NOSIGNAL`——宿主恢复默认 SIGPIPE 后，后端死亡时的 FE 写只会 EPIPE，不会杀进程。`t_sigpipe` 验证 handler 不被偷 + 死后写安全。
  - `set_stack_base()` 加入后端线程启动（栈深检查基准正确）。
  - SIGALRM 政策显式化：`statement_timeout` 保留 SIGALRM，作为 profile 约束写入 `pglite.h`。
  - **验证结果：48 个测试全部通过，0 known gap。**
- **Round D：构建/分发**（同日第十七步）：
  - **version script**（`pglite-native/pglite.map`）：`PGLITE_API`（`pglite_*` 稳定 ABI，`pglite_cancel@@PGLITE_API`）+ `PGLITE_BACKEND`（其余全部，扩展 ABI，随 PG 版本漂移）。
  - **库改名** `libpglite.so`（soname 同步），保留 `pglite.so` 兼容符号链接；`-lpglite` 可用。
  - **头文件安装**：`dist/include/pglite.h` + `pglite-protocol.h`。
  - **pkg-config**：`dist/lib/pkgconfig/pglite.pc`。
  - **`./build.sh release`**：strip（67MB→27MB）+ `objcopy` 分离 debug symbols（`.debug` + gnu-debuglink）+ `dist-release/`（lib/include/bin/share/pc）+ tarball；**自检**：仅用 pkg-config 编译外部 consumer 并跑通 `SELECT`。
  - `t_abi_surface`：dlopen + dlsym 51 个稳定符号 + readelf 校验两个 version node + 头文件/pc 存在。
  - 发现遗留问题：initdb 需要 `$PREFIX/password` 文件（WASM 时代遗产），release 自检暴露；记录在案。
  - **验证结果：49 个测试全部通过，0 known gap。**
- **Round E：质量收尾**（同日第十八步，六项计划完成）：
  - **ASan+UBSan**：`./build.sh sanitize` 全量重编（.so + helper + 测试）跑 49 测试，**0 报告**（leak 检查关闭：PG 内存上下文按设计在退出时统一释放）。踩坑：helper 子进程也需 sanitizer runtime（"ASan runtime does not come first"）。
  - **FE parser fuzz 扩充**：0x7FFF 列数、空 RowDescription、>1GB 消息（新增 1GB 协议上限拒绝）、截断 Notification；全部干净拒绝不崩溃。
  - **password 遗产清除**：initdb 不再要求 `$PREFIX/password`（嵌入式认证由宿主拥有，superuser password 留空 + 本地 trust）。
  - **release 复验**：sanitize 恢复后普通构建 + release 自检再次通过。
  - **验证结果：49 个测试全部通过，0 known gap；ASan/UBSan 0 报告。**

## Round F：接入 PostgreSQL 官方回归测试（2026-11-30 晚）

**目标**：自写测试无法证明"完整数据库"，接入官方 pg_regress（224 个 SQL 测试文件）通过 wire 模式跑真实客户端协议。

**管线**：`./build.sh regress` —— 构建 pg_regress + regress.so + psql，启动 `dist/bin/pglite-wire`（新增工具：嵌入式库→Unix socket wire server），pg_regress `--use-existing --max-connections=1` 串行跑官方 parallel_schedule。

**最终成绩：199 / 222 通过（89.6%），23 个已知失败全部收编基线**（`pglite-native/regress-baseline.txt` + `docs/regress-known-failures.md`），native 49 测试保持全绿。`./build.sh regress` 自动对比基线：任何新增失败 = 构建失败（防回归）；基线内测试转绿会提示移出。

**基线构成**：13 架构性（无并行 worker 的 EXPLAIN 断言 ×11、无 checkpointer 进程、login trigger 不触发）+ 1 profile（无 ICU）+ 9 待修复真实差异（temp 2PC 检查、temp_buffers 单位、GUC placeholder、pg_views 受限误判、jsonpath/encoding 边界、tsdicts、psql 脚本分叉）——每项在 known-failures 文档中有现象/根因/修复方向。

**后半程追加修复**（12-16）：
12. 后端 boot 库名改为可预建 `regression` 库（pg_regress --use-existing 不建库；期望输出含库名字面量，一并修复 create_role/domain/sequence/foreign_data/updatable_views/publication/subscription/dependency 8 项）
13. 移除嵌入式强制 `search_path=public,pg_catalog`（WASM 遗产，导致 deparse/NOTICE 模式限定差异）
14. **`PostgresMain` 声明为 `pg_attribute_noreturn` 而嵌入式 patch 让它 return** → 编译器将调用点之后代码全部按死代码删除，关闭检查点从未执行，每次 shutdown 都是脏关闭（下次 open 走崩溃恢复）。这是本轮最深的一个 bug：代码审查完全看不出来（源码正确），UB 恰好"正常"返回所以表面无恙；最终靠 objdump 反汇编定位。修复后 wire TERM → `DB_SHUTDOWNED` ✓、wire 关闭后单用户 feed ✓
15. 恢复 `ProcessConfigFile`（native）后时区/datestyle 默认值链路：initdb 检测 + `PGLITE_BACKEND_OPTIONS` argv 级默认（RESET 语义正确）
16. 单用户 feed 在脏集群上恢复路径的 timeout FATAL —— 由 14 根治（干净关闭后不再触发）

**过程中发现并修复的真实 bug（官方测试的价值）**：
1. `wasm_common.h` 无条件改名编码函数为 `_private`，libpq 公开符号缺失，psql 无法链接（WASM 遗产，加 guard 修复）
2. wire 模式客户端断开即杀死常驻后端（Terminate 被转发）→ 改为吞掉 X + ROLLBACK/DISCARD ALL 会话重置
3. **信号策略设计错误**：backend 存活期间恢复宿主 SIGUSR1 handler → backend 自发 proc-signal 自杀（ALTER DATABASE SET TABLESPACE 必崩）→ 改为时段所有制并写入 pglite.h 文档
4. psql `\c` 死锁（先开新连接再关旧连接）→ 新连接抢占机制
5. 嵌入式后端默认 boot 进 template1（TEMP 被 REVOKE）→ 默认改 postgres + initdb helper 固定 template1 + wire 校验目标数据库
6. `SET SESSION AUTHORIZATION` 跨会话泄漏（standalone 路径不设 GUC）→ 嵌入式走正常 InitializeSessionUserId
7. wire 会话不应用 pg_db_role_setting（ALTER DATABASE/ROLE SET 失效）→ 会话开始注入
8. PGOPTIONS `-c k=v` 解析 bug（strtok 分词后逻辑错误）
9. wire_stop 与 FE disconnect 竞争后端 socket（偶发死锁）→ joinable accept 线程 + self-pipe 停止机制
10. `ProcessConfigFile` 被 WASM patch 移除 → native 恢复（postgresql.conf 生效）
11. 新增 `PGLITE_BACKEND_OPTIONS` 环境变量传递 postmaster 级 GUC（max_prepared_transactions 等）

**剩余 34 个失败的分类**：
- 并行查询计划（~8）：select_parallel/write_parallel/aggregates/join_hash/incremental_sort/memoize/partition_aggregate/select_distinct —— 单进程无并行 worker，**架构性**
- 多进程/多库（~5）：misc_functions(checkpointer)/publication/subscription/event_trigger_login/stats —— **架构性**
- 待调查（~21）：unicode(ICU?)/create_schema/create_view/updatable_views/psql/guc/plpgsql/temp/domain/sequence/json*/explain/tsdicts/foreign_data/xmlmap/partition_prune/create_table_like/create_role/dependency —— 下轮逐个 triage

**已知保真度差距**：会话内 `RESET <guc>` 回落到 conf/argv 默认而非客户端 startup 包值（stock 的 PGC_S_CLIENT makeDefault 语义）；wire 层无法完全模拟，影响个别测试。

## Round A–E 完成后的最终状态

六项范围（引擎/API/协议/生命周期/构建/测试）**全部收尾**。剩余为显式声明的 profile 约束
（SIGALRM 归 statement_timeout；同进程单 backend；terminal close 单程门），非缺陷。

仍未完成（明确留给 Phase 1 后续）：
- `statement_timeout` / `transaction_timeout` 两项 known gap（需要真协议引擎的 interrupt/cancel 路径）。
- `printtup` hook 仍是主结果通道（Phase 1 切到 `PostgresMain` 后降级为 fallback）。
- 导出符号仍约 10.9k（扩展 ABI 需要；Phase 2 用 version node 分区，而不是隐藏）。

---

## 1. 现状审计（代码质量，按严重度）

### 1.1 P0：会导致错误结果、安全问题或无法交付

| # | 位置 | 问题 | 影响 |
|---|---|---|---|
| P0-1 | `pglite-native/pgl_mains.c:106-116` | `#if FIXME` 在 `__PGLITE__` 下为真，**主动跳过 initdb 的两条安全 REVOKE**（`pg_largeobject`、`template1` 的 CREATE/TEMP） | 新建库的默认权限比标准 PostgreSQL 宽松；这是“兼容性妥协”里最不该有的那种 |
| P0-2 | `pglite-native/pgl_capi.c:877-913` | `pglite_close()` 不停止后端、不执行退出清理；`pglite_bootstrap_engine()` 的 static `initialized` 让 reopen 变成空操作 | close/open 语义错误；TEMP/GUC 泄漏（实测失败）；锁文件/共享内存不释放 |
| P0-3 | `pglite-native/pgl_interactive_one.c:81-211` | 存在一段**假 MD5 认证**：发 `AUTH_REQ_MD5`，但不校验密码，任意密码通过；`pfree(passwd)` 未判空 | 这段 wire 循环目前没接进 C API，但已编译进 `.so` 且导出；一旦接线就是认证绕过 |
| P0-4 | `pglite-native/pgl_capi.c:768` | `strncmp(active_prefix, effective_path, PATH_MAX)`：`effective_path` 可能指向调用方传入的短字符串，按 `PATH_MAX` 读取是越界读 | UB；prefix 比较还可能误判 |
| P0-5 | `dist/lib/pglite.so` 链接 | `-lxslt -lxml2 -lz` 放在 `libpgcore.a` 之前，Ubuntu 默认 `--as-needed` 把它们丢掉；链接没有 `-Wl,-z,defs` | 宿主必须自己链接这 4 个库，否则加载/使用 XML、压缩、数学函数时失败；文档未说明 |
| P0-6 | `pglite-native/pg_main.c:363,386,682` | 单用户 argv 硬编码 `-F`（关闭 fsync） | 默认 durability 被关掉，与 RFC 0003 的承诺矛盾；崩溃可能丢数据 |
| P0-7 | `pglite-native/pgl_capi.c:1021,1083` | COPY 只检查“SQL 文本开头”；`SELECT 1; COPY ... TO STDOUT` 可绕过 | 保护不完整，行为不可预测 |

### 1.2 P1：功能/契约不完整，且已有测试证明

| # | 位置 | 问题 | 证据 |
|---|---|---|---|
| P1-1 | `pglite-native` session/timeout | `statement_timeout` 不生效；`transaction_timeout` 没有显式拒绝 | `t_contract_statement_timeout`、`t_contract_timeout_guc_reject` 失败 |
| P1-2 | `pglite-native/pgl_capi.c` | Prepared statement = SQL 层 `PREPARE name AS ...` + `EXECUTE name(quote_literal(...))` | 没有参数类型、binary、数组/bytea/时间类型语义；和 libpq 不兼容 |
| P1-3 | `pglite-native/pgl_capi.c:466-510` | COPY 只做前缀识别后拒绝；没有 COPY ABI | `t_contract_copy_unsupported` 把“暂时不支持”写成了契约 |
| P1-4 | `pglite-native/pgl_capi.c:1120` | prepared statement 结构分配在全局 `pglite_api_context()`，从不释放 | 每次 prepare 泄漏 |
| P1-5 | `pglite-native/pgl_capi.c` 结果 API | 只有 TEXT；没有 value length、binary、SQLSTATE、detail/hint/position、多结果集 | 无法承载完整 PG 类型体系 |
| P1-6 | `pglite-native/pgl_mains.c:109-110` | `startswith` 的 REVOKE 跳过逻辑是字符串行匹配，注释块/大小写/多语句都可能绕过或误伤 | initdb 脚本一变就失效 |
| P1-7 | `pglite-native/pgl_stubs.h:95` | `select_default_timezone()` 忽略 `share_path`，直接返回 `TZ` | 新建库默认时区是 GMT（测试日志可见），不是系统时区 |
| P1-8 | `pglite-native/pgl_initdb.c:30,45` | `pg_chmod()` 恒返回 0；`sync_pgdata` 是空宏 | 权限/落盘语义与标准 initdb 不同 |

### 1.3 P2：工程质量与可维护性

- **调试代码进产物**：`PDEBUG`/`printf`/`puts` 遍布 `pgl_mains.c`、`pgl_interactive_one.c`、`pg_main.c`；`BREAKV`/`BREAK` 宏直接 `printf` 后 `return`。
- **非标准 pragma**：20 处 `#pragma warning "..."`，GCC 全部忽略（`-Wunknown-pragmas`）。
- **全局符号污染**：`pgl_os.h` 的 `IDB_PIPE_BOOT[PATH_MAX]`、`IDB_PIPE_FP`、`pgl_tools.h` 的 `char tmpstr[1024]`、`pgl_interactive_one.c` 的 `md5Salt` 都是非 static 全局；加上 10,893 个导出符号，宿主链接 libpq/其他 PG 系库时极易符号互撞。
- **构建脚本陈旧**：`native-example/Makefile` 仍引用不存在的 `build-libpglite.sh`（实际是 `build.sh`）；`perf_simple` 不在目标里；`perf_simple.c` 硬编码 `/home/ubuntu/...`；`pglite-shell/` 只有 2026-03 的 `.o`，没有源码。
- **文档与代码不一致**：`architecture.md` 写构建脚本 `build-libpglite.sh`；`code-boundary.md` 基线写 `REL_16_STABLE`；`AGENTS.md` 写 `pglite/REL_17_9`，实际 17.5；根 `README.md` 链接 PG 17 文档但没说 native 的限制。
- **告警策略**：`Makefile.global` 里 `-Wno-declaration-after-statement -Wno-unused-function -Wno-missing-prototypes -Wno-incompatible-pointer-types` 全关；没有 `-Werror`、没有 ASan/UBSan/valgrind 的常规 CI 目标。
- **测试资产**：仓库提交了 `native-tests/` 的二进制和 `.o`；`dist` 是指向 `dist-user` 的软链；测试依赖 `/tmp` 和 `mkdtemp`，没有隔离失败的清理策略。
- **没有 CI**：当前没有任何 workflow 跑 native build/test（`.github/workflows` 是上游 WASM 的）。

### 1.4 值得保留的资产

- `pglite.h` 的 opaque handle + `PGLITE_API` 可见性宏 + 结果访问器，作为 FFI 边界是合理的（需要扩展，但方向对）。
- 26 个 C 测试（含 RFC 0001/0002 的 panic/proc_exit 边界）是真实资产；它们把“嵌入式运行时契约”写成了可执行代码。
- RFC 0001–0011 对状态机、退出语义、durability、teardown 的讨论是清醒的；问题在于**实现没有跟上契约**，而不是契约本身错。
- 单进程、无外部依赖、`gcc + make` 可构建，是相对 Oliphaunt/上游 PGlite 的真实优势，应保持。

---

## 2. 深度对比（在 2026-11-29 报告之上补充）

> 既有报告已经覆盖了“三方一页纸”和 Oliphaunt 的产品面。本节只补充**决定架构走向的差异**，并给出对“纯 C + 完整兼容”的直接含义。

### 2.1 会话/协议层（决定性差异）

| 维度 | 我们（现状） | 上游 PGlite | Oliphaunt native | 标准 PostgreSQL |
|---|---|---|---|---|
| 后端入口 | `--single` 单用户模式 | 单用户模式 + `/dev/blob` | `oliphaunt_embedded_main()` + 真 `PostgresMain()` | `PostgresMain()` |
| 输出目标 | `DestDebug` | 字节流到 JS，TS 侧解析 | `DestRemote` | `DestRemote` |
| 结果通道 | `printtup.c` 注入 hook | FE/BE 字节流 | FE/BE 字节流 | FE/BE 字节流 |
| Extended protocol | 无（SQL 层 PREPARE） | 有（TS 实现） | 有（原生） | 有 |
| Binary format | 显式拒绝 | 有 | 有 | 有 |
| COPY | 显式拒绝 | 有（部分） | 有（协议状态机） | 有 |
| Cancel | 无（RFC 0005 未实现） | 有限 | 有（`oliphaunt_cancel`） | 有 |
| LISTEN/NOTIFY | 未对外 | 有（TS 侧） | 有（协议异步消息） | 有 |
| ReadyForQuery 边界 | 无 | 有 | 有 | 有 |
| 标准驱动兼容 | 无 | 经 `pglite-socket` | 原生 wire | 原生 |

**含义**：这不是“功能多少”的差距，而是“结果模型是不是 PostgreSQL 协议”的差距。只要还在 `DestDebug + printtup` 上做，就要自己实现协议状态机、类型编解码、错误恢复、COPY 状态机——等于重写 libpq 的后端半边。把后端切到 `DestRemote + PostgresMain`，这些全部免费获得。

### 2.2 生命周期/持久性

| 维度 | 我们 | Oliphaunt | 标准 PG |
|---|---|---|---|
| 首次初始化 | 进程内 `#include initdb.c` + `popen` 重定向到临时文件 | SDK 用 cluster seed 水合；C 层**不跑 initdb** | `initdb` 进程 |
| close | 只释放句柄（P0-2） | `detach`（保留后端）/`close`（停后端 + `proc_exit_prepare` + 清理） | backend 退出 |
| reopen | static 标志“假装”重开 | generation-guarded，兼容 reopen 推进 generation | 新 backend |
| PGDATA 校验 | 只检查 `PG_VERSION` 存在 | root + `pgdata` + descriptor + `PG_VERSION` + `pg_control` + `pg_wal` 全量校验 | `pg_controldata` 级 |
| 锁/租约 | 无 | sibling lease + descriptor | postmaster lock |
| 原子发布/备份 | 无 | 物理 backup/restore（manifest tar + 原子发布） | `pg_basebackup` |
| fsync | 硬编码 `-F` 关闭 | 由 SDK/配置决定 | 默认开启 |

**含义**：v2 必须引入“托管根目录 + descriptor + 租约 + 真正的 close/reopen”，否则 embedding 场景的崩溃恢复和数据安全无法承诺。`initdb` 建议移出进程（`fork/exec dist/bin/initdb`），这一步能删掉 `pgl_initdb.c` + `pgl_os.h` 的大部分风险；移动端再考虑 seed 或进程内 initdb。

### 2.3 并发与多实例

| 模式 | 我们 | Oliphaunt | 说明 |
|---|---|---|---|
| 同进程单会话 | 有（全局单例，重入拒绝） | 有（direct） | 都能做，且都应串行化 |
| 同进程多连接 | 无 | 无 | PostgreSQL 后端假设“一进程一 backend”，同进程多 backend 会共享 `ProcGlobal`/shmem，不可行 |
| 多实例 | 无（static 单前缀） | broker（SDK 拥有 helper 子进程） | 用子进程隔离是正确解 |
| 真并发多连接 | 无 | server（真 postmaster） | 用现成的 `dist/bin/postgres` 起服务 |
| 后台 worker/并行查询/autovacuum | 未定义 | 嵌入式 profile 里禁用/收敛 | 必须在 profile 里**显式**定义，不能假装支持 |

**含义**：不要试图在同一个进程里塞多个 PostgreSQL backend。v2 的模式矩阵应该是：
1. `direct`：一进程一 backend、一逻辑会话、串行调用；
2. `wire`：把 direct 的后端通过 Unix socket 暴露给**一个**标准客户端（psql/libpq/ORM）；
3. `server`：直接跑 `dist/bin/postgres`（postmaster），获得标准多连接/并发；
4. `broker`（可选）：SDK 为每个数据库起一个 helper 子进程，实现多实例隔离。

这四种模式共用同一套 `.so` 和同一套协议代码，不需要为“多连接”重写内核。

### 2.4 类型系统与编码

- 我们：值统一是 C 字符串，`int32/int64/double` 由 `strtol/strtod` 解析；没有 length、没有 OID→binary 解码、没有数组/复合/范围/bytea/时间戳时区语义。
- Oliphaunt：C ABI 故意只做**字节级协议**，类型编解码放在各语言 SDK 的共享 query 包（按 OID）；C 层不碰类型。
- 标准 PG：text 与 binary 两套格式，由 `typsend/typreceive` 决定。

**建议**：v2 的 C ABI 分两层：
- **raw protocol 层**（稳定、字节级）：SDK/FFI 直接用，类型问题交给上层；
- **convenience 层**（`pglite_query/prepare/...`）：至少提供 `format`、`length`、`type_oid`、`type_mod`、text/binary 两种取值；不追求在 C 层实现全部 OID 解码。

这样既“不妥协”（协议层完整），又不会把 C 库做成一个类型系统巨石。

### 2.5 安全边界

| 项 | 我们 | Oliphaunt | 备注 |
|---|---|---|---|
| initdb 默认权限 | 跳过两条 REVOKE（P0-1） | 标准 initdb / seed | 必须修 |
| 认证 | C API 无认证；wire 循环假 MD5（P0-3） | 嵌入式由 host 拥有认证；wire 模式可选 | direct 模式可以无认证（同进程信任边界），但**不能发假 MD5**；wire 模式必须真认证或明确“仅本地 trust” |
| COPY 文件访问 | `COPY ... TO '/path'` 可能写服务器文件（只挡了 STDOUT） | 协议层按 PG 语义 + 宿主策略 | 需要 `COPY TO STDOUT` 流式 ABI；文件路径要按 PG 权限模型 |
| 扩展加载 | `dlopen` 可用，但无路径/签名策略 | 桌面动态、移动静态注册 | 见 2.6 |
| 符号冲突 | 10,893 导出 | version script + `-z defs` + 符号清理 patch | 必须收口 |
| 信号 | native 仍可能走 `kill()`（RFC 0005 已指出） | patch 强制 embedded signal boundary（SIGUSR1 等） | 宿主进程不能被 PG 的信号误杀 |

### 2.6 扩展机制

- 我们：`pglite/` 下有 `vector/pg_ivm/pgtap/pg_uuidv7` 源码遗产，`dist/lib` 里有 contrib `.so`，但**没有正式的扩展发现、预加载、静态注册机制**；`CREATE EXTENSION` 是否可用取决于 `$libdir`/`dynamic_library_path` 的偶然配置。
- Oliphaunt：32 个 contrib carrier + 7 个 external artifact；桌面 `$libdir` 动态加载，移动端 patch 静态 loader + `oliphaunt_register_static_extensions`（Apple 禁 `dlopen` 的合规解法）。
- 上游 PGlite：WASM side module tarball + TS glue，官方目录 20+。

**建议**：v2 先做“桌面动态加载 + 扩展目录 + `shared_preload_libraries` 预加载 + 一个 `pglite_extension_register_static()` 接口占位”；移动端等有明确产品需求再做。

### 2.7 构建 / ABI / 分发

| 维度 | 我们 | Oliphaunt | 含义 |
|---|---|---|---|
| PG 基线 | 17.5 源码树 fork，158 文件改动 | 官方 18.4 tarball + 21 个小 patch（共 2,433 行） | 我们的 rebase 成本高一个数量级 |
| 编译单元 | 单 TU `#include postgres.c + initdb.c` | 正常编译 + 链接期收拢全部 objfiles | 单 TU 让 static 共享变容易，但把编译期/宏状态耦合到极致 |
| 产物 | 69MB 未 strip、无 soname、只 NEEDED libc | 7 平台 `.so` + `-z defs` + version script + strip | 我们还不是“可分发产物” |
| 导出符号 | 10,893 | 受控（`oliphaunt_*`） | 必须收口 |
| 平台 | 只验证 Linux x86_64 | linux x64/arm64、macOS、Windows、Android、iOS | 先 Linux，再 macOS/arm64；Windows 需要单独评估 |
| 工具链 | gcc + make（优势） | Moon + Bun + Cargo + SwiftPM + Gradle | 保持“gcc + make”是我们的差异化 |

**建议**：把 `src/` 的上游改动收敛成 `patches/` 系列（像 Oliphaunt 一样），用脚本 apply 到官方 tarball/tag；`pglite-native/` 只保留我们自己的 C 代码。这一步不会立刻减少功能，但会让 17.5 → 17.9/18.x 的升级从“重做 158 文件 diff”变成“重放 20 个小 patch”。

### 2.8 测试 / 工程化

| 项 | 我们 | Oliphaunt |
|---|---|---|
| 单测/契约测试 | 26 个 C 测试，3 个失败 | 450+ 测试相关文件 |
| PostgreSQL regress | 未接入 | 有 |
| CI | 无 native workflow | Moon affectedness + 多平台 |
| Sanitizer/Valgrind | 无常规目标 | 有（至少构建脚本里有痕迹） |
| 基准 | 唯一脚本是错的 | 有 benchmark 目录 + 16 个 SQL |
| 文档 | RFC 体系好，但 architecture/code-boundary 过时 | 几十篇契约文档 |

**建议**：CI 至少四条：`build`、`test`（含 contract）、`asan+ubsan`、`valgrind`。先把“3 个失败”变成“要么修，要么显式 known-fail 并 issue 编号”，不要用 `make test` 的过滤制造绿色。

### 2.9 性能（我们目前没有可信数据）

本次实测（`-F`，无 fsync，单线程）：

- initdb 冷启动：~148ms
- 单行 INSERT：~2.56ms/op（1000 次）
- `SELECT 1`：~13µs/op（1000 次）
- 10 万行 × 2 列结果：~53ms（约 1.9M rows/s，TEXT 路径）

这些数字只能作为“当前基线”，不能对外比较：
- `-F` 关闭了 fsync，和标准 PG 默认不可比；
- 没有和 Oliphaunt/上游 PGlite 在同一机器、同一 SQL、同一 durability 下跑；
- `perf_simple.c` 本身是错的（见 0.2）。

**建议**：v2 先建立一个 **shared benchmark harness**：同一组 SQL（OLTP 点查/写入、聚合、10 万行结果、COPY、事务提交）、同一 durability 档位、输出 JSON。没有这个，任何“比 X 快/慢”都是空话。

### 2.10 升级成本（rebase）

- 我们：17.5 之上 158 文件改动，单 TU 里 `#include` 了 `postgres.c`/`initdb.c`/`libpq` 片段；升级到 17.9/18 需要重新解决每一处上下文冲突，且宏 `FRONTEND`/`PGL_MAIN` 的状态很容易在新版本里变。
- Oliphaunt：21 个小 patch 落在边界（libpq I/O、tcop 入口、ipc 退出、信号、静态扩展），执行器/优化器不动；升级主要是重放 patch + 修上下文。
- 上游 PGlite：跟随自己的 WASM 构建链，升级节奏由 Electric 控制。

**结论**：v2 的“可升级性”必须作为一等目标。patch 越小、越靠边界，越可持续。

### 2.11 我们该学什么、不学什么

**必须学（直接决定成败）**
1. Oliphaunt 的 **host I/O / 真 `PostgresMain`** 路线（patch 0001/0002/0003/0004/0009/0013/0020/0021 是最小集合）。
2. **一进程一 backend** 的诚实模型 + direct/wire/server/broker 四模式，而不是假装同进程多连接。
3. **托管根目录 + descriptor + 租约 + generation-guarded close**。
4. **`-z defs` + version script + 符号清理**，把 `.so` 做成真正的产品。
5. **cluster seed / 免 initdb**（至少作为可选路径），解决冷启动和“initdb 只能跑一次”。

**可以学但不必现在做**
- 物理 backup/restore（先做 `pg_dump` 级/文件级快照；物理备份是 P2）。
- 移动端静态扩展注册（等移动产品立项）。
- WASIX/postmaster 家族（与我们纯 C 原生路线无关）。

**不要学**
- 不要为了“多语言 SDK”在 C 层实现类型系统；C 层只做协议。
- 不要为了“同进程多连接”去改 PostgreSQL 的 `ProcGlobal`/shmem 假设。
- 不要继续扩 `printtup` hook 去模拟协议；那是把临时方案当终局。

---

## 3. 目标架构 v2（纯 C，零协议妥协）

### 3.1 设计原则

1. **协议即边界**：宿主看到的是 PostgreSQL FE/BE 字节流（或它的结构化封装），不是自研的 TEXT hook。
2. **一进程一 backend**：PostgreSQL 的假设不挑战；多实例用子进程，多连接用 postmaster server 模式。
3. **纯 C、无额外运行时**：只依赖 libc + 可选 zlib/libxml2/libxslt（与 PG 配置一致）；不引入 Rust/Node/C++。
4. **不静默降级**：不支持的服务器特性（并行查询、walsender、TLS-in-process 等）必须在 profile 里声明并显式拒绝/禁用，不能“注册了但永不触发”。
5. **可升级**：上游改动收敛为边界 patch 系列；自有代码只在 `pglite-native/`。可行性已验证：当前 `postgres.c` 相对上游仅 15 行 diff、`pqcomm.c` 仅 4 行、`be-secure.c` 仅一处 include；唯一的重灾是 `ipc.c`（216 行，proc_exit 拦截），而这恰好是新方案本来就要重写的部分。
6. **可分发**：受控符号版本（见 3.8 勘误）、soname、`DT_NEEDED`、strip 后的 release artifact、pkg-config/CMake。

### 3.2 总体结构

```
┌──────────────────────────────────────────────────────────────┐
│ Host process (C / C++ / Rust FFI / Python ctypes / ...)      │
│                                                              │
│  pglite.h (convenience)          pglite_protocol.h (raw)     │
│        │                                  │                  │
│        └──────────┬───────────────────────┘                  │
│                   ▼                                          │
│         libpglite frontend (C)                               │
│         - StartupMessage / trust-or-hba auth                 │
│         - Parse/Bind/Describe/Execute/Sync                   │
│         - COPY in/out, notifications, cancel                 │
│         - result records / error fields                      │
│                   │                                          │
│           socketpair(AF_UNIX, SOCK_STREAM)                   │
│                   │                                          │
│         embedded backend thread (pthread)                    │
│         - oliphaunt-style embedded entrypoint                │
│         - InitStandaloneProcess + shmem + InitProcess        │
│         - MyProcPort = pq_init(&client_sock)                 │
│         - whereToSendOutput = DestRemote                     │
│         - PostgresMain(dbname, user)                         │
│                   │                                          │
│         PostgreSQL 17.x backend (same .so)                   │
│         planner/executor/catalog/WAL/...                     │
└──────────────────────────────────────────────────────────────┘
```

关键点：
- **socketpair 而不是纯内存回调**：`pq_flush/pq_recvbuf/epoll/latch` 全部走真实 fd，行为与网络连接一致；不需要在 `be-secure.c` 里加 host I/O 回调也能工作（回调方案作为可选优化，便于零拷贝/无 fd 平台）。
- **启动握手有两种实现，推荐统一成一种**：
  - Oliphaunt 风格：嵌入式入口直接 `AUTH_REQ_OK`，不读 StartupMessage；FE 直接进入查询消息。实现最短，但 direct 与 wire 是两套启动路径。
  - 推荐：嵌入式入口也走 `ProcessStartupPacket()` + `ClientAuthentication()`（direct 用 trust，wire 用 `pg_hba.conf`），然后 `PostgresMain(port->database_name, port->user_name)`。这样 direct 和 wire 共用同一套握手，`psql` 无需特殊处理，代价只是 FE 多实现一个 StartupMessage（几十行）。
- **后端线程**：宿主线程不被 SQL 阻塞；`pglite_cancel()` 可以在另一个宿主线程安全地置 `QueryCancelPending` + `SetLatch`。
- **FE 客户端是我们自己的 C 代码**：只实现协议编解码（约 1–2k 行），不实现 SQL/类型系统；这比继续扩 hook 更小、更正确。

### 3.3 模式矩阵（同一套代码）

| 模式 | API | 连接数 | 并发 | 用途 |
|---|---|---|---|---|
| `direct` | `pglite_open()` + `pglite_query()` / `pglite_exec_protocol()` | 1 | 串行（mutex） | 嵌入式应用、测试、CLI |
| `wire` | `pglite_server_start_unix(path)` | 1（同一时刻） | 串行 | 让 psql/libpq/ORM 连本地 socket |
| `server` | 启动 `dist/bin/postgres`（postmaster） | 多 | 真并发 | 开发替代、需要多连接 |
| `broker`（可选） | SDK 起 helper 子进程 | 每 DB 1 | 进程隔离 | 多实例/崩溃隔离 |

**明确不在 profile 内**：同进程多 backend、进程内 TLS、进程内 walsender/逻辑复制、进程内 parallel query/background worker（可禁用或退化，但必须显式）。

### 3.4 引擎层改动（patch 系列，目标 < 10 个文件 / < 800 行）

参照 Oliphaunt，最小集合：

1. `src/backend/tcop/postgres.c`：新增 `pglite_embedded_main(argc, argv, dbname, user, io)`，做 standalone 初始化、socketpair、`pq_init`、`DestRemote`、`AUTH_REQ_OK`、`PostgresMain()`。
2. 同上：`PostgresMain()` 在 embedded 下遇到 `Terminate` 返回而不是 `proc_exit(0)`。
3. `src/backend/storage/ipc/ipc.c` + `src/include/storage/ipc.h`：embedded 的 `proc_exit` guard + `proc_exit_prepare` 清理包装。
4. `src/include/tcop/tcopprot.h` / `backend_startup.h`：去掉 embedded 下错误的 `pg_noreturn`。
5. `src/backend/libpq/pqcomm.c`：embedded 下跳过 postmaster death wait event（standalone 没有 postmaster）。
6. `src/backend/storage/ipc/waiteventset.c`：embedded 用 self-pipe 而不是 signalfd，允许跨线程 cancel（Oliphaunt patch 0021）。
7. `src/port/pqsignal.c` + `src/include/port.h`：embedded signal boundary，保护宿主的 SIGUSR1 等。
8. `src/backend/utils/init/postinit.c` / `miscinit.c`：standalone 下的 `InitPostgres`/GUC/`search_path` 适配（按需）。
9. 可选：`src/backend/libpq/be-secure.c` + `pqcomm.c` 的 host I/O 回调（用于无 fd 平台/零拷贝）。
10. initdb：**不再内联**。桌面用 `fork/exec dist/bin/initdb`；移动端用 seed 或单独评估。

与现状相比，这会**删除**：
- `pgl_mains.c` 的单用户会话状态机（约 300 行）；
- `pgl_initdb.c` + `pgl_os.h` 的 `popen` 重定向（约 150 行）；
- `pgl_interactive_one.c` 的假认证/半成品 wire 循环（约 400 行）；
- `printtup.c`/`dest.c` 的 hook 注入（可保留为 fallback，但不作为主路径）。

### 3.5 前端/API 层

**A. raw protocol API（新增，稳定）**

> 注意：如果采用 3.2 推荐的“统一 StartupMessage”方案，`pglite_conn_open()` 内部会完成 StartupMessage/Auth/ReadyForQuery；raw API 只暴露“连接已就绪之后”的查询消息，避免 SDK 重复实现握手。

```c
typedef struct pglite_conn pglite_conn;

typedef struct pglite_config {
    uint32_t abi_version;
    const char *path;          /* managed root */
    const char *dbname;
    const char *username;
    const char *options;       /* PGOPTIONS */
    uint32_t flags;            /* durability / read-only / ... */
} pglite_config;

int  pglite_conn_open(const pglite_config *, pglite_conn **out);
int  pglite_conn_close(pglite_conn *);
int  pglite_conn_cancel(pglite_conn *);

/* 原始 FE/BE 消息；宿主/SDK 自己解析 */
int  pglite_exec_protocol(pglite_conn *, const void *req, size_t len,
                          pglite_response *out);
int  pglite_exec_protocol_stream(pglite_conn *, const void *req, size_t len,
                                 pglite_stream_cb cb, void *arg);
```

**B. convenience API（保留 `pglite.h`，向后兼容）**

现有函数签名不变，内部改为走协议；新增：

```c
/* 值 */
pglite_value_format(...);      /* text/binary */
pglite_value_length(...);      /* bytes, 允许嵌入 NUL */
pglite_value_bytes(...);       /* binary 安全 */
/* 错误 */
pglite_result_sqlstate(...);
pglite_result_severity(...);
pglite_result_detail(...);
pglite_result_hint(...);
pglite_result_position(...);
/* 结果集 */
pglite_result_count(...);      /* 多语句时结果集个数 */
pglite_result_at(...);
/* COPY */
pglite_copy_out(...);          /* 流式回调 */
pglite_copy_in(...);           /* 流式写入 */
/* 通知 */
pglite_notify_poll(...);       /* generation-scoped 队列 */
```

**C. 标准接口**

- `pglite_server_start_unix(path)`：在 Unix socket 上 `listen/accept`，把 **accept 到的 fd 直接当作 `ClientSocket`** 交给 embedded entrypoint（替代 socketpair 那一端），`psql`/libpq 直连后端线程。零代理代码，CancelRequest/BackendKeyData 原生生效。注意：trust 认证下本机任何进程都能连，必须文档化并可配置 `pg_hba`。
- `pglite-server` CLI：`pglite-server --data DIR --socket PATH`，内部用同一 `.so`。
- 多客户端：`dist/bin/postgres -D DIR`（postmaster）即可，不需要我们重写。

### 3.6 生命周期/存储

- **managed root**：
  ```
  <root>/
    pglite.json          # schema/engineFamily/pgdata/postgresMajor/physicalFormat
    pgdata/              # 真正的 PGDATA
  ```
  `pglite_open()` 校验 root、descriptor、`PG_VERSION`、`global/pg_control`、`pg_wal`；不认领裸 PGDATA。
- **租约**：root 旁的 sibling lock（`flock`/`O_EXCL`），防止两个进程同时打开。
- **generation**：每次成功 open 推进 generation；`close` 后旧 handle/statement/result 全部失效（已有 `generation` 字段，需补全语义）。
- **close 的两种语义（2026-11-30 审核勘误，原方案有误）**：
  PostgreSQL 后端在进程内**无法可靠地二次启动**（GUC/MemoryContext/shmem/LWLock/信号/locale 全是进程级全局态）。Oliphaunt 的实际做法是唯一被验证过的模型，我们必须照搬：
  - **逻辑 close（detach）**：后端线程保持常驻。detach 时发送 `ROLLBACK`（若在事务中）+ `DISCARD ALL` 重置会话（释放 prepared statements、临时表、游标、会话 GUC——恰好满足 `t_contract_close_reopen_isolation` 的“TEMP/GUC 不泄漏”要求），然后标记 logical_active=false、推进 generation、释放租约。
  - **reopen**：校验 config 与常驻 runtime 匹配（root/identity/extensions），推进 generation，复用同一后端线程与同一会话连接。**不是**重启后端。
  - **terminal close**：发 `Terminate` → join 线程 → `proc_exit_prepare` 清理 → 释放租约。这是**单程门**：本进程内不得再 open（API 显式报错），文档要求调用方重启进程。
  - 若 detach 时无法确认会话干净（例如备份模式未退出、协议失同步），自动升级为 terminal close。
- **durability**：由配置决定 `fsync/synchronous_commit`；默认对齐 PostgreSQL（开启），`relaxed` 是显式选项。

### 3.7 扩展

- 桌面：`$libdir` + `dynamic_library_path` + `shared_preload_libraries`；`CREATE EXTENSION` 走标准路径。
- 打包：把 contrib 和 external（vector/pg_ivm/pgtap/pg_uuidv7/...）作为独立 artifact，记录版本/校验和。
- 移动端（后续）：`pglite_register_static_extension(name, init_fn)`，在 backend 启动前注册。
- 明确：扩展必须用**同一份 PG 头文件/ABI** 编译；文档给出 `pg_config`/`pkg-config` 路径。

### 3.8 构建/分发

- `build.sh` 目标拆分：`engine`（PG + patch）、`lib`（`.so`）、`cli`、`tests`、`bench`、`package`。
- 链接：`-Wl,-z,defs -Wl,--no-undefined`；`-lxslt -lxml2 -lz -lm` 放在 `libpgcore.a` **之后**（或用 `--no-as-needed`）；记录 `DT_NEEDED`。
- 导出（2026-11-30 审核勘误，原“只导出 pglite_*”不可行）：**动态加载扩展要求 .so 导出全部 backend 符号**（扩展里的 `palloc/heap_insert/...` 运行时从宿主 .so 解析；Oliphaunt 的扩展干脆用 `-Wl,-z,defs -loliphaunt` 在链接期钉死）。因此正确策略是：
  - backend 符号保持导出（这是扩展 ABI 的一部分，不是泄漏）；
  - 用 version script 把符号分成两个 version node：`PGLITE_API`（`pglite_*`，承诺稳定）与 `PGLITE_BACKEND`（PG 内部符号，随 PG 版本漂移，不承诺稳定）；
  - 符号互撞风险（宿主同时链接 libpq/其他 PG 系库）用 Oliphaunt patch 0017（dynahash 等冲突符号命名空间化）按需收编，而不是隐藏符号。
- 产物：`libpglite.so.<major>` + soname + `.a`（可选）+ `pglite.h` + `pglite.pc` + `pglite-config.cmake`。
- release：`strip -g` 后的大小单独报告；保留 `-g` 的 debug 包。
- 平台：先 Linux x86_64/arm64；macOS 需要 `-undefined dynamic_lookup` 的替代（`-z defs` 不适用）单独处理；Windows 后置。

---

## 4. 兼容性矩阵（v2 目标）

> “兼容”定义为：**同一 SQL/协议输入，得到与标准 PostgreSQL 17.x 相同的结果和错误语义**；不是“字段名一样”。
>
> 进程级限制（审核补充，不属于“妥协”而是物理约束）：一进程一 backend 生命周期；terminal close 后本进程不可再 open；同进程多连接不存在。这些必须在 profile 文档与 API 错误信息里显式表达。

| 能力 | v1 现状 | v2 目标 | 验收方式 |
|---|---|---|---|
| Simple Query | 有（单用户） | 有（真协议） | psql `-c`、多语句 |
| Extended Query | 无 | 有 | libpq `PQexecParams`、pipeline |
| Binary params/results | 无 | 有 | `PQexecParams` + format=1 |
| Prepared statements | SQL 层 | 协议级 | `PREPARE/EXECUTE` + libpq |
| Portals/cursors | 部分 | 有 | `DECLARE/FETCH`、`Execute(max_rows)` |
| COPY TO/FROM STDOUT/STDIN | 拒绝 | 有 | `\copy`、libpq `PQputCopyData` |
| LISTEN/NOTIFY | 未对外 | 有 | 两个连接（wire 模式）或同连接异步消息 |
| Cancel | 无 | 有 | 长查询 + `pglite_cancel`/`PQcancel` |
| statement_timeout | 失败 | 有 | `t_contract_statement_timeout` |
| SQLSTATE/detail/hint | 无 | 有 | 错误字段断言 |
| 多结果集 | 部分 | 有 | 多语句返回列表 |
| 事务/回滚/保存点 | 有 | 有 | 现有测试 + regress |
| 扩展 | 偶然 | 标准 `CREATE EXTENSION` | vector/pg_ivm/pgtap |
| 备份/恢复 | 无 | `pg_dump` + 物理 backup（P2） | 往返测试 |
| 标准客户端 | 无 | psql/libpq/ORM | wire 模式 |
| 多连接并发 | 无 | server 模式 | `pgbench -c` |
| 并行查询/后台 worker | 未定义 | 显式禁用或 server 模式 | profile 文档 |
| 复制/walsender | 无 | 不在 profile（server 模式可选） | 文档 |

---

## 5. 路线图

> 时间按“1 名全职 C 工程师 + 现有代码基础”估算；并行投入可压缩。每阶段结束都必须能 `./build.sh` 绿 + 产出可复现报告。

### Phase 0（约 1 周）：止血与可观测性

**目标**：让“当前到底是什么状态”变成可信数据，消灭“假绿”。

- [ ] `./build.sh` 默认路径必须绿：3 个失败测试要么修，要么标记 `KNOWN_FAIL` 并写 issue/原因；`make test` 不要靠过滤 contract 制造绿色。
- [ ] 修 P0-5：链接顺序 + `-Wl,-z,defs`；`readelf -d` 必须出现 `libxml2/libxslt/zlib/libm`；宿主只链 `pglite.so` 也能跑。
- [ ] 修 P0-1：恢复 initdb 的两条 REVOKE；加测试断言 `has_database_privilege('public','template1','CREATE') = false` 等。
- [ ] 修 P0-4：`strcmp`；加 ASan 用例。
- [ ] 删/隔离 P0-3：假 MD5 认证循环要么删除，要么 `#if 0` + 明确“未接线”；绝不能留在导出路径里。
- [ ] 去掉 `-F` 硬编码（P0-6）：durability 变成配置，默认对齐 PG。
- [ ] 修 `perf_simple.c` 的 SQL + 加返回值检查；建立 `bench/` 统一脚本（JSON 输出）。
- [ ] 建立 CI：Linux x86_64 的 build/test/asan/ubsan/valgrind 四条；`-Wall -Wextra` 对 `pglite-native/` 开 `-Werror`（上游 PG 文件保持现状）。
- [ ] 清理：调试 `printf`、`#pragma warning`、未使用全局、`native-tests` 二进制入库、`pglite-shell/*.o`。

**验收**：CI 全绿；`ldd -r` 0 未解析；`./build.sh` 0 失败；一页纸性能基线（含 fsync 开/关）。

### Phase 0.5（约 1 周，可与 Phase 1 并行）：bin 工具链修复（新增，审核发现的隐藏前置）

**发现**：`dist/bin/initdb` 当前**无法独立运行**——它链到了系统 `/lib/x86_64-linux-gnu/libpq.so` 而不是我们自己的 libpq/libpgcommon，运行即报 `undefined symbol: pg_printf`（实测）。`dist/bin/postgres --version` 正常。Phase 2 的“initdb 移出进程”和“pg_dump 备份”都建立在这些二进制可用之上。

- [ ] 修 `src/bin/*/Makefile` 的 PORTNAME=emscripten 链接规则：bin 工具必须链接树内 `libpq/libpgcommon/libpgport`，不得解析到系统 libpq。
- [ ] `dist/bin/initdb -D <dir>` 独立跑通（含 `--no-sync`）；`dist/bin/pg_dump` 对一个已有 PGDATA 导出成功。
- [ ] 这两个二进制加入 CI 冒烟测试。

**验收**：干净环境下 `dist/bin/initdb` + `dist/bin/pg_dump` 可用；这是 Phase 2 的硬前置。

### Phase 1（约 3–4 周）：协议引擎（架构拐点）

**目标**：跑通“真 `PostgresMain` + socketpair + 后端线程”，C API 内部改走协议。

- [ ] 引入 patch 系列（3.4 的 1–7），先在一个独立分支验证：`pglite_embedded_main()` 能启动、`psql` 能通过 socketpair 连上（先用测试 harness 当 FE）。
- [ ] 后端线程 + 生命周期：`pglite_open` 启动、`pglite_close` Terminate/join/清理；`proc_exit` guard；`FATAL/PANIC` 回到宿主。
- [ ] 实现 C FE 客户端：startup、ParameterStatus、BackendKeyData、ReadyForQuery、ErrorResponse、NoticeResponse、NotificationResponse。
- [ ] Simple Query 路径先替换 `pglite_query/exec`，保持现有 API 行为；再加 extended：Parse/Bind/Describe/Execute/Sync/Close。
- [ ] binary format + `pglite_value_bytes/length/format`；SQLSTATE/detail/hint。
- [ ] COPY TO/FROM STDOUT/STDIN 流式回调；`pglite_copy_out/in`。
- [ ] `pglite_cancel()`：跨线程置 `QueryCancelPending` + `SetLatch`（用原子/锁，避免 Oliphaunt 那种裸写）。
- [ ] `statement_timeout` 真实生效；`transaction_timeout` 等 unsupported GUC 显式拒绝。
- [ ] 删除/降级 `printtup` hook：主路径不再依赖；保留一个编译开关作为 fallback。
- [ ] 协议一致性测试：用 libpq 作为“参考 FE”，对同一 SQL 比较我们 FE 与 libpq 的字节/语义；接入 PG regress 的一个子集。

**验收**：
- `psql`（通过 wire 模式）能跑 `\dt`、事务、`COPY`、`LISTEN/NOTIFY`、`\copy`；
- libpq `PQexecParams`（text/binary）通过；
- `pglite_cancel()` 能打断 `pg_sleep(10)`；
- `t_contract_*` 全部绿；
- 性能不低于 v1（同 durability），并给出对比。

### Phase 2（约 2–3 周）：生命周期、存储、分发

- [ ] managed root + descriptor + sibling lease + 校验（3.6）。
- [ ] detach/terminal-close 两级语义 + `DISCARD ALL` 会话重置 + generation guard + 旧 handle 失效测试（依赖 Phase 0.5 之外无前置）。
- [ ] initdb 移出进程（桌面）：`fork/exec dist/bin/initdb`（依赖 Phase 0.5）；失败回滚；日志可读。
- [ ] `pglite_server_start_unix()` + `pglite-server` CLI；`psql` 直连。
- [ ] `pg_dump` 工具链（用 Phase 0.5 修好的 `dist/bin/pg_dump`）+ 备份/恢复最小闭环。
- [ ] 构建/分发：soname、version script、strip、pkg-config、CMake、C 示例。
- [ ] 文档：`architecture.md` 重写；`code-boundary.md` 更新到 17.x；profile 文档（支持/不支持清单）。

**验收**：新机器 `make && ./pglite-server` + `psql` 可用；`close → open` 无泄漏；release `.so` < 15MB（strip 后）；`pglite.pc` 可被 `pkg-config` 找到。

### Phase 3（约 3–4 周）：扩展、平台、性能

- [ ] 扩展目录 + `CREATE EXTENSION` 端到端（vector/pg_ivm/pgtap/pg_uuidv7）。
- [ ] `shared_preload_libraries`、`pglite_register_static_extension()` 占位。
- [ ] macOS arm64 构建；Windows 评估（`-z defs`/`dlopen`/路径/信号）。
- [ ] benchmark harness 完整版（OLTP/聚合/大结果/COPY/事务）；与 Oliphaunt/上游 PGlite 同机对比（如果可构建）。
- [ ] 模糊测试：FE 消息解析、COPY 状态机、错误恢复。
- [ ] 文档/示例：C、Rust（bindgen）、Python（ctypes）、Go（cgo）最小示例。

### Phase 4（持续）：升级与生态

- [ ] 17.5 → 17.9（小步）→ 18.x（评估）的 patch 重放演练；CI 里跑 `git apply --check`。
- [ ] 上游 PGlite 的 WASM 形态保持可构建（一份 patch 双产物）——如果仍要保留 WASM 产品线。
- [ ] 跟踪 Oliphaunt：ABI/模式/扩展 catalog；是否需要在 `pglite_protocol.h` 上做兼容层。
- [ ] 安全审计：COPY 文件访问、扩展加载、wire 认证、符号冲突。

---

## 6. 迁移策略（避免“大爆炸”）

1. **已完成双轨切换**：旧 `pglite_run_sql_with_hook` 路径已删除；当前只有协议引擎。单用户机制仅保留给 initdb 的 `--single-feed`。
2. **API 不变**：`pglite.h` 的现有函数先不改签名；内部切换到协议；新增能力用新函数。这样宿主/SDK 不需要同步改。
3. **测试作为契约**：把 26 个 C 测试全部保留；新增协议一致性测试（libpq 参考 FE）和 PG regress 子集。任何“为通过测试而改测试”的改动都要 review。
4. **删除顺序**：先删假认证/死 wire 循环（P0-3）→ 再删单用户会话（Phase 1 后）→ 再删内联 initdb（Phase 2）→ 最后删 printtup hook（Phase 2 末）。
5. **一个 PR 一个 patch**：patch 系列按 Oliphaunt 风格编号（`0001-...`），每个 patch 可单独 review/回滚；`build.sh` 用 `git apply` 顺序应用，CI 校验。

---

## 7. 风险与未决决策

### 7.1 风险

| 风险 | 影响 | 缓解 |
|---|---|---|
| 真 `PostgresMain` 在进程内跑，全局状态/信号与宿主冲突 | 宿主崩溃、信号误杀 | embedded signal boundary（patch 7）；后端线程只做 PG；`fork` 隔离作为 broker 备选 |
| 同进程 socketpair + 线程在 macOS/Windows 行为差异 | 平台失败 | 先 Linux；抽象 transport（fd/回调）；CI 矩阵 |
| `proc_exit`/`PANIC` 在嵌入式下的清理不完整 | 数据损坏/资源泄漏 | 复用 `proc_exit_prepare`（patch 3/4）；panic 后标记 BROKEN，禁止继续用 |
| 删除单用户会话后，initdb 流程变化 | 首次启动失败 | initdb 移出进程；保留 seed 方案 |
| 扩展 ABI 与宿主链接冲突 | `CREATE EXTENSION` 崩溃 | 版本脚本 + 同一 PG 头文件 + 测试矩阵 |
| 时间估算偏乐观 | 延期 | Phase 0/1 先做“可验证的最小闭环”，每个 phase 可独立交付 |

### 7.2 需要你确认的决策

1. **“完整兼容”的边界**：是“单会话嵌入式 profile 内 100% 语义 + 协议”（推荐），还是也要“同进程多连接/多用户”？后者需要 broker/postmaster，不是改 `.so` 能解决的。
2. **“兼容 pg limit 接口”的含义**：我理解为 **PostgreSQL wire protocol / libpq 兼容**（标准驱动可连）。如果你指的是别的（例如 libpq 的 C API、某个具体库、或 SQL `LIMIT` 语法），请纠正——这会改变 3.5 的优先级。

   补充（审核发现）：Oliphaunt 的 direct 模式**不是**启动级 libpq 兼容的——它跳过 StartupMessage 直接发 AUTH_REQ_OK，它的 SDK 自己拼协议消息；psql 只有走它的 server 模式才能连。我们若按 3.2 推荐实现真实 `ProcessStartupPacket` + `pg_hba`，direct 模式的字节流就能同时被自家 FE 和标准 libpq 消费，这是可以比 Oliphaunt 做得更干净的一点。
3. **PG 版本**：先 17.9（低风险），还是直接 18.x（对齐 Oliphaunt）或 19（对齐上游 PGlite）？
4. **initdb**：桌面 `fork/exec`（推荐）是否可以接受？移动端是否在近期路线内？
5. **平台优先级**：Linux 之后是 macOS 还是 Windows？是否要 iOS/Android？
6. **ABI 稳定性**：`pglite.h` 是否承诺 1.0 后稳定？是否允许为了协议能力做 breaking change（建议允许，趁 0.x）？
7. **是否保留 WASM 产品线**：如果保留，patch 系列要设计成 native/WASM 共用；如果不保留，可以大胆删 `pglite-wasm` 时代的死代码。

---

## 8. 附录 A：Phase 0 的具体工单（可直接开工）

| ID | 文件 | 动作 | 验收 |
|---|---|---|---|
| A1 | `src/backend/Makefile` / `src/Makefile.shlib` | 调整 `-lxslt -lxml2 -lz -lm` 顺序；加 `-Wl,-z,defs`；加 version script | `readelf -d` 有 NEEDED；`ldd -r` 0 |
| A2 | `pglite-native/pgl_mains.c` | 删除 `#if FIXME` 跳过 REVOKE 的逻辑 | initdb 后权限断言通过 |
| A3 | `pglite-native/pgl_capi.c:768` | `strncmp(...,PATH_MAX)` → `strcmp` | ASan 用例通过 |
| A4 | `pglite-native/pgl_interactive_one.c` | 删除假 MD5 认证；`pglite_native.h` 不导出未接线入口 | `nm -D` 无 `md5Salt`；文档标注 |
| A5 | `pglite-native/pg_main.c` | `-F` 改为由配置生成 argv | 默认 fsync on；测试可切换 |
| A6 | `native-example/perf_simple.c` + `Makefile` | 修 SQL（`generate_series(1,n) AS g(id)`）、检查返回值、去掉硬编码路径、加入 targets | `make bench` 输出非零行数 |
| A7 | `build.sh` | 失败测试计数；contract 测试纳入；`SKIP_*` 明确 | 默认路径全绿 |
| A8 | `.github/workflows/native.yml` | build/test/asan/ubsan/valgrind | PR 必须绿 |
| A9 | `pglite-native/docs/architecture.md` / `code-boundary.md` | 更新版本、构建脚本名、边界基线 | 文档与 `configure.ac` 一致 |
| A10 | `native-tests/` | 删除二进制/`.o` 入库；加 `.gitignore` | `git status` 干净 |

## 附录 B：Phase 1 的 patch 草案（按 Oliphaunt 风格）

```
patches/postgresql-17.5/
  0001-embedded-host-io.patch              # 可选：be-secure/pqcomm 回调
  0002-embedded-entrypoint.patch           # tcop/postgres.c: pglite_embedded_main
  0003-embedded-terminate-returns.patch    # PostgresMain 返回
  0004-embedded-exit-cleanup.patch         # ipc.c: proc_exit_prepare 包装
  0005-embedded-proc-exit-guard.patch      # ipc.c: thread-local guard
  0006-embedded-no-postmaster-death.patch  # pqcomm.c
  0007-embedded-self-pipe.patch            # waiteventset.c: 跨线程 cancel
  0008-embedded-signal-boundary.patch      # pqsignal.c/port.h
  0009-embedded-symbol-cleanup.patch       # 可见性/命名冲突
```

每个 patch 的目标：< 150 行、只碰边界、可独立解释。`build.sh` 里：

```bash
for p in patches/postgresql-17.5/*.patch; do
  git apply --check "$p" && git apply "$p"
done
```

CI 在每次升级 PG 基线时先跑 `git apply --check`，失败即阻断。

## 附录 C：验收清单（v2.0 发布）

- [ ] `./build.sh` 在干净容器里从零构建成功（Linux x86_64/arm64）。
- [ ] `ldd -r libpglite.so` 0 未解析；`nm -D` 只导出 `pglite_*`（+ 明确 legacy）。
- [ ] `make test` / `test-contract` / `test-regress-subset` 全绿。
- [ ] ASan/UBSan/Valgrind 无 error（允许 PG 上游已知 leak 白名单）。
- [ ] `psql` 通过 Unix socket 完成：建表、事务、`COPY`、`LISTEN/NOTIFY`、`\dt`、`\d`。
- [ ] libpq `PQexecParams` text/binary 通过；`PQcancel` 通过。
- [ ] `pglite_cancel()` 打断长查询；`statement_timeout` 生效。
- [ ] `close → open` 无 TEMP/GUC 泄漏；generation guard 拒绝旧 handle。
- [ ] `pglite_open` 对损坏/非托管目录给出明确错误，不修改目录。
- [ ] `pg_dump` 导出 → 新库恢复 → 数据一致。
- [ ] benchmark 报告：启动、点查、写入、聚合、10 万行、COPY、事务提交；含 fsync on/off。
- [ ] 文档：profile（支持/不支持）、API、构建、平台、扩展、故障排查。

---

## 9. 参考（本次核对的实际代码/产物）

- `postgres-pglite/configure.ac`（17.5）
- `postgres-pglite/pglite-native/*.c|*.h`（4,053 行）
- `postgres-pglite/pglite/includes/pglite.h`
- `postgres-pglite/src/backend/access/common/printtup.c`（hook 注入）
- `postgres-pglite/src/backend/utils/pglite_proto_hook.c`
- `postgres-pglite/native-tests/`（25 个 `t_*.c`）
- `postgres-pglite/native-example/perf_simple.c`
- `~/work/oliphaunt/src/native/runtime/patches/postgresql-18.4/`（21 个 patch，2,433 行）
- `~/work/oliphaunt/src/native/runtime/src/liboliphaunt_native.c`（backend thread / cancel）
- `~/work/oliphaunt/src/native/runtime/include/oliphaunt.h`（C ABI v12）

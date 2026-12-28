# 把 PostgreSQL 放进应用进程

这次审查以 PostgreSQL 17.5 的 [原始提交](https://github.com/postgres/postgres/commit/5e2f3df49d4298c6097789364a5a53be172f6e85) 和独立仓库的 `native` 分支为准。关注三个问题。SQL 由谁执行，宿主进程交出了哪些资源，测试结果可以推广到什么范围。

## 结论

如果项目已经依赖 PostgreSQL 的类型、约束、JSONB、事务、存储过程或特定扩展，`pglite-native` 可以把这些能力带到本地工具和单连接集成测试里。最合适的调用方式是让一个任务或一组测试持有一个数据库对象。需要并发时可以给不同进程分配不同目录。

进程内运行改变了 PostgreSQL 的故障边界、会话边界和维护方式。隔离级别竞争、锁等待、连接池、登录权限、复制、并行计划、后台清理、故障切换仍需真实 PostgreSQL 服务验证。对单文件、极小启动成本或海量本地扫描有硬要求时，先用目标数据实测 SQLite 或 DuckDB。

## 哪些部分仍是 PostgreSQL

```text
Application process
  application / language binding
          |
          | pglite.h  (caller-owned results, SQLSTATE)
          v
  pgl_capi.c  -->  pgl_fe.c
                      |
                      | private AF_UNIX socketpair, PG v3 messages
                      v
  backend pthread: PostgresMain()
          |
          +-- parser -> rewriter -> planner -> executor -> extensions
          |                                          |
          +-- transactions, buffers, indexes, WAL ---+
                                                     |
                                                  root/base/
```

`src/backend/parser`、`optimizer`、`executor`、`access/heap` 和 `storage/buffer` 相对于上述上游提交没有源码差异。事务中止时跳过了进程信号掩码重置，B-tree 的一处调试输出受编译条件控制。解析、重写、规划、执行、MVCC、堆表、B-tree、约束和 WAL 都由 PostgreSQL 实现。实际执行计划仍会因工作进程数量、统计和编译选项而变化。

[源码对照](code-boundary.md) 记录了源码范围、复查命令和涉及的核心文件。旧的 WASM 分支、单用户 SQL 文件输入和 hook 仍可在历史实现中看到。正常的应用查询走上图中的协议通路。

## 从第一次打开到退出

1. **定位安装目录。** 动态库从自身位置找到同一安装树的 `bin`、`share` 和 `lib`。可以显式指定可信的 `PGLITE_NATIVE_DIST`。数据库目录里无需复制程序。安装树和环境变量由宿主管理。
2. **锁定根目录。** `pglite_open` 规范化路径，在 `.pglite.lock` 上持有独占文件锁。现有根目录必须具有匹配的 `pglite.json`、`base/PG_VERSION`、非空 `global/pg_control` 和真实的 `pg_wal` 目录。遇到其他 PostgreSQL 的 `postmaster.pid` 时拒绝打开。文件检查不能证明整个集群完整或可信。
3. **首次初始化。** 新目录下创建私有临时目录。短命的 `pglite-initdb` 运行 bootstrap，再用 `exec` 切到干净的单用户进程映像回放系统目录 SQL。两阶段之间写入检查点，避免把 bootstrap 的全局状态带入第二阶段。校验成功再发布描述文件和 `base/`，失败只清理本次暂存目录。两个名字的发布并非一笔原子事务，断电留下不完整根目录时应先保留现场。已有完整目录跳过初始化。
4. **首次连接。** 在一个有独立栈的 pthread 中初始化内存上下文、GUC、共享内存、缓冲区和后端。以 `postgres` 身份启动，默认进入 `postgres` 库。进程内的可信调用方跳过密码协商。连接身份与根目录固定。
5. **发送查询。** 参数走 Parse、Bind、Describe、Execute、Sync。命名预编译语句可以复用服务端语句，显式参数类型 OID 需重新 Parse。普通查询可发送简单协议字符串。结果和错误存放在宿主堆中，后端不向语言层交出 MemoryContext 内的地址。一次调用完成时，前端应已读到 ReadyForQuery，或明确知道后端已经失效。
6. **释放和重用。** 先释放 statement 和 result，随后 `pglite_disconnect`。断连时回滚未结束的事务并执行 `DISCARD ALL`。C 的 `pglite_close` 只释放数据库句柄，锁与后端继续驻留，允许同一根目录和库名再次打开。`pglite_shutdown` 正常路径请求关闭、写检查点、等待后端退出并释放锁。此后整个进程不能再次初始化。语言包装器的 close、drop、deinit 均采用终局关闭。低层 `pglite_protocol_open` 也使用相同的目录保护，关闭该连接即终局关闭。

不要在运行期间删除或替换根目录，不要在打开后 fork 并继续使用继承的句柄，不要混用独立 PostgreSQL 服务与同一个 `base/`。正常提交和重开有实测覆盖，突然断电、系统崩溃、存储故障和跨版本物理迁移仍需要专门验证。保留重要数据的独立备份。

## 嵌入后宿主需要承担什么

| 边界 | 常规 PostgreSQL | pglite-native 与影响 |
| --- | --- | --- |
| 连接 | postmaster 为连接分配 backend | 一个常驻 backend，一次一个操作。除取消请求外串行调用，回调不得重入。 |
| 工作目录 | backend 进程切换到 PGDATA | macOS 用 `pthread_chdir_np`，Linux 用 `unshare(CLONE_FS)`。受限容器可能拒绝后者。启动失败时保住宿主 cwd。 |
| 语言环境 | 进程级 locale 与环境变量 | 后端使用线程 locale，初始化程序独立运行。默认 C 排序、UTF-8，无 ICU，初始化不枚举宿主全部 locale。扩展直接改全局状态仍有风险。 |
| 信号与超时 | 进程信号、SIGALRM、latch | 内部通知和取消使用待处理标志与 latch。`statement_timeout` 在等待及中断检查点生效。无法抢占永不检查中断的扩展。 |
| 内存与 IPC | 多进程共享缓冲区及信号量 | 使用原生共享内存和信号量，动态 mmap 文件在本集群的 `pg_dynshmem` 中。仍有整个 PG 缓冲区和系统目录的成本。 |
| 退出 | backend 出错可由 postmaster 回收 | SQL ERROR 可恢复，显式事务内需 ROLLBACK。捕获到 FATAL 或 PANIC 后应停止使用并退出该任务进程。进程崩溃、内存破坏、外部扩展调用 exit 均可能影响宿主。 |
| 运维 | autovacuum、checkpointer、WAL 等辅助进程 | 不提供这些常驻进程。长时间运行、更新频繁时需显式安排 VACUUM、ANALYZE 和检查点，并监视磁盘占用。 |

`pg_cancel_backend`、`pg_terminate_backend`、`pg_reload_conf`、`pg_rotate_logfile` 和 `pg_promote` 等服务端控制函数返回不支持。`transaction_timeout`、`idle_in_transaction_session_timeout`、`idle_session_timeout` 和 `client_connection_check_interval` 也不具备服务器语义。[测试与限制](regress-known-failures.md) 列出了实测差异。

## 两种使用方式

**本地存储。** 每次首次创建都要建系统目录和 WAL。复用已经初始化的目录能省下大部分启动时间。对逐行插入使用事务，对一批相似数据先考虑多行 INSERT 或流式 COPY。较大的结果用回调或游标，避免把所有数据在宿主和语言层各保留一份。[实测数据](../../benchmarks/README.md) 同时给出首次打开、重开、写入、点读和聚合。SQLite 在这些小型工作负载中更快。

**集成测试。** 在 suite 启动时建一次库并运行迁移。每个用例先 BEGIN，清理阶段 ROLLBACK，最后关闭数据库再删临时目录。[示例](../../bindings/python/test_transactions.py) 覆盖了唯一约束出错后仍可回滚。序列、已加载动态库、部分 GUC 和必须提交的操作不能依靠事务完全复位。需要无残留环境的测试各自启动新进程并使用新根目录。还应在目标 PostgreSQL 服务上跑一组相同的契约测试。

## 扩展和安全边界

默认安装 PL/pgSQL 及 hstore 文件。测试创建 hstore 扩展并在 PL/pgSQL 函数里读键。可选 pgvector 0.8.0 用同一份生成头文件编译，创建 HNSW 索引并检查最近邻。动态模块显式链接本项目的库，避免同名宿主符号被错误解析。加载成功仅能说明测试过的版本、构建和操作可用。对依赖后台工作进程、并行 worker、服务器登录、共享预加载或进程信号的扩展逐项审查。

只接受可信应用、SQL、扩展、配置和本地目录。`COPY PROGRAM` 的后台程序管道在原生构建中被拒绝。流式 API 检查 STDIN 和 STDOUT，但服务器端文件访问能力依然存在。参数绑定保护值的位置，不能隔离恶意 SQL。可选 wire 桥只在私有 Unix 套接字上接入一个可信客户端。它独占会话，客户端断开后的会话清理无法复现新进程登录。

当前基线为 17.5，应定期追踪 PostgreSQL 17 后续安全修复、复核移植补丁并复跑回归。面向不可信输入、多租户、需要权限分离或关键数据的生产场景，应使用独立维护和隔离的服务。

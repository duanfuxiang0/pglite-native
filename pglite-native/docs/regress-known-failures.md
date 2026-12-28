# PostgreSQL 17.5 回归对照

在 macOS ARM64 和 Linux ARM64 上，使用本仓库的 `pg_regress`、`psql` 和 `pglite-wire` 串行运行上游 `parallel_schedule`。两个平台均为 **222 项，207 项通过，15 项输出有差异**。未改上游预期输出。通过数只覆盖当前测试集，不能当作 PostgreSQL 兼容率。

```sh
./build.sh build
./build.sh regress
REGRESS_TESTS="boolean text" ./build.sh regress
```

完整运行创建独立根目录、regression 数据库和本地套接字，设置测试所需的时区、日期格式和模块。`--max-connections=1` 约束测试调度。部分用例依赖前置建表或早期会话，单独执行时结果可能不同。脚本输出 `pg_regress.log` 和 `out/regression.diffs` 的位置。日志目录中也有数据库和服务端输出，排查完再删除。

| 测试 | 本次观察 |
| --- | --- |
| `select_parallel`、`write_parallel` | 没有并行 worker。计划改为串行，错误上下文也不再包含 parallel worker。 |
| `select_distinct`、`aggregates`、`partition_aggregate` | 去重、聚合与分区聚合的 Gather、Partial、Finalize 等节点发生变化。 |
| `join_hash` | 缺少并行哈希路径，部分计划改用 merge join。检查哈希批次数的表达式也可能得到 NULL。 |
| `incremental_sort`、`memoize`、`partition_prune`、`explain`、`plpgsql` | 排序、缓存、分区、EXPLAIN 和存储过程内检查的计划形状不同。 |
| `misc_functions` | 没有独立 checkpointer 行。常驻线程不创建服务端的 `postmaster.pid`，读取该文件得到文件不存在。 |
| `event_trigger_login` | `\c` 复用已初始化后端，未产生新的登录触发器事件。预期新增的两条记录没有写入。 |
| `guc` | PL/pgSQL 已在此前会话加载。给保留前缀下的未知参数赋值时直接返回错误。上游独立后端预期先创建占位符，加载模块时再告警。 |
| `stats` | 会话、检查点、WAL 与本地缓冲区计数不同。此前访问过临时表的后端在 `\c` 后仍无法修改 `temp_buffers`。 |

[基线文件](../regress-baseline.txt) 记录测试名。新增失败、异常退出和不完整的 TAP 结果都会令任务失败。已知用例转为通过时完整运行会提示清理基线。**脚本按名称对照**，同一失败用例中的新差异仍需逐项读 diff。用例是否通过与整个脚本是否符合基线是两个不同的结果。

这套测试不能代替 PostgreSQL 的并发隔离、复制、物理备份、故障切换、断电恢复或生产负载测试。C API 的行为还需要 [原生契约测试](../../native-tests/README.md) 与 [语言绑定测试](../../bindings/README.md) 验证。

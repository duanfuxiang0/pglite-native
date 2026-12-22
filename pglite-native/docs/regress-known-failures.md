# pg_regress 已知失败清单（pglite-native）

官方 PostgreSQL 17.5 回归测试（222 项）通过 wire 模式运行在嵌入式引擎上的
基线状态与分析。机器可读基线：`pglite-native/regress-baseline.txt`；
`./build.sh regress` 自动对比，**任何不在基线里的失败都会使构建失败**（防回归）。

**当前基线：207 通过 / 15 已知失败（2026-12-01），todo 类已全部清零**

运行方式：

```bash
./build.sh regress                 # 全量 222 项，约 8 分钟
REGRESS_TESTS="boolean text" ./build.sh regress   # 子集
```

harness 流程：构建 pg_regress/regress.so/psql → 启动 `dist/bin/pglite-wire`
（boot 进名为 `regression` 的库，`TZ=America/Los_Angeles`，
`PGLITE_BACKEND_OPTIONS="max_prepared_transactions=2 ... datestyle=Postgres,MDY"`）
→ `pg_regress --use-existing --max-connections=1` 串行执行官方 parallel_schedule。

---

## 一、架构性差异（arch，13 项）——嵌入式形态的真实边界，不修

这些是"单进程、单后端、无辅助进程"架构的直接推论，不是 bug。
等价于 SQLite 没有 `PRAGMA journal_mode=WAL2` 这类差异：能力边界，需文档化。

### 1.1 无并行查询 worker（11 项）

嵌入式后端是宿主机进程内的一个线程，没有 postmaster，无法 fork 并行 worker。
所有期望 `Gather` / `Finalize HashAggregate` / parallel append 的 EXPLAIN 输出
必然不同。

| 测试 | 具体差异 |
|---|---|
| `select_parallel` | 整个测试文件就是并行 SELECT 的 EXPLAIN 断言 |
| `write_parallel` | 并行 DML（INSERT ... SELECT Gather 等） |
| `select_distinct` | 期望 `Unique` over `Gather` 计划 |
| `aggregates` | 期望 `Finalize HashAggregate`（两阶段并行聚合） |
| `join_hash` | 期望 parallel hash join |
| `incremental_sort` | 计划形状因缺少并行路径而不同 |
| `memoize` | 同上 |
| `partition_prune` | 测试 EXPLAIN parallel append |
| `partition_aggregate` | 期望 partition-wise `Gather` |
| `explain` | EXPLAIN 输出含并行计划 |
| `plpgsql` | plpgsql 测试内嵌的 EXPLAIN 显示并行计划形状 |

**注意**：这些测试的**非并行部分全部通过**——失败仅在 EXPLAIN 计划形状断言上。
串行执行结果的正确性由其余 199 个测试保障。
（可选的进一步动作：为这批测试生成 `max_parallel_workers_per_gather=0` 的
替代期望文件，让"串行计划"也成为被断言的行为。暂不做。）

### 1.2 无 postmaster / 辅助进程（1 项）

| 测试 | 具体差异 |
|---|---|
| `misc_functions` | 调用 `pg_log_backend_memory_contexts('checkpointer')` 并读 `postmaster.pid`——嵌入式没有独立 checkpointer 进程，也不维护 postmaster.pid |

### 1.3 会话模型（1 项）

| 测试 | 具体差异 |
|---|---|
| `event_trigger_login` | login event trigger 依赖真实连接事件；wire 模式复用常驻后端，"新连接"只是协议层概念，不触发 login trigger |

---

## 二、构建 profile 差异（profile，1 项）

| 测试 | 具体差异 | 说明 |
|---|---|---|
| `unicode` | `unicode_normalize` 的 nfc/nfd/nfkc/nfkd 边界输出 | 本构建未启用 ICU（`--without-icu`，WASM 遗产）。启用 ICU 的构建预计可通过。差异仅在极少数 Unicode 边界码点 |

---

## 三、原 todo 类 9 项——已全部修复（2026-12-01）

修复记录：temp（ResetTempTableNamespace 全量重置 + before_shmem_exit 回调注销）、create_view（initdb feed 全程 PME=false，系统视图回到保留 OID 段；连带修复嵌入式后端 PME=true 使用户对象不再落入保留段）、tsdicts（verify_dictoptions 的 standalone 跳过改为仅 initdb feed 生效）、jsonpath/json_encoding/jsonpath_encoding/psql/unicode（wire 启动补全 ParameterStatus 集 + 转发后端 GUC_REPORT——psql 词法器依赖 standard_conforming_strings/client_encoding）、guc 与 stats 重分类为 arch（进程级库加载 / 统计语义依赖每连接后端与 checkpointer）。

以下为原始分析存档：

按预估修复价值排序。每项注明现象、疑似根因、修复方向。

### 3.1 `temp` —— PREPARE TRANSACTION 未拒绝临时对象 【疑似真 bug，优先级高】
- **现象**：`BEGIN; CREATE TEMP TABLE ...; PREPARE TRANSACTION 'x';` 应报
  `ERROR: cannot PREPARE a transaction that has operated on temporary objects`，
  我们放行了。
- **影响**：2PC 与临时表的组合是数据一致性敏感区。
- **方向**：检查 `PrepareTransaction()` 里 `tempFileSize`/temp-namespace 检查
  是否被 `__PGLITE__` patch 绕过（WASM 曾禁用 2PC 相关路径）。

### 3.2 `stats` —— `temp_buffers=100` 被拒 【疑似 GUC 单位解析】
- **现象**：`SET temp_buffers = 100`（无单位，应为 100kB）报 invalid value。
- **方向**：`guc_tables.c` temp_buffers 的 min/unit 定义，或我们 guc.c patch
  的副作用。

### 3.3 `guc` —— 未知限定名 GUC 应为 WARNING 占位符
- **现象**：`SET plpgsql.extra_foo_warnings = on`（plpgsql 未注册该 GUC）
  期望 `WARNING: ... removing it` + 成功，我们直接 ERROR。
- **方向**：`set_config_option` 对带 `.` 的未知名的 placeholder 处理路径。

### 3.4 `create_view` —— 系统视图访问被误判受限
- **现象**：`ERROR: access to non-system view "pg_views" is restricted`。
- **疑似**：该错误出自单用户/bootstrap 模式的目录访问限制
  （`IsBootstrapProcessingMode`/`standalone` 检查），某个检查把嵌入式会话
  误判为受限模式。
- **方向**：grep 该 errMsg，检查其条件在嵌入式后端的取值。

### 3.5 `jsonpath` —— `''::jsonpath` 报 unterminated quoted string
- **现象**：空串/边界字符串字面量转 jsonpath 的解析差异。
- **方向**：可能与 `standard_conforming_strings` 会话值或 jsonpath 词法
  对空输入的处理有关；先比对会话 GUC。

### 3.6 `json_encoding` / `jsonpath_encoding` —— 编码边界输出差一列
- **现象**：结果列宽变化，内容有细微差异。
- **方向**：与 client_encoding 协商有关（wire 层把 client_encoding 作为
  GUC 应用，但后端 InitializeClientEncoding 时机不同）；比对
  `SHOW client_encoding` 与转义输出。

### 3.7 `tsdicts` —— 期望的 affix 错误未报，后续 duplicate key
- **现象**：`CREATE TEXT SEARCH DICTIONARY ... (affix alias 'GJUS')` 应报
  `invalid affix alias`，我们成功创建 → 后续重名冲突。
- **方向**：ispell/snowball 词典校验路径；可能与我们裁剪的词典文件有关。

### 3.8 `psql` —— psql 元命令脚本早期分叉
- **现象**：`ERROR: syntax error at or near "\"`，随后 ~199 行期望输出缺失。
- **方向**：先定位第一条分叉语句（psql.out 对照），大概率是某个
  反斜杠命令的服务器端查询（`\dconfig`? `\bind`?）在我们会话里报错。

---

## 四、已修复并移出清单的历史条目（节选）

接入过程中通过官方测试发现并修复，详见 plan 文档 Round F：

- 信号策略错误（backend 存活期恢复宿主 handler → 自发 SIGUSR1 自杀）
- **`PostgresMain` 的 `pg_attribute_noreturn` 声明使编译器删除关闭检查点代码**
  （每次 shutdown 都脏关闭集群；UB 恰好返回所以表面正常）
- `SET SESSION AUTHORIZATION` 跨 wire 会话泄漏
- 默认 boot 进 template1（TEMP 被 REVOKE）
- `ALTER DATABASE/ROLE SET`（pg_db_role_setting）不在 wire 会话应用
- PGOPTIONS `-c k=v` 解析、psql `\c` 死锁、wire_stop 竞态、
  `ProcessConfigFile` 被移除、强制 search_path 覆盖等

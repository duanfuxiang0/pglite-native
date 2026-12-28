# 代码健康审计（2026-12-01）

> 历史文档，保留当时的设计和测试结论。当前行为以[架构审查](architecture.md)和[回归记录](regress-known-failures.md)为准。

> 审计对象：`pglite-native` 当前 HEAD + 未提交改动。
> 审计维度：**整洁度**、**架构一致性**、**是否违反"最小改 PG"规则**。
> 结论先行：**架构是健康的，规则基本遵守（补丁面 0.023%），但有 3 类明确的垃圾需要清。**

---

## 一、结论速览

| 检查项 | 结论 | 严重度 |
|---|---|---|
| 整体架构是否清晰 | ✅ 六层结构清晰，职责边界明确 | — |
| 是否重写了 PG 核心 | ✅ 零重写（解析器/优化器/执行器/存储全原版） | — |
| 补丁量是否合理 | ✅ ~350 行 / 150 万行 = 0.023% | — |
| 补丁是否有守卫 | ⚠️ 2 处行为改动无守卫 | 中 |
| 是否保留 PG 原版 | ✅ `REL_17_5` (5e2f3df49d4) 始终可 diff | — |
| 生成文件是否误提交 | ❌ 5 个文件、1078 行 | **高** |
| 是否残留调试垃圾 | ❌ `puts("@\n@...")`、硬编码行号、注释死代码 | **中** |
| 命名/术语一致性 | ⚠️ 文档术语与常识不对齐（已通过 architecture.md §9 解决） | 中 |
| 测试是否证明能力 | ✅ L1 50 + L2 207 + L3 12 | — |

---

## 二、必须修（高）

### H1. 5 个构建生成文件被提交进 git（1078 行）

```
src/backend/utils/pgstat_wait_event.c          587
src/backend/utils/wait_event_funcs_data.c      281
src/backend/utils/wait_event_types.h           209
src/include/utils/pgstat_wait_event.c            1
src/include/utils/wait_event_funcs_data.c        1
```

**为什么是问题**：
- 它们是 `src/backend/Makefile:191-192` 的产物，正确位置是
  `src/backend/utils/activity/`，现在却躺在 `src/backend/utils/`。
- 每当 PG 的 `wait_event_names.txt` 更新，这 3 个文件就会变成"过期副本"，
  `git diff REL_17_5` 会永远显示巨大但无意义的差异。
- 审计时这 1078 行淹没了真正重要的 350 行补丁，**是最大的可读性污染源**。

**处置**：
```bash
git rm --cached src/backend/utils/pgstat_wait_event.c \
               src/backend/utils/wait_event_funcs_data.c \
               src/backend/utils/wait_event_types.h \
               src/include/utils/pgstat_wait_event.c \
               src/include/utils/wait_event_funcs_data.c
rm -f src/backend/utils/{pgstat_wait_event.c,wait_event_funcs_data.c,wait_event_types.h}
rm -f src/include/utils/{pgstat_wait_event.c,wait_event_funcs_data.c}
# 确认 do_headers() 会提前生成
grep -n "wait_event" build.sh src/backend/Makefile
# 然后必须验证：rm -f src/backend/pglite.o && ./build.sh build 仍绿
```

**风险**：低。但**必须**在删除后重跑 `./build.sh build` 和 `./build.sh test`，
因为可能某个 include 恰好依赖这个错误位置。

---

## 三、应该修（中）

### M1. wasm 时期的调试残留

| 位置 | 内容 |
|---|---|
| `src/backend/port/sysv_shmem.c` | 34 行被注释掉的死代码 + `#define PG_SHMEM` + `puts("@\n@\n@...")` |
| `src/backend/postmaster/postmaster.c:1442` | `errmsg("%s:1536: could not locate ...")` 硬编码行号 |
| `src/backend/utils/init/miscinit.c:213` | `elog(WARNING, "%s:212: ...")` 硬编码行号 |
| `src/backend/commands/collationcmds.c` | `puts("======================== ERROR ================")` |

**来源**：都是 fork 初始提交 `050005bc3cf "17_5 wasm"`，**不是 pglite-native 引入**。
但既然目标是"生产质量"，这些必须清。

**处置顺序建议**：先清 `collationcmds.c` 的 `puts`（一行，零风险），
再清硬编码行号（纯字符串，零风险），最后才碰 `sysv_shmem.c`（在 wasm 编译路径上，
需要确认 `__PGLITE` 分支仍能编译——**如果无法验证 wasm 构建，就只清非 wasm 部分**）。

### M2. 2 处行为改动缺少守卫

| 文件 | 改动 | 建议 |
|---|---|---|
| `src/backend/utils/init/miscinit.c` | `elog(FATAL)` → `elog(WARNING)`（定位不到自身可执行文件时） | 加 `PGLITE_NATIVE_BUILD` 守卫。理由：嵌入式下 `my_exec_path` 可能为空（库不是可执行文件），FATAL 会让宿主莫名死掉；但 stock 行为必须保留 |
| `src/backend/port/sysv_shmem.c` | `sysv_shmem.c` 的 `#if !defined(WIN32)` 改写 + 未初始化变量 | 与 M1 一并处理 |

### M3. `libpglite.so` 当前 67MB（未 strip）

`dist/lib/libpglite.so` = 67MB。`./build.sh release` 会 strip 到 27MB。
**问题**：日常 `build` 产物这么大，会让人误判"这库不专业"。
**建议**：`build` 默认带 `-g1` 或分离调试符号（保持可调试但体积小）；
或者至少在 `build` 结束时打印一行提示"release 产物为 27MB"。

---

## 四、可以不改（低）

| 项 | 说明 |
|---|---|
| `#ifndef WIN32` → `#if !defined(WIN32)` 的纯格式改动（`ruleutils.c`/`utility.c`/`auth.c`） | 无语义差异，回退会制造无谓 diff。保留。 |
| `ipc.c:173` 的 `abort()` | PANIC 且无恢复边界时的最后手段，刻意保留 |
| `wasm_common.h` 的 FAKE_SHM `shmat` abort | 单进程假共享内存设计的一部分：所有 shm 都过 shim，外来 shmid 属不可达 |
| `src/backend/Makefile` +132 行 | 必要的构建规则（`pglite.o`、`libpglite.so`）。 |
| `src/include/port/wasm_common.h` +215 行 | 自有文件（非 PG 上游），属合法新增。 |
| 未提交改动（38 文件） | 本轮回归修复，待提交。**提交前**应先清 H1，否则提交历史里会混入垃圾。 |

---

## 五、架构层面：确认健康

### 分层职责（无越界）

```
pglite.h          只声明，无实现
pgl_capi.c        只有参数校验/结果缓冲/错误映射——不碰协议字节
pgl_fe.c          只有协议帧——不碰 SQL 语义、不碰 pglite_* API
pgl_embedded.c    只有进程/线程/信号/会话接线——不碰 SQL
pg_main.c/pgl_mains.c  只有启动序列——不碰查询执行
PG 后端           原版
```

**验证方法**：`grep -n "PQexec\|sql" pgl_fe.c` 应为空（协议层不知道 SQL）；
`grep -n "send(\|recv(" pgl_capi.c` 应为空（API 层不碰 socket）。
两条都成立 → 分层没有泄漏。

### 唯一可疑的边界膨胀：`pgl_embedded.c` 1281 行

它同时承担了 4 件事：后端启动、信号策略、**wire 模式的会话管理**、CancelRequest。
建议（非必须）把它拆成：
- `pgl_embedded.c` — 后端启动 + 信号（约 400 行）
- `pgl_wire_session.c` — wire 模式租户逻辑（约 600 行）

**现在不要拆**：`t_libpq_compat` 还有 SIGABRT 未定位，拆分会让问题更难查。
等 L3 绿了再拆。

### 已确认没有的架构问题

- ✅ 没有全局可变状态跨连接泄漏（`t_contract_close_reopen_isolation` 守着）
- ✅ 没有错误恢复边界泄漏（`PG_exception_stack` 每线程设置，`t_rfc0002_*` 守着）
- ✅ 没有信号所有权混乱（`t_signal_boundary`/`t_sigpipe` 把策略钉死）
- ✅ 没有 ABI 漂移（`t_abi_surface` 用 `readelf` 校验 version node）

---

## 六、行动清单（按顺序）

| # | 动作 | 预计 | 前置 |
|---|---|---|---|
| 1 | 提交当前 38 个未提交文件（使工作区干净） | 2 min | — |
| 2 | **H1**：`git rm --cached` 5 个生成文件 | 5 min | — |
| 3 | 验证 `./build.sh build` + `./build.sh test` 仍绿 | 12 min | 2 |
| 4 | **M1**：清 `collationcmds.c` 的 `puts` + 硬编码行号 | 10 min | 3 |
| 5 | **M2**：给 `miscinit.c` 的 FATAL→WARNING 加守卫 | 10 min | 3 |
| 6 | 跑 `./build.sh regress` 确认 207 不变 | 8 min | 4,5 |
| 7 | **M3**：`build` 产物体积提示 | 5 min | — |
| 8 | 提交「chore: 清理生成文件与 wasm 遗留调试代码」 | 2 min | 6,7 |
| 9 | ~~回头修 `t_libpq_compat` SIGABRT~~ **已完成 2026-12-02**：根因是 libpq 里注入的 `if(!flag) abort();`（fork 调试残留），已删除并恢复 stock 格式；同时落地 `native-tests/run-one.sh` + `docs/debugging.md` 解决调试工作流 | done | — |

**第 1 步注意**：38 个未提交文件里可能混有不该提交的（如 `t_libpq_compat` 的
调试 print 已移除、`rg` 临时产物）。提交前 `git status` 逐个看一遍。

---

## 七、附带发现（记录，不处理）

1. **`pglite/pglite-native.h` 与 `pglite.h` 职责重叠**——`pglite-native.h` 只有 42 行，
   内容像是"内部头"。若已被 `pglite.h` 完全覆盖，应删除。
2. **契约测试的运行口径有两套**：`native-tests/Makefile` 的 `test` 目标只跑非
   `t_contract_*`，而 `build.sh test` 用 `ls t_*.c` 把 5 个契约测试也跑上了。
   两套口径不一致，容易误判覆盖量。建议统一：`Makefile` 的 `test` 也带上契约测试。
3. **`docs/plan-2026-11-30-embedded-postgres-v2.md` 已 834 行**——里程碑日志过长，
   建议把历史轮次归档到 `docs/history/`，主文档只留当前轮 + 索引。
4. **`pgl_stubs.h`/`pgl_tools.h`/`pgl_os.h`/`pgl_error.c`/`pgl_sjlj.c`** 合计约 350 行，
   职责偏碎。可考虑合并，但现在不是时候（会制造 diff 噪音）。

---

## 八、审计用命令（可复现）

```bash
# 补丁面总量
git diff --stat REL_17_5 -- src/ | tail -1

# 只列真实后端补丁文件
git diff --name-only REL_17_5 -- src/backend | grep -v Makefile

# 生成文件是否还在 git 里
git ls-files | grep -E 'wait_event_types\.h|pgstat_wait_event|wait_event_funcs_data'

# 调试残留
grep -rn 'puts("@\|==== ERROR\|%s:[0-9]\{2,\}:' src/backend/ | grep -v '\.o:'

# 分层泄漏检查（应都为空）
grep -n 'PQexec\|"SELECT' pglite-native/pgl_fe.c
grep -n 'send(\|recv(' pglite-native/pgl_capi.c
```

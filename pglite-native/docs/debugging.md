# 调试手册（debugging playbook）

> 目标：任何问题都能在 **30 秒内开始迭代**，绝不出现"等 10 分钟才发现卡死"。
> 遇到新的卡法，把解法补进本文。

---

## 1. 循环速度对照（选对工具）

| 要做什么 | 命令 | 耗时 |
|---|---|---|
| 迭代**一个** native 测试 | `native-tests/run-one.sh t_xxx` | ~10 s |
| 迭代一个测试 + 看崩溃栈 | `native-tests/run-one.sh t_xxx --gdb` | ~15 s |
| 改了 `pgl_capi/pgl_fe/pgl_embedded` 后跑一个测试 | 先 `./build.sh build` 再 run-one | ~4 min + 10 s |
| 全套 L1 | `./build.sh test` | ~90 s |
| 官方回归 L2 | 见 §4（**永远后台跑**） | ~7 min |

**改了 `pglite-native/*.c` 的哪个文件对应要不要全量 build**：
`pgl_capi.c / pgl_fe.c / pgl_embedded.c / pg_main.c` 都会进 `libpglite.so`，
必须 `./build.sh build`。只改 `native-tests/*.c` 时 run-one 就够。

---

## 2. 崩溃（SIGABRT / SIGSEGV）怎么查

**本机 core 由 systemd-coredump 接管**（`/proc/sys/kernel/core_pattern` 是管道），
所以当前目录下**不会**出现 `core` 文件——不要找，直接用：

```bash
coredumpctl list | tail -3            # 最近的崩溃
coredumpctl info                      # 最新一次的完整栈
coredumpctl info <PID>                # 指定那次
```

栈里出现 `dist*/lib/libpglite.so + 0x...` 时解析行号：

```bash
addr2line -e dist/lib/libpglite.so -f <offset>
```

**glibc 的堆错误信息**（`free(): invalid pointer` 等）默认写到 tty 不进重定向日志，
需要时强制进 stderr：

```bash
LIBC_FATAL_STDERR_=1 native-tests/run-one.sh t_xxx
```

**gdb 注意事项**：
- 用 `run-one.sh t_xxx --gdb`（已配好 `follow-fork-mode parent` +
  `SIGPIPE nostop`）。不要手写 `gdb -batch -ex run`——测试会 fork
  wire-server 子进程，不配 detach 会挂住。
- 套件运行时（`./build.sh test`）已 `ulimit -c 0`，崩溃不等待 core 写入；
  要 core 就单独用 run-one 复现。

---

## 3. 测试进程挂住（不死不活）

```bash
# 谁还活着
ps -ef | grep -E "t_[a-z]|pglite-wire" | grep -v grep

# 单进程卡住：看它在等什么
cat /proc/<pid>/wchan; echo
cat /proc/<pid>/stack 2>/dev/null || gdb -p <pid> -batch -ex "thread apply all bt"
```

**已知挂法**：
- 测试 fork 的 wire-server 子进程没被杀（父进程 assert 退出后孤儿残留）→
  占着数据目录锁，下一个测试 initdb 卡住。
  **解法**：重跑前 `pkill -9 -f "pglite-wir[e]"; pkill -9 -f "t_.*libpq"`。

---

## 4. 官方回归（L2）的正确跑法

**永远不要前台跑全量**（7 分钟，且输出块缓冲，看不到进度会以为死了）：

```bash
# 后台 + 日志文件 + 立即返回
rm -rf /tmp/pglite-regress-*
pkill -9 -f "pglite-wir[e]" 2>/dev/null   # 方括号防止匹配到自己的命令行
(setsid ./build.sh regress > /tmp/regress_run.log 2>&1 < /dev/null &)

# 轮询进度（看结果文件数，不看日志——日志是块缓冲的）
watch 'ls /tmp/pglite-regress-*/out/results/*.out 2>/dev/null | wc -l'

# 结束后看结论
grep -E "pg_regress:|baseline|UNEXPECTED" /tmp/regress_run.log
```

子集验证（改了一个点先跑相关用例，30 秒）：

```bash
REGRESS_TESTS="temp create_view" ./build.sh regress
```

差异分析（一条命令列出每个失败测试的首个 ERROR）：

```bash
D=$(ls -dt /tmp/pglite-regress-*/out | head -1)
python3 - "$D/regression.diffs" <<'EOF'
import re,sys
d=open(sys.argv[1]).read()
for blk in re.split(r'^diff -U3 ', d, flags=re.M)[1:]:
    name=blk.split()[1].split('/')[-1].replace('.out','')
    first=next((l for l in blk.splitlines() if 'ERROR' in l or 'FATAL' in l), '(no error line)')
    print(f"{name:30s} {first[:110]}")
EOF
```

---

## 5. 手工 wire 会话（复现协议问题）

```bash
RDIR=$(mktemp -d /tmp/pglite-manual-XXXXXX)
mkdir -p $RDIR/db $RDIR/sock
cp -R dist/. $RDIR/db/
PGLITE_NATIVE_DIST=$RDIR/db $RDIR/db/bin/pglite-wire $RDIR/db \
    $RDIR/sock/.s.PGSQL.55514 > $RDIR/log 2>&1 &
for i in $(seq 1 40); do [ -S $RDIR/sock/.s.PGSQL.55514 ] && break; sleep 1; done

PGUSER=postgres PGHOST=$RDIR/sock PGPORT=55514 dist/bin/psql -d postgres

# 完事必须清理，否则锁目录：
kill %1; pkill -9 -f "pglite-wir[e]"
```

---

## 6. 历史教训（不要再踩）

| 症状 | 根因 | 解法 |
|---|---|---|
| 测试进程 SIGABRT，`PQconnectdb` 里 | libpq 源码被注入了 `if(!flag) abort();`（fork 时期调试残留） | 已删（2026-12-02）；再见到莫名 abort，先 `git diff REL_17_5 -- <库源码>` |
| gdb -batch 无输出挂死 | 未设 follow-fork/detach，卡在 wire-server 子进程 | 用 `run-one.sh --gdb` |
| 崩溃后 shell 卡几秒 | systemd-coredump 写 core | 套件里已 `ulimit -c 0` |
| 回归日志长时间无输出 | stdout 块缓冲 | 轮询 `$R/out/results/` 文件数 |
| 重跑回归全部 initdb 失败 | 上次孤儿 pglite-wire 占锁 | 跑前 `pkill -9 -f "pglite-wir[e]"`（必须带方括号，否则 pkill 会杀掉自己的 shell） |

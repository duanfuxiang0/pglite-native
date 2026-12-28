# Local C API benchmark

The question here is what a small application pays for a durable database open, inserts, point reads and an aggregate. Both engines run on the same host through their public C APIs. The test includes call, parsing, binding, execution and result-handling costs. It does not benchmark a client/server connection or a columnar analytical workload.

## Reproduce

Build with the normal optimized configuration. Install SQLite development headers (e.g. `libsqlite3-dev` on Debian). From the repository root run:

```sh
./build.sh build
python3 benchmarks/run.py
python3 benchmarks/run.py --reuse
```

[Driver](run.py) · [C workload](local.c) · [All samples, parse each time](macos-arm64.json) · [All samples, prepared](macos-arm64-prepared.json)

## Results on one machine

Apple M1 Pro, macOS 26.3.1 arm64, Apple Clang 21, PostgreSQL 17.5 and SQLite 3.51.0. Each column shows the median of five trials. Lower times are better. Reads are per-call means within each trial.

| Operation | Native PG | SQLite | Native PG, reuse | SQLite, reuse |
| --- | ---: | ---: | ---: | ---: |
| Fresh open through `SELECT 1`, ms | 812.158 | 2.593 | 832.720 | 2.612 |
| New process reopening through `SELECT 1`, ms | 7.556 | 2.674 | 7.544 | 2.868 |
| 5,000 inserts, one row per statement, ms | 110.299 | 4.652 | 81.833 | 3.379 |
| 5,000 inserts, 100 rows per statement, ms | 8.237 | 2.346 | 6.205 | 1.259 |
| One primary-key lookup, µs | 27.257 | 3.445 | 18.195 | 3.333 |
| One `SUM(id)` over 5,000 rows, µs | 261.31 | 81.75 | 248.21 | 85.42 |

For this workload, grouping 100 values into one statement reduces the number of protocol round trips from 5,000 to 50. With per-call parsing that cut the PostgreSQL insert time by about 13×. Reusing a statement lowered the point-read time by about one third. SQLite remained faster in every measured case.

## Method and limits

- Each trial alternates engine order and uses a fresh directory on the same filesystem. A second process reopens that data. The monotonic timer starts inside the process. It excludes process creation, teardown and final shutdown checkpoint. A new PG root includes initialization of PostgreSQL's system catalogs and WAL. A reopened root can benefit from the OS file cache.
- Both open paths include a first query. PostgreSQL checks `fsync=on` and `synchronous_commit=on`. SQLite uses `journal_mode=WAL` and `synchronous=FULL`. The engines have different storage and durability implementations.
- Both use `items(id INTEGER PRIMARY KEY)`, text binds, and one explicit transaction per insert workload. Each insert workload starts with a new empty table. All 5,000 parameter values are prepared in memory before timing. The runs check `SUM(id) = 12497500` after loading and after reopening.
- Point reads visit each key once in the same deterministic permutation, checking every returned value. The scan runs 100 times. `ANALYZE` precedes the reads.
- By default each operation parses its SQL. With `--reuse` the repeated statements are prepared once outside the timer, using `pglite_prepare` and `sqlite3_prepare_v2`. The C loop binds every parameter on every execution. Both modes include `BEGIN` and `COMMIT` in the insert timings. Startup does the same work in both modes.
- A single host, five trials, a small warm table and no competing database clients cannot predict production throughput, tail latency, disk growth, concurrency or a particular application's speed. SQLite's integer primary key and PostgreSQL's heap plus index are different physical designs. No DuckDB performance claim follows from these measurements.

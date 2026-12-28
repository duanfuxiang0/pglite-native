# Source map and audit method

The original PGlite monorepo selected [dbe81ff91c](https://github.com/duanfuxiang0/postgres-pglite/commit/dbe81ff91c09a1d177dae571c641574a12c02953) for its native engine. The independent project preserves that engine's Git history and uses `native` as the default branch. The upstream base is PostgreSQL REL_17_5 (`5e2f3df49d`). Use a full clone for history comparisons.

```sh
base=5e2f3df49d4298c6097789364a5a53be172f6e85
git show -s --format='%h %s' "$base"
git diff --stat "$base" -- src
git diff "$base" -- src/backend/{parser,optimizer,executor,access/heap,storage/buffer}
git diff "$base" -- src/backend/{tcop,storage/ipc,utils/init,utils/misc}
git diff dbe81ff91c -- pglite-native pglite/includes native-tests src
```

In the initial independent release, 107 tracked files under `src/` differ from 17.5, 35 under `src/backend/`. This includes inherited WebAssembly ports, frontend programs and build rules. It excludes the integration files outside `src/`. Counting lines alone says little about semantic risk. The highest-risk changes control process exit, globals, signals, locks, WAL shutdown and extension linking.

## Follow a query

| Area | Implementation | Checks |
| --- | --- | --- |
| Installation, discovery and initialization | [build.sh](../../build.sh), [native.mk](../native.mk), [pg_main.c](../pg_main.c), [initdb helper](../pglite_initdb_tool.c) | `t_initdb_completeness`, `t_preserve_root`, `t_root_descriptor`, `t_root_lock`, relocated package |
| Public lifecycle, binding and ownership | [pglite.h](../../pglite/includes/pglite.h), [pgl_capi.c](../pgl_capi.c) | `t_bind_params`, `t_generation_guard`, `t_prepare_execute`, `t_batch_api`, `t_notify_api` |
| Protocol frames and errors | [pgl_fe.c](../pgl_fe.c), [frontend.h](../frontend.h), [pglite-protocol.h](../../pglite/includes/pglite-protocol.h) | `t_fe_parser`, `t_protocol_api`, `t_binary_values`, `t_error_fields` |
| Resident thread and wire bridge | [pgl_embedded.c](../pgl_embedded.c), [PostgresMain](../../src/backend/tcop/postgres.c), [wire tool](../pglite_wire_server.c) | `t_host_isolation`, `t_libpq_compat`, `t_wire_mode`, `pg_regress` |
| Signals, error handling and exit | [latch](../../src/backend/storage/ipc/latch.c), [timeouts](../../src/backend/utils/misc/timeout.c), [ipc](../../src/backend/storage/ipc/ipc.c), [elog](../../src/backend/utils/error/elog.c) | `t_cancel_api`, `t_backend_crash`, `t_signal_boundary`, `t_terminal_shutdown` |
| Extensions | [shared module linking](../../src/Makefile.shlib), [extension test](../../native-tests/t_extensions.c) | PL/pgSQL, hstore and optional pgvector HNSW |

`pg_main.c` composes the PostgreSQL main loop and backend glue. The glue also contains a separate single-user feed for initialization. The frontend translation units compile independently, with no dependency on a live backend MemoryContext or exception stack. Keep this boundary when adding language bindings. Only the installed headers describe application APIs. The exported PostgreSQL backend symbols required by loadable modules follow the engine build, not a stable public extension ABI.

## Maintenance priorities

1. Rebase security fixes from the maintained PostgreSQL 17 branch before widening the trust boundary. Compare catalog versions, generated headers and loadable modules. Old WebAssembly scripts and the historical design notes are not the native release procedure.
2. Verify restart in another process, including failed initialization, transaction rollback, crash recovery and storage exhaustion. Preserve the original directory on failure. Never paper over unexpected failures by increasing the regression allowlist.
3. Exercise each extension with its own SQL and real workloads. Separately evaluate shared preloading, background workers, process signals, file access and unload behavior. Runtime extensions share the application's crash domain.
4. Test application migrations on a maintained PostgreSQL server alongside embedded tests. Keep a separate server suite for authentication, concurrent transactions, isolation and multi-client behavior.

See [架构审查](architecture.md) for the design tradeoffs.

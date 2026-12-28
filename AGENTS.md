# Working in pglite-native

The default and development branch is `native`. The engine derives from PostgreSQL 17.5 (`5e2f3df49d`) and the native integration at `dbe81ff91c`. Preserve PostgreSQL attribution and the licenses applicable to PGlite and extensions. File project issues only in `duanfuxiang0/pglite-native` unless the user specifically requests another repository.

Read [the architecture review](pglite-native/docs/architecture.md) and [source map](pglite-native/docs/code-boundary.md) before changing backend code. Dated design documents and WASM scripts describe earlier work.

- Build with `./build.sh build`, or `./build.sh` to also run the native contracts. Run `./build.sh test` against an existing build.
- Exercise a binding with `./bindings/test.sh python` or all eight with `./bindings/test.sh`. Run `python3 bindings/python/test_transactions.py` for the integration example.
- After backend or protocol changes run `./build.sh regress`. Check the actual diffs against [the documented baseline](pglite-native/docs/regress-known-failures.md). Do not loosen expected outputs to make tests pass.
- For optional pgvector use `git submodule update --init pglite/vector` followed by `./build.sh vector`. Run `./build.sh release` to verify packaging in a relocated directory.
- Test instrumentation in its own build tree. See [debugging](pglite-native/docs/debugging.md) for platform differences.

Keep the host frontend in `pgl_capi.c` and `pgl_fe.c` independent of PostgreSQL memory contexts, error jumps and backend globals. Backend code follows PostgreSQL style with tabs, `postgres.h` first, `ereport` for backend errors and memory contexts for backend allocations. The published API is in `pglite/includes/pglite.h` and `pglite/includes/pglite-protocol.h`.

Use one directory per worker process. Never delete a database before terminal shutdown. Keep engine changes narrowly guarded, preserve the host's signal handlers, cwd, locale and environment, and add a focused contract for each behavior change. Do not publish local links, generated distributions or user data. Preserve unrelated work.

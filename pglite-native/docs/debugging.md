# Debugging a native build

Start in the repository root. A configure flag change rebuilds PostgreSQL objects. Use a separate checkout for instrumented builds so the examples and a release never accidentally load an instrumented library.

```sh
JOBS=4 DEBUG=true ./build.sh build
./build.sh test
PGLITE_NATIVE_DIST="$PWD/dist" PGLITE_DEBUG=1 ./native-tests/t_bind_params
```

The native test runner prints the log directory. Debug logging can contain SQL, data and paths. Inspect before sharing. To debug a failing query, inspect `pglite_error_sqlstate`, `pglite_error_message`, detail, hint and position on the connection before running another query. Use the [C header](../../pglite/includes/pglite.h) for ownership rules.

## First checks

| Symptom | Check |
| --- | --- |
| Open fails | Use a private directory, with an existing writable parent. Confirm no other process owns the root. Check the descriptor, version, control file and WAL. Keep a copy of suspect data before doing anything else. |
| Helper missing | Keep the complete installation together and `bin/pglite-initdb` executable. Unset stale `PGLITE_NATIVE_DIST`, `PGLITE_DIST` or `PGLITE_INITDB_HELPER` overrides. Only trust paths you control. |
| Connection fails | Inspect stderr for the first backend error. Verify OS shared-memory limits, permission to isolate cwd on Linux, the default database and the installation layout. Use a fresh process after a startup failure. |
| A second database will not open | One root and a single active connection per process. Use separate worker processes with separate directories. `pglite_shutdown` cannot be undone. |
| The next SQL command reports `25P02` | Roll back the failed transaction or roll back to a savepoint before retrying. |
| Extension lookup or symbol error | Check `dist/share/postgresql/extension`, `dist/lib/postgresql`, architecture, headers and linkage to this build. Avoid loading a second PostgreSQL backend library into the same process. |
| Wire connection refused | The parent directory must be private and its socket path short and unused. The shell creates a new private directory for each run. |
| A test differs from upstream | Inspect the complete diff named by `./build.sh regress`. Review the [baseline](regress-known-failures.md) before treating a difference as expected. |

## Instrumentation

```sh
./build.sh sanitize
```

Linux with GCC runs AddressSanitizer and UndefinedBehaviorSanitizer. Leak detection is disabled by default because PG keeps process-lifetime allocations. The native stack-depth check compares real frame addresses on supported compilers so ASan's fake stack does not trip the guard. macOS uses UBSan. On Darwin, ASan can fail internally during stack handling or pthread teardown after PostgreSQL error recovery via `siglongjmp`. Both Apple Clang and Homebrew LLVM exhibited this. An explicit `SANITIZERS=address,undefined ./build.sh sanitize` allows reproducing it. Clang's function-pointer type check is disabled for PostgreSQL's legacy generic callback casts, including expression-tree walkers and hash tables. No clean Darwin ASan or leak check is claimed.

## Debugging SQL from a terminal

```sh
./dist/bin/pglite ./demo-db -c 'SHOW fsync'
./dist/bin/pglite ./demo-db -f schema.sql
printf 'SELECT 42;\n' | ./dist/bin/pglite ./demo-db
```

For a tool that needs to choose the socket path, run `dist/bin/pglite-wire DATA_DIR SOCKET_PATH` and wait for the READY line. With a socket named `.s.PGSQL.55444`, run `dist/bin/psql -X -h SOCKET_DIRECTORY -p 55444 -U postgres -d postgres`. Send SIGTERM to the standalone bridge after the client exits and wait for shutdown. Never point a shell and application at the same active root.

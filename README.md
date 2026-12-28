# pglite-native

Run a PostgreSQL 17 backend **inside a native application**. Link one shared library, open a local directory and use PostgreSQL SQL, types, constraints, transactions and selected extensions. Ordinary queries need no database service, TCP port, container or WebAssembly runtime.

The `native` branch is the main development line. This independent project builds on [PostgreSQL](https://www.postgresql.org/), [PGlite](https://github.com/electric-sql/pglite) and [postgres-pglite](https://github.com/duanfuxiang0/postgres-pglite). The implementation is experimental and based on **PostgreSQL 17.5**, an older minor release. Use it with trusted code, local data and SQL. It runs as the database superuser inside your process.

[架构审查与适用场景](pglite-native/docs/architecture.md) · [Eight bindings](bindings/README.md) · [PostgreSQL compatibility](pglite-native/docs/regress-known-failures.md) · [Benchmarks](benchmarks/README.md)

## Build and try it

Use a regular user on a 64-bit macOS or Linux host. Install a C/C++ toolchain, GNU Make, Bison 3+, Flex, Perl, pkg-config, zlib, libxml2 and libxslt. On macOS install Xcode Command Line Tools and run `brew install bison pkgconf`. On Debian or Ubuntu:

```sh
sudo apt-get install build-essential bison flex perl pkg-config zlib1g-dev libxml2-dev libxslt1-dev
```

```sh
git clone --branch native https://github.com/duanfuxiang0/pglite-native.git
cd pglite-native
./build.sh build
./dist/bin/pglite ./demo-db -c "SELECT version()"
./dist/bin/pglite ./demo-db
```

The shell starts a temporary, single-client Unix socket bridge to the bundled `psql`. Use `\q` to quit, `-f schema.sql` to run a file, or pipe SQL on standard input. The socket lives in a private directory. The bridge trusts its client. Never expose it to other users. A shell cannot open an application’s already locked directory.

### Embed it

Run this from the repository root after building. Python uses the standard library's `ctypes`.

```sh
PYTHONPATH=bindings/python python3 - <<'PY'
from pglite_native import Database

with Database("./demo-db") as db:
    db.query("CREATE TABLE IF NOT EXISTS notes (id serial PRIMARY KEY, body jsonb)")
    result = db.query(
        "INSERT INTO notes(body) VALUES ($1::jsonb) RETURNING id, body->>'text'",
        ['{"text":"hello, PostgreSQL"}'],
    )
    print(result.rows[0])
PY
```

Or compile a C application against the installed headers and library.

```sh
export PKG_CONFIG_PATH="$PWD/dist/lib/pkgconfig"
cc -std=c11 bindings/c/example.c $(pkg-config --cflags --libs pglite) -o /tmp/visits
/tmp/visits ./demo-db
/tmp/visits ./demo-db
```

The second run appends a row in a new process. See [the public C header](pglite/includes/pglite.h) for parameter binding, reusable statements, binary values, streaming COPY, callbacks, cancellation and error fields. [Examples for Node.js, Python, Java, Go, Rust, C++, C and Zig](bindings/README.md) use that same C ABI. Bindings build locally from this tree.

## Where it fits

| Workload | What to expect |
| --- | --- |
| A local tool with PostgreSQL-specific queries | JSONB, arrays, `RETURNING`, PL/pgSQL, transactions, WAL and persistent indexes in a managed directory. |
| A repository or migration test suite | Run schema and query tests in a dedicated process. Reuse one session with `BEGIN` and `ROLLBACK` where appropriate. See the [working Python tests](bindings/python/test_transactions.py). |
| A small local vector index | Build the pinned [pgvector](https://github.com/pgvector/pgvector) module. The smoke test creates an HNSW index and checks a nearest neighbor. |
| Concurrent clients, authentication, replication, parallel query, background workers or hard crash isolation | Use a PostgreSQL server for these workloads and tests. |

**One process, one root, one resident backend, one active connection.** All calls are synchronous. The first open of a new directory runs a short-lived `pglite-initdb` helper. Normal queries run on a dedicated backend thread through a private `socketpair`. Linux requires `unshare(CLONE_FS)` for a thread-local working directory. Some container policies block it.

Disconnect rolls back an open transaction and runs `DISCARD ALL`. C's `pglite_close` releases the handle while retaining the backend and lock for a compatible reopen. `pglite_shutdown` checkpoints on normal shutdown and releases the lock. Shutdown is final for the process. Language wrappers use terminal shutdown on close or drop. Give separate workers separate directories. Do not point stock PostgreSQL at those directories.

## Extensions

PL/pgSQL is installed during initialization. The package also includes `hstore`. Run `CREATE EXTENSION hstore` once per database. For optional pgvector 0.8.0:

```sh
git submodule update --init pglite/vector
./build.sh vector
./dist/bin/pglite ./demo-db -c 'CREATE EXTENSION IF NOT EXISTS vector'
./dist/bin/pglite ./demo-db -c "SELECT '[1,2,3]'::vector <-> '[1,2,4]'::vector"
```

Extensions need matching PostgreSQL headers, build options, symbols and runtime files. A crash in a native extension can take down the whole application. No compatibility guarantee applies to arbitrary server binaries or PGXS modules.

## Verification and packaging

```sh
./build.sh                 # configure, build and run the native contracts
./bindings/test.sh         # all eight toolchains, or pass e.g. c python javascript
./build.sh regress         # upstream regression SQL through the local wire bridge
./build.sh release         # relocate, link a consumer, reopen, exercise psql and package
./build.sh sanitize        # use a separate checkout for an instrumented build
```

On Apple Silicon macOS and Linux ARM64, **54 native tests passed**. Of 222 PostgreSQL regression tests run serially, **207 passed and 15 differed**. The runner fails on any new failing test name or incomplete run. Review [the actual differences](pglite-native/docs/regress-known-failures.md) before drawing conclusions about compatibility.

The [C benchmark](benchmarks/README.md) includes timings and raw samples for SQLite and pglite-native, with and without statement reuse. PostgreSQL was slower in these tests. Batching reduced a 5,000-row insert from 110.30 ms to 8.24 ms on an M1 Pro.

Ship the complete `dist/` tree, including `bin/pglite-initdb`, `share/postgresql`, the extension modules and `lib/libpglite.dylib` or `lib/libpglite.so`. Keep installation assets separate from writable database roots. `./build.sh release` creates a verified local `dist-release.tar.gz`. Build on the target platform.

## Source and licensing

See [the source map](pglite-native/docs/code-boundary.md) and [debugging guide](pglite-native/docs/debugging.md). The repository preserves PostgreSQL history, contributions from the PGlite ecosystem and the original license notices. See [COPYRIGHT](COPYRIGHT), [NOTICE](NOTICE) and [the Apache license for applicable portions](LICENSES/Apache-2.0.txt).

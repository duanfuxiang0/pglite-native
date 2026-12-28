# Language bindings

All eight entry points run the same native PostgreSQL library. Build the runtime from the repository root with `./build.sh build`. A scripting language does not require installing the other seven toolchains. Files here are source distributions. There are no required package registry downloads for the bindings.

```sh
./bindings/test.sh python javascript  # select any subset
./bindings/test.sh                    # exercise all eight
python3 bindings/python/test_transactions.py
```

Each selected example runs twice, in separate processes on the same fresh directory. The runner checks the generated IDs (1 then 2), the exact text `O'Reilly 🐘`, and a SQL NULL. The higher-level examples also check SQLSTATE `22012` after division by zero. Python includes a transaction-per-test example with `jsonb`, `ON CONFLICT`, rollback and a unique-key error.

| Language | Integration | Source and example |
| --- | --- | --- |
| [C](c/example.c) | C11, pkg-config | [Header](../pglite/includes/pglite.h) · [consumer](c/example.c) |
| [C++](cpp/example.cpp) | C++17, RAII, `std::optional` | [Header](cpp/pglite.hpp) · [consumer](cpp/example.cpp) |
| [Python](python/example.py) | Python 3.9+, `ctypes`, context manager | [Module](python/pglite_native.py) · [consumer](python/example.py) |
| [JavaScript](javascript/example.js) | Node.js 20+, Node-API, C++17 | [Addon](javascript/addon.cpp) · [consumer](javascript/example.js) |
| [Java](java/Example.java) | 64-bit JDK 22+ FFM, `AutoCloseable` | [Class](java/Pglite.java) · [consumer](java/Example.java) |
| [Go](go/cmd/example/main.go) | Go 1.21+, cgo and pkg-config | [Module](go/pglite.go) · [consumer](go/cmd/example/main.go) |
| [Rust](rust/examples/visits.rs) | Rust 2021 edition, Cargo 1.83+ for the lockfile, no crates | [Crate](rust/src/lib.rs) · [consumer](rust/examples/visits.rs) |
| [Zig](zig/example.zig) | Zig 0.16.0, `@cImport`, libc | [Module](zig/pglite.zig) · [consumer](zig/example.zig) |

## Run one example by hand

Start in the repository root. The commands below can share a database if you run them one at a time. Each invocation inserts a new row.

```sh
export PGLITE_NATIVE_DIST="$PWD/dist"
export PKG_CONFIG_PATH="$PGLITE_NATIVE_DIST/lib/pkgconfig"
mkdir -p bindings/build
db="$PWD/demo-db"

cc -std=c11 bindings/c/example.c $(pkg-config --cflags --libs pglite) -o bindings/build/c
./bindings/build/c "$db"

c++ -std=c++17 bindings/cpp/example.cpp $(pkg-config --cflags --libs pglite) -o bindings/build/cpp
./bindings/build/cpp "$db"

python3 bindings/python/example.py "$db"

./bindings/javascript/build.sh
node bindings/javascript/example.js "$db"

javac -encoding UTF-8 -d bindings/build bindings/java/Pglite.java bindings/java/Example.java
java --enable-native-access=ALL-UNNAMED -cp bindings/build Example "$db"

(cd bindings/go && CGO_ENABLED=1 go run ./cmd/example "$db")

cargo run --offline --manifest-path bindings/rust/Cargo.toml --example visits -- "$db"

zig build-exe bindings/zig/example.zig -lc -Idist/include -Ldist/lib -lpglite \
    -rpath "$PWD/dist/lib" -femit-bin=bindings/build/zig
./bindings/build/zig "$db"
```

Node needs matching development headers. Set `NODE_INCLUDE` to the directory containing `node_api.h` if they live outside Node's prefix. Run blocking work away from latency-sensitive event loops. For a Rust application consuming the crate as a path dependency, make the dynamic library discoverable to your final executable (e.g. set its rpath). A dependency's example link flags do not set the final application's rpath.

## Shared contract

- Use a dedicated directory owned by the application. The parent must exist. Use one process per concurrently active database. Closing the wrappers or dropping the database performs **terminal shutdown**. Keep one object per test process, or run each fixture in its own process.
- The common `query` operation accepts **one** SQL statement. Bind UTF-8 strings or a language null to PostgreSQL `$1`, `$2`, etc. For ambiguous parameters, cast them in SQL, e.g. `$1::jsonb`. Embedded NUL is invalid. An empty string and SQL NULL are distinct.
- Results contain ordered column names and rows of nullable text. No automatic date, number or JSON mapping is assumed. Go uses `*string`, Rust and C++ use optional strings. Zig borrows values until `Result.deinit()`. In C, cell access uses **column then row**, and callers own results and error strings.
- Errors inside a transaction require `ROLLBACK` or `ROLLBACK TO SAVEPOINT` before continuing. SQLSTATE is more stable than a localized error message. In C, copy error fields before the next operation. In Node read `error.code`, Python `error.sqlstate`, Java `DatabaseException.sqlstate`, Go `Error.SQLState`, Rust `Error.sqlstate`, C++ `Error::sqlstate` and Zig `db.sqlstate()`.
- Use [C](../pglite/includes/pglite.h) for the extended surface, including reusable statements, binary format, streaming COPY, cursors, callback notifications and cancellation. Bindings intentionally expose a smaller, synchronous query API. Serialize calls and never invoke the API from a result callback.

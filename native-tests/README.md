# Native runtime contracts

From the repository root, `./build.sh` builds the library and runs every `t_*.c` program, including `t_contract_*.c`. Use `./build.sh test` to repeat the tests against an existing build. The runner prints a private log directory, flags PANIC and sanitizer diagnostics, and fails on a nonzero exit. Test databases are created separately from the installation tree.

```sh
./build.sh build
make -C native-tests t_bind_params
PGLITE_NATIVE_DIST="$PWD/dist" ./native-tests/t_bind_params
make -C native-tests test-contract
```

The [architecture review](../pglite-native/docs/architecture.md) describes the runtime contract. Run [upstream regression SQL](../pglite-native/docs/regress-known-failures.md), [bindings](../bindings/README.md) and the optional `./build.sh vector` check separately. Use a dedicated checkout for `./build.sh sanitize`.

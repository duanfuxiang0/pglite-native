# Native examples

The C examples now live in [bindings/c](../bindings/c). The [other seven language examples](../bindings/README.md) use the same application interface. Run `./native-example/test.sh` from the repository root to build and test C and C++. For measured workloads and the SQLite comparison, see [benchmarks](../benchmarks/README.md).

The old examples relied on an internal startup API and pre-populated fixed temporary paths. They are preserved in the history of the [original engine](https://github.com/duanfuxiang0/postgres-pglite/tree/dbe81ff91c09a1d177dae571c641574a12c02953/native-example).

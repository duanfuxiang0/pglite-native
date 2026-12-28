#!/usr/bin/env bash
# Compile real consumers, then restart each one on its own persisted database.
set -euo pipefail
cd "$(dirname "$0")"
root="$(cd .. && pwd)"
export PGLITE_NATIVE_DIST="${PGLITE_NATIVE_DIST:-$root/dist}"
export PKG_CONFIG_PATH="$PGLITE_NATIVE_DIST/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
pkg-config --exists pglite || { echo "Build the runtime first: ./build.sh build" >&2; exit 1; }
mkdir -p build
out="$PWD/build"
work="$(mktemp -d "${TMPDIR:-/tmp}/pglite-bindings-XXXXXX")"
trap 'rm -rf "$work"' EXIT
if [[ $# == 0 ]]; then set -- c cpp python javascript go java rust zig; fi
for language in "$@"; do
    echo "Testing $language"
    case "$language" in
        c)
            "${CC:-cc}" -std=c11 -Wall -Wextra c/example.c $(pkg-config --cflags --libs pglite) -o "$out/c"
            run=("$out/c") ;;
        cpp)
            "${CXX:-c++}" -std=c++17 -Wall -Wextra cpp/example.cpp $(pkg-config --cflags --libs pglite) -o "$out/cpp"
            run=("$out/cpp") ;;
        python) run=("${PYTHON:-python3}" python/example.py) ;;
        javascript)
            bash javascript/build.sh
            run=(node javascript/example.js) ;;
        go)
            (cd go && CGO_ENABLED=1 "${GO:-go}" build -o "$out/go" ./cmd/example)
            # Older cgo toolchains can invalidate the ad hoc signature when
            # rewriting DWARF data after the macOS linker has signed the file.
            if [[ $(uname -s) = Darwin ]] && ! codesign --verify "$out/go" 2>/dev/null; then
                codesign -f -s - "$out/go"
            fi
            run=("$out/go") ;;
        java)
            javac -encoding UTF-8 -d "$out" java/{Pglite,Example}.java
            run=(java --enable-native-access=ALL-UNNAMED -cp "$out" Example) ;;
        rust)
            (cd rust && cargo build --offline --example visits)
            run=(rust/target/debug/examples/visits) ;;
        zig)
            zig build-exe zig/example.zig -lc -I"$PGLITE_NATIVE_DIST/include" \
                -L"$PGLITE_NATIVE_DIST/lib" -lpglite -rpath "$PGLITE_NATIVE_DIST/lib" -femit-bin="$out/zig"
            run=("$out/zig") ;;
        *) echo "Unknown binding: $language" >&2; exit 2 ;;
    esac
    for i in 1 2; do
        expected="$(printf "%d\tO'Reilly 🐘\tNULL" "$i")"
        log="$out/$language-$i.log"
        if ! actual="$("${run[@]}" "$work/$language" 2>"$log")" ||
           [[ "$actual" != "$expected" ]] || grep -q 'PANIC:' "$log"; then
            cat "$log" >&2
            echo "$language run $i failed. Expected '$expected', got '$actual'" >&2
            exit 1
        fi
    done
    echo "PASS $language (two processes)"
done

#!/bin/sh
# run-one.sh <test-name> — rebuild ONE native test and run it with output on
# your terminal.  This is the fast debug loop; do not use ./build.sh test for
# iterating on a single test (it rebuilds everything, ~90s).
#
#   native-tests/run-one.sh t_libpq_compat
#   native-tests/run-one.sh t_libpq_compat --gdb     # run under gdb batch
#
# Exit code is the test's exit code.  Crash stacks: see docs/debugging.md.

set -e
cd "$(dirname "$0")"
ROOT="$(cd .. && pwd)"
export PGLITE_NATIVE_DIST="${PGLITE_NATIVE_DIST:-$ROOT/dist}"

name="${1:?usage: run-one.sh <test-name> [--gdb]}"
mode="${2:-}"

if [ ! -f "$name.c" ]; then
    echo "no such test: native-tests/$name.c" >&2
    exit 2
fi

# Build only what changed: test_util.o + this test.  Uses the same rules as
# the Makefile so flags stay identical.
make -s test_util.o "$name"

case "$mode" in
--gdb)
    # Batch gdb: run to crash/exit, then print the backtrace of every thread.
    # detach-on-fork keeps the wire-server child out of the debugger.
    exec gdb -q -batch \
        -ex "set follow-fork-mode parent" \
        -ex "set detach-on-fork on" \
        -ex "handle SIGPIPE nostop noprint pass" \
        -ex run \
        -ex "thread apply all bt" \
        --args "./$name"
    ;;
*)
    # ulimit -c 0: skip multi-second systemd-coredump writes during iteration.
    # When you WANT the core, run without this script or see docs/debugging.md.
    ( ulimit -c 0; exec "./$name" )
    ;;
esac

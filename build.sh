#!/bin/bash
#
# build.sh — One-shot build & test for pglite-native (libpglite.so)
#
# Usage:
#   ./build.sh              # build + test (release)
#   ./build.sh build        # build only
#   ./build.sh test         # test only (requires prior build)
#   ./build.sh clean        # remove build artifacts
#   DEBUG=true ./build.sh   # debug build + test
#
# Environment variables:
#   DEBUG=true           — debug build (adds -gsource-map, no optimisation)
#   JOBS=N               — parallelism for make (default: nproc)
#   INSTALL_PREFIX       — path to dependency libs (libxml2, libxslt, …)
#   SKIP_TESTS=true      — skip the test phase even in the default mode
#   SKIP_CONFIGURE=true  — force-skip ./configure even if it would normally run
#   FORCE_CONFIGURE=true — force re-run ./configure even if config.status exists
#

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"

# ── tunables ────────────────────────────────────────────────────────────
DIST_DIR="$SCRIPT_DIR/dist"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 4)}"
PGLITE_BASE_CFLAGS="-D__PGLITE__ -DPGLITE_NATIVE_BUILD"

if [ "${SANITIZE:-}" = true ]; then
    PGLITE_BASE_CFLAGS="$PGLITE_BASE_CFLAGS -fsanitize=address,undefined -fno-omit-frame-pointer"
    export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0,abort_on_error=1}"
    export UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1,print_stacktrace=1}"
fi

if [ "${DEBUG:-}" = true ]; then
    PGLITE_CFLAGS="$PGLITE_BASE_CFLAGS -g -gsource-map --no-wasm-opt"
else
    PGLITE_CFLAGS="$PGLITE_BASE_CFLAGS -g"
    unset DEBUG 2>/dev/null || true
fi

# ── colours (no-op when stdout is not a terminal) ──────────────────────
if [ -t 1 ]; then
    BOLD='\033[1m'  GREEN='\033[32m'  RED='\033[31m'
    YELLOW='\033[33m'  CYAN='\033[36m'  RESET='\033[0m'
else
    BOLD='' GREEN='' RED='' YELLOW='' CYAN='' RESET=''
fi

info()  { echo -e "${BOLD}${CYAN}[INFO]${RESET}  $*"; }
ok()    { echo -e "${BOLD}${GREEN}[OK]${RESET}    $*"; }
warn()  { echo -e "${BOLD}${YELLOW}[WARN]${RESET}  $*"; }
fail()  { echo -e "${BOLD}${RED}[FAIL]${RESET}  $*"; }
step()  { echo -e "\n${BOLD}── $* ──${RESET}"; }

die() { fail "$@"; exit 1; }

timer_start() { _T_START=$(date +%s); }
timer_show()  {
    local elapsed=$(( $(date +%s) - _T_START ))
    local m=$(( elapsed / 60 ))  s=$(( elapsed % 60 ))
    echo -e "  ${CYAN}elapsed: ${m}m${s}s${RESET}"
}

# ── step functions ─────────────────────────────────────────────────────

do_configure() {
    step "Step 1/5: configure"
    timer_start

    local CONFIG_STATUS="config.status"
    local RUN_CONFIGURE=false

    if [ "${SKIP_CONFIGURE:-}" = true ]; then
        warn "SKIP_CONFIGURE=true — skipping"
        return 0
    fi

    if [ ! -f "$CONFIG_STATUS" ]; then
        info "config.status missing — running ./configure"
        RUN_CONFIGURE=true
    elif [ "${FORCE_CONFIGURE:-}" = true ]; then
        info "FORCE_CONFIGURE=true — re-running ./configure"
        RUN_CONFIGURE=true
    else
        # Reconfigure if prefix drifted (e.g. old /install/pglite build cache)
        local CONFIGURED_PREFIX
        CONFIGURED_PREFIX="$(grep '^S\["prefix"\]=' "$CONFIG_STATUS" 2>/dev/null \
            | sed 's/^S\["prefix"\]="//;s/"$//')"

        if [ -n "$CONFIGURED_PREFIX" ] && [ "$CONFIGURED_PREFIX" != "$DIST_DIR" ]; then
            info "prefix mismatch ($CONFIGURED_PREFIX != $DIST_DIR) — re-running ./configure"
            RUN_CONFIGURE=true
        else
            info "config.status is up-to-date — skipping ./configure"
        fi
    fi

    if [ "$RUN_CONFIGURE" = true ]; then
        # Default to e2fs/libuuid for Linux builds; allow override.
        local UUID_TYPE="${PGLITE_UUID_TYPE:-e2fs}"

        # Auto-detect library path
        local LIBDIR="${INSTALL_PREFIX:-/usr}/lib"
        if [ -d "/usr/lib/x86_64-linux-gnu" ] && [ -z "${INSTALL_PREFIX:-}" ]; then
            LIBDIR="/usr/lib/x86_64-linux-gnu"
        fi

        info "uuid=$UUID_TYPE  libdir=$LIBDIR"

        LDFLAGS_SL="-shared" \
        CFLAGS="${PGLITE_CFLAGS} -fPIC -Wno-declaration-after-statement -Wno-macro-redefined -Wno-unused-function -Wno-missing-prototypes -Wno-incompatible-pointer-types" \
        ./configure \
            --disable-spinlocks --disable-largefile \
            --without-llvm --without-pam --with-openssl=no \
            --without-readline --without-icu \
            --with-includes="${INSTALL_PREFIX:-/usr}/include:${INSTALL_PREFIX:-/usr}/include/libxml2:$(pwd)/pglite/includes" \
            --with-libraries="$LIBDIR" \
            --with-uuid="$UUID_TYPE" --with-zlib --with-libxml --with-libxslt \
            --with-template=emscripten \
            --prefix="$DIST_DIR" \
        || die "configure failed"

        info "cleaning stale objects to avoid non-PIC link artifacts"
        make -C src/backend clean >/dev/null 2>&1 || true
        make -C src/common clean >/dev/null 2>&1 || true
        make -C src/port clean >/dev/null 2>&1 || true
        make -C src/timezone clean >/dev/null 2>&1 || true
    fi

    timer_show
}

do_headers() {
    step "Step 2/5: generate headers & clean stale symlinks"
    timer_start

    rm -f src/include/utils/header-stamp \
          src/include/nodes/header-stamp \
          src/include/storage/header-stamp
    find src/include -type l ! -exec test -e {} \; -delete 2>/dev/null || true

    make -C src/backend generated-headers \
        || die "header generation failed"

    ok "headers generated"
    timer_show
}

do_backend() {
    step "Step 3/5: compile & install PostgreSQL core"
    timer_start

    # ── compile ────────────────────────────────────────────────────────
    # The top-level `make` also builds src/bin (pg_waldump etc.) which may
    # have link errors irrelevant to pglite.  Build only the components we
    # actually need for the .so.
    local COMPONENTS=(
        "src/common"
        "src/port"
        "src/timezone"
        "src/backend/utils/mb/conversion_procs"
        "src/backend/snowball"
        "src/include"
        "src/interfaces"
        "src/backend/replication/libpqwalreceiver"
        "src/backend/replication/pgoutput"
        "src/pl/plpgsql/src"
    )

    for comp in "${COMPONENTS[@]}"; do
        PGLITE_BUILD_MODE=so make PORTNAME=emscripten -j"$JOBS" -C "$comp" all 2>&1 \
            || die "compile failed in $comp"
    done

    # Build backend static archives needed by libpglite.so without linking
    # the standalone postgres executable (which is not required here).
    PGLITE_BUILD_MODE=so make PORTNAME=emscripten -j"$JOBS" -C src/backend postgres-pglite 2>&1 \
        || die "compile failed in src/backend (postgres-pglite)"

    ok "compilation finished"

    # ── install ────────────────────────────────────────────────────────
    for comp in "${COMPONENTS[@]}"; do
        PGLITE_BUILD_MODE=so make PORTNAME=emscripten -C "$comp" install 2>&1 \
            || die "install failed in $comp"
    done

    ok "install finished  ->  $DIST_DIR/"
    timer_show
}

do_pglite_so() {
    step "Step 4/5: build libpglite.so"
    timer_start

    local PGLITE_EMSCRIPTEN_FLAGS="-shared -o pglite.so"
    PGLITE_BUILD_MODE=so \
    PGLITE_CFLAGS="$PGLITE_CFLAGS $PGLITE_EMSCRIPTEN_FLAGS" \
    make PORTNAME=emscripten -j"$JOBS" -C src/backend/ install-pglite \
        || die "pglite.so build failed"

    # The Makefile installs to the --prefix from ./configure which may be
    # dist-user/ (the original default).  Create a dist -> <actual> symlink
    # so that native-tests/Makefile and users can always use ./dist/.
    local ACTUAL_PREFIX
    ACTUAL_PREFIX="$(grep '^S\["prefix"\]' config.status 2>/dev/null \
        | sed 's/^S\["prefix"\]="//;s/"$//' || echo "$DIST_DIR")"

    if [ -n "$ACTUAL_PREFIX" ] && [ "$ACTUAL_PREFIX" != "$DIST_DIR" ] \
       && [ -f "$ACTUAL_PREFIX/lib/pglite.so" ]; then
        rm -f "$DIST_DIR"
        ln -sfn "$ACTUAL_PREFIX" "$DIST_DIR"
        info "symlinked dist -> $(basename "$ACTUAL_PREFIX")"
    fi

    if [ -f "$DIST_DIR/lib/pglite.so" ]; then
        ok "pglite.so installed  ->  $DIST_DIR/lib/pglite.so"
        ls -lh "$DIST_DIR/lib/pglite.so"
    else
        die "pglite.so not found at $DIST_DIR/lib/pglite.so"
    fi

    # ── initdb helper ──────────────────────────────────────────────────
    # Bootstrap and the post-bootstrap single-user feed must run in separate
    # processes.  This tiny helper re-execs itself for the second phase.
    info "building initdb helper..."
    mkdir -p "$DIST_DIR/bin"
    local HELPER_SAN=""
    if [ "${SANITIZE:-}" = true ]; then
        HELPER_SAN="-fsanitize=address,undefined -fno-omit-frame-pointer"
    fi
    "${CC:-gcc}" -O2 -g $HELPER_SAN \
        -I"$SCRIPT_DIR/pglite/includes" \
        -o "$DIST_DIR/bin/pglite-initdb" \
        "$SCRIPT_DIR/pglite-native/pglite_initdb_tool.c" \
        "$DIST_DIR/lib/pglite.so" \
        -Wl,-rpath,'$ORIGIN/../lib'
    ok "pglite-initdb installed -> $DIST_DIR/bin/pglite-initdb"

    info "building psql + libpq..."
    make PORTNAME=emscripten -C src/interfaces/libpq all -j"$JOBS" >/dev/null 2>&1 \
        || die "libpq build failed"
    rm -f src/bin/psql/psql
    make PORTNAME=emscripten -C src/bin/psql all -j"$JOBS" \
        LDFLAGS_EX="-Wl,-rpath,'\$\$ORIGIN/../lib'" >/dev/null 2>&1 \
        || die "psql build failed"
    cp src/interfaces/libpq/libpq.so "$DIST_DIR/lib/"
    ln -sf libpq.so "$DIST_DIR/lib/libpq.so.5"
    cp src/bin/psql/psql "$DIST_DIR/bin/"
    "${STRIP:-strip}" "$DIST_DIR/bin/psql" 2>/dev/null || true
    ok "psql installed        -> $DIST_DIR/bin/psql"

    info "building wire server tool..."
    "${CC:-gcc}" -O2 -g $HELPER_SAN \
        -I"$SCRIPT_DIR/pglite/includes" \
        "$SCRIPT_DIR/pglite-native/pglite_wire_server.c" \
        -o "$DIST_DIR/bin/pglite-wire" \
        -L"$DIST_DIR/lib" -lpglite \
        -Wl,-rpath,'$ORIGIN/../lib'
    ok "pglite-wire installed   -> $DIST_DIR/bin/pglite-wire"

    # ── headers ────────────────────────────────────────────────────────
    mkdir -p "$DIST_DIR/include"
    cp "$SCRIPT_DIR/pglite/includes/pglite.h" "$DIST_DIR/include/"
    cp "$SCRIPT_DIR/pglite/includes/pglite-protocol.h" "$DIST_DIR/include/"
    ok "headers installed    -> $DIST_DIR/include/"

    # ── pkg-config ─────────────────────────────────────────────────────
    mkdir -p "$DIST_DIR/lib/pkgconfig"
    cat > "$DIST_DIR/lib/pkgconfig/pglite.pc" <<EOF
prefix=$DIST_DIR
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: pglite
Description: Embedded PostgreSQL 17 as a C library
Version: 0.1.0
Libs: -L\${libdir} -Wl,-rpath,\${libdir} -lpglite
Cflags: -I\${includedir}
EOF
    ok "pkg-config installed -> $DIST_DIR/lib/pkgconfig/pglite.pc"

    timer_show
}

do_release() {
    step "Release packaging"
    timer_start

    local REL_DIR="$SCRIPT_DIR/dist-release"
    rm -rf "$REL_DIR"
    mkdir -p "$REL_DIR/lib/pkgconfig" "$REL_DIR/include" "$REL_DIR/bin"

    # Library: split debug info, strip the shipped copy.
    cp "$DIST_DIR/lib/libpglite.so" "$REL_DIR/lib/libpglite.so"
    objcopy --only-keep-debug "$REL_DIR/lib/libpglite.so" \
        "$REL_DIR/lib/libpglite.so.debug"
    strip --strip-unneeded "$REL_DIR/lib/libpglite.so"
    objcopy --add-gnu-debuglink="$REL_DIR/lib/libpglite.so.debug" \
        "$REL_DIR/lib/libpglite.so"
    ln -sf libpglite.so "$REL_DIR/lib/pglite.so"

    # Runtime files.
    cp -R "$DIST_DIR/share" "$REL_DIR/"
    cp -R "$DIST_DIR/bin/." "$REL_DIR/bin/"
    cp "$SCRIPT_DIR/pglite/includes/pglite.h" "$REL_DIR/include/"
    cp "$SCRIPT_DIR/pglite/includes/pglite-protocol.h" "$REL_DIR/include/"

    # pkg-config with the release prefix.
    cat > "$REL_DIR/lib/pkgconfig/pglite.pc" <<EOF
prefix=\${pcfiledir}/../..
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: pglite
Description: Embedded PostgreSQL 17 as a C library
Version: 0.1.0
Libs: -L\${libdir} -Wl,-rpath,\${libdir} -lpglite
Cflags: -I\${includedir}
EOF

    # Verify the release is self-contained: an external consumer builds and
    # runs using only pkg-config and the release directory.
    local VERIFY_DIR
    VERIFY_DIR="$(mktemp -d /tmp/pglite-release-verify-XXXXXX)"
    cat > "$VERIFY_DIR/consumer.c" <<'EOF'
#include <pglite.h>
#include <stdio.h>
#include <string.h>
int main(int argc, char **argv)
{
    pglite_database db = NULL;
    pglite_connection conn = NULL;
    pglite_result r = NULL;
    if (argc < 2) return 1;
    if (pglite_open(argv[1], &db) != PGLITE_SUCCESS) return 2;
    if (pglite_connect(db, &conn) != PGLITE_SUCCESS) return 3;
    if (pglite_query_ex(conn, "SELECT 'release-ok';", &r, NULL)
        != PGLITE_SUCCESS) return 4;
    int ok = strcmp(pglite_value_text(r, 0, 0), "release-ok") == 0;
    pglite_destroy_result(&r);
    pglite_disconnect(&conn);
    pglite_close(&db);
    return ok ? 0 : 5;
}
EOF
    PKG_CONFIG_PATH="$REL_DIR/lib/pkgconfig" \
        "${CC:-gcc}" -o "$VERIFY_DIR/consumer" "$VERIFY_DIR/consumer.c" \
        $(PKG_CONFIG_PATH="$REL_DIR/lib/pkgconfig" pkg-config --cflags --libs pglite) \
        || die "release consumer failed to build"
    mkdir -p "$VERIFY_DIR/db"
    cp -R "$REL_DIR/." "$VERIFY_DIR/db/"
    echo postgres > "$VERIFY_DIR/db/password"
    PGLITE_NATIVE_DIST="$VERIFY_DIR/db" "$VERIFY_DIR/consumer" "$VERIFY_DIR/db" \
        || die "release consumer failed to run"
    rm -rf "$VERIFY_DIR"
    ok "release consumer verified (pkg-config build + query)"

    tar -C "$SCRIPT_DIR" -czf "$SCRIPT_DIR/dist-release.tar.gz" \
        "$(basename "$REL_DIR")"
    ok "tarball -> $SCRIPT_DIR/dist-release.tar.gz"
    ls -lh "$REL_DIR/lib/libpglite.so" "$SCRIPT_DIR/dist-release.tar.gz"
    timer_show
}

do_test_regress() {
    step "PostgreSQL official regression suite (pg_regress over wire mode)"
    timer_start

    info "building pg_regress + regress.so..."
    make PORTNAME=emscripten -C src/test/regress pg_regress -j"$JOBS" >/dev/null 2>&1 \
        || die "pg_regress build failed"
    rm -f "$SCRIPT_DIR/src/test/regress/regress.so"
    make PORTNAME=emscripten -C src/test/regress regress.so -j"$JOBS" >/dev/null 2>&1 \
        || die "regress.so build failed"

    local RDIR
    RDIR="$(mktemp -d /tmp/pglite-regress-XXXXXX)"
    local SOCK_DIR="$RDIR/sock"
    local PORT=55444
    mkdir -p "$SOCK_DIR"
    cp -R "$DIST_DIR/." "$RDIR/db/"

    # Stock "make check" overlays the regression-specific tsearch sample
    # files (deliberately invalid affix variants etc.) into the instance's
    # share/tsearch_data; tsdicts depends on them.
    if [ -d "$SCRIPT_DIR/src/test/regress/data/tsearch_data" ]; then
        cp "$SCRIPT_DIR/src/test/regress/data/tsearch_data/"* \
            "$RDIR/db/share/tsearch_data/" 2>/dev/null || true
    fi

    # Boot once into "postgres" (creates cluster + pglite.json descriptor),
    # stop, add the conventional "regression" database via the single-user
    # feed, then serve with the backend booted directly into "regression".
    # Stock pg_regress --use-existing neither drops nor creates the test
    # database, and many expected outputs contain the database name.
    PGLITE_NATIVE_DIST="$RDIR/db" \
    TZ="America/Los_Angeles" \
    PGLITE_BACKEND_OPTIONS="max_prepared_transactions=2 log_autovacuum_min_duration=-1 datestyle=Postgres,MDY timezone=America/Los_Angeles" \
        "$RDIR/db/bin/pglite-wire" \
        "$RDIR/db" "$SOCK_DIR/.s.PGSQL.$PORT" > "$RDIR/server0.log" 2>&1 &
    local BOOT_PID=$!
    for _ in $(seq 1 120); do
        [ -S "$SOCK_DIR/.s.PGSQL.$PORT" ] && break
        kill -0 $BOOT_PID 2>/dev/null || { cat "$RDIR/server0.log"; die "bootstrap wire server died"; }
        sleep 1
    done
    kill -TERM $BOOT_PID 2>/dev/null
    wait $BOOT_PID 2>/dev/null || true
    rm -f "$SOCK_DIR/.s.PGSQL.$PORT"

    cat > "$RDIR/mkregress.sql" <<'SQL'
CREATE DATABASE regression TEMPLATE template0 ENCODING 'UTF8' LC_COLLATE 'C' LC_CTYPE 'C' STRATEGY file_copy;
SQL
    PGLITE_NATIVE_DIST="$RDIR/db" \
        "$RDIR/db/bin/pglite-initdb" --single-feed "$RDIR/db" template1 \
        "$RDIR/mkregress.sql" > "$RDIR/initdb.log" 2>&1 \
        || { cat "$RDIR/initdb.log"; die "create regression db failed"; }

    info "starting embedded wire server..."
    # pg_regress expects these session defaults (stock pg_regress sets them
    # before starting its temp instance; our backend starts inside
    # pglite-wire, so the environment must be set here).
    PGLITE_NATIVE_DIST="$RDIR/db" \
    PGDATABASE=regression \
    TZ="America/Los_Angeles" \
    PGTZ="America/Los_Angeles" PGDATESTYLE="Postgres, MDY" \
    PGLITE_BACKEND_OPTIONS="max_prepared_transactions=2 log_autovacuum_min_duration=-1 datestyle=Postgres,MDY timezone=America/Los_Angeles" \
        "$RDIR/db/bin/pglite-wire" \
        "$RDIR/db" "$SOCK_DIR/.s.PGSQL.$PORT" > "$RDIR/server.log" 2>&1 &
    local SERVER_PID=$!

    for _ in $(seq 1 120); do
        [ -S "$SOCK_DIR/.s.PGSQL.$PORT" ] && break
        kill -0 $SERVER_PID 2>/dev/null || { cat "$RDIR/server.log"; die "wire server died"; }
        sleep 1
    done
    [ -S "$SOCK_DIR/.s.PGSQL.$PORT" ] || die "wire server socket never appeared"

    # Stock pg_regress temp instances run with these postmaster settings.

    info "running pg_regress (serial, official parallel_schedule)..."
    local REGRESS_DIR="$SCRIPT_DIR/src/test/regress"
    local OUT_DIR="$RDIR/out"
    mkdir -p "$OUT_DIR"
    set +e
    local TESTS="${REGRESS_TESTS:-}"
    local TEST_ARGS=()
    if [ -n "$TESTS" ]; then
        TEST_ARGS=($TESTS)   # positional EXTRA-TEST args
    else
        TEST_ARGS=(--schedule="$REGRESS_DIR/parallel_schedule")
    fi
    (cd "$REGRESS_DIR" && PGUSER=postgres timeout 2400 ./pg_regress \
        --use-existing \
        --host="$SOCK_DIR" --port="$PORT" \
        --dbname=regression \
        --bindir="$DIST_DIR/bin" \
        --inputdir="$REGRESS_DIR" \
        --outputdir="$OUT_DIR" \
        --max-connections=1 \
        --dlpath="$REGRESS_DIR" \
        "${TEST_ARGS[@]}") \
        > "$RDIR/pg_regress.log" 2>&1
    local RC=$?
    set -e

    kill -TERM $SERVER_PID 2>/dev/null || true
    wait $SERVER_PID 2>/dev/null || true

    echo ""
    local PASSED FAILED
    PASSED=$(grep -c "^ok " "$RDIR/pg_regress.log" || true)
    FAILED=$(grep -c "^not ok" "$RDIR/pg_regress.log" || true)
    echo -e "${BOLD}pg_regress: $PASSED passed, $FAILED failed${RESET}"
    echo "  logs:    $RDIR/pg_regress.log"
    echo "  diffs:   $OUT_DIR/regression.diffs"
    if [ $RC -ne 0 ] && [ ! -f "$OUT_DIR/regression.diffs" ]; then
        tail -20 "$RDIR/pg_regress.log"
        die "pg_regress crashed (rc=$RC)"
    fi

    # Compare failures against the checked-in baseline
    # (pglite-native/regress-baseline.txt).  Only UNEXPECTED failures are
    # regressions; baseline tests that now pass should be removed from it.
    local BASELINE="$SCRIPT_DIR/pglite-native/regress-baseline.txt"
    if [ -f "$BASELINE" ]; then
        local ACTUAL_FILE EXPECTED_FILE
        ACTUAL_FILE="$RDIR/failed_actual.txt"
        EXPECTED_FILE="$RDIR/failed_expected.txt"
        grep "^not ok" "$RDIR/pg_regress.log" \
            | sed 's/^not ok [0-9]* *[-+] *//;s/ *[0-9]* ms$//' | sort -u \
            > "$ACTUAL_FILE"
        grep -vE "^\s*#|^\s*$" "$BASELINE" | awk '{print $1}' | sort -u \
            > "$EXPECTED_FILE"

        local UNEXPECTED FIXED
        UNEXPECTED=$(comm -23 "$ACTUAL_FILE" "$EXPECTED_FILE")
        FIXED=$(comm -13 "$ACTUAL_FILE" "$EXPECTED_FILE")

        if [ -n "$FIXED" ]; then
            echo ""
            echo -e "${GREEN}fixed since baseline (remove from regress-baseline.txt):${RESET}"
            echo "$FIXED" | sed 's/^/    /'
        fi
        if [ -n "$UNEXPECTED" ]; then
            echo ""
            echo -e "${RED}UNEXPECTED failures (not in baseline):${RESET}"
            echo "$UNEXPECTED" | sed 's/^/    /'
            die "regress regressions detected — see $OUT_DIR/regression.diffs"
        fi
        ok "all $FAILED failure(s) match the known-failure baseline"
    else
        [ "$FAILED" -eq 0 ] || warn "$FAILED regress test(s) failing — see $OUT_DIR/regression.diffs"
    fi
    timer_show
}

do_test() {
    step "Step 5/5: native tests"
    timer_start

    if [ ! -d native-tests ]; then
        warn "native-tests/ directory not found — skipping tests"
        return 0
    fi

    info "ensuring runtime files (bin/share) for initdb-driven tests..."
    PGLITE_BUILD_MODE=so make PORTNAME=emscripten -C src/backend install \
        || die "runtime install failed in src/backend"
    PGLITE_BUILD_MODE=so make PORTNAME=emscripten -C src/bin/initdb install \
        || die "runtime install failed in src/bin/initdb"

    info "building test binaries..."
    make -C native-tests clean 2>/dev/null || true
    make -C native-tests PGLITE_DIST_DIR="$DIST_DIR" ${SANITIZE:+SANITIZE="$SANITIZE"} all \
        || die "test compilation failed"

    info "running tests..."
    local PASSED=0  FAILED=0  KNOWN=0  XPASS=0  TOTAL=0
    local TEST_BINS
    TEST_BINS="$(cd native-tests && ls t_*.c 2>/dev/null | sed 's/\.c$//' | sort)"

    if [ -z "$TEST_BINS" ]; then
        die "no test sources (t_*.c) found in native-tests/"
    fi

    # Documented gaps that are scheduled for the protocol-engine milestone.
    # They are reported explicitly instead of being hidden from the suite.
    local KNOWN_FAIL_TESTS=""

    for t in $TEST_BINS; do
        TOTAL=$((TOTAL + 1))
        printf "  %-35s" "$t"
        # ulimit -c 0: a crashing test must not spend seconds writing a
        # systemd-coredump during the suite.  To debug a crash:
        #   native-tests/run-one.sh <t> --gdb     (or: coredumpctl info)
        if (ulimit -c 0; PGLITE_NATIVE_DIST="$DIST_DIR" "./native-tests/$t" > /tmp/pglite-test-$t.log 2>&1); then
            if [[ " $KNOWN_FAIL_TESTS " == *" $t "* ]]; then
                echo -e "${YELLOW}XPASS${RESET}  (remove from KNOWN_FAIL_TESTS)"
                XPASS=$((XPASS + 1))
            else
                echo -e "${GREEN}PASS${RESET}"
                PASSED=$((PASSED + 1))
            fi
        else
            if [[ " $KNOWN_FAIL_TESTS " == *" $t "* ]]; then
                echo -e "${YELLOW}KNOWN${RESET} (Phase 1: real interrupt/cancel)"
                KNOWN=$((KNOWN + 1))
            else
                echo -e "${RED}FAIL${RESET}"
                FAILED=$((FAILED + 1))
                echo "    log: /tmp/pglite-test-$t.log"
            fi
        fi
    done

    echo ""
    if [ "$FAILED" -eq 0 ] && [ "$XPASS" -eq 0 ]; then
        ok "all $TOTAL tests accounted for: $PASSED passed, $KNOWN known gaps"
    else
        fail "$FAILED failed, $XPASS unexpected pass(es), $KNOWN known gaps (of $TOTAL)"
    fi

    timer_show
    [ "$FAILED" -eq 0 ] && [ "$XPASS" -eq 0 ] || return 1
}

do_clean() {
    step "Cleaning build artifacts"
    make -C native-tests clean 2>/dev/null || true
    rm -rf "$DIST_DIR"
    # Also remove the old dist-user symlink/directory if it exists
    rm -rf dist-user
    ok "clean done"
}

# ── main entry point ───────────────────────────────────────────────────

main() {
    local cmd="${1:-all}"

    echo ""
    echo -e "${BOLD}pglite-native build system${RESET}"
    echo -e "  mode:  ${DEBUG:+debug}${DEBUG:-release}"
    echo -e "  jobs:  $JOBS"
    echo -e "  dist:  $DIST_DIR"
    echo ""

    case "$cmd" in
        regress)
            do_configure
            do_test_regress
            ;;
        sanitize)
            do_configure
            # Full clean of everything that goes into the .so so all objects
            # are rebuilt with sanitizer instrumentation.
            for comp in src/backend src/common src/port src/timezone \
                src/backend/utils/mb/conversion_procs src/backend/snowball \
                src/pl/plpgsql/src; do
                make PORTNAME=emscripten -C "$comp" clean >/dev/null 2>&1 || true
            done
            rm -f src/backend/pglite.o src/backend/pglite.so
            do_headers
            do_backend
            do_pglite_so
            do_test
            # Restore a normal (non-sanitized) build afterwards.
            warn "sanitized build finished; rerun ./build.sh build for a normal build"
            ;;
        release)
            do_configure
            do_headers
            do_backend
            do_pglite_so
            do_release
            ;;
        all)
            do_configure
            do_headers
            do_backend
            do_pglite_so
            if [ "${SKIP_TESTS:-}" != true ]; then
                do_test
            else
                warn "SKIP_TESTS=true — skipping test phase"
            fi
            echo ""
            ok "build complete"
            ;;
        build)
            do_configure
            do_headers
            do_backend
            do_pglite_so
            echo ""
            ok "build complete (tests skipped)"
            ;;
        test)
            if [ ! -f "$DIST_DIR/lib/pglite.so" ]; then
                die "pglite.so not found — run './build.sh build' first"
            fi
            do_test
            ;;
        clean)
            do_clean
            ;;
        *)
            echo "Usage: $0 [all|build|test|clean]"
            echo ""
            echo "  all    — full build + test (default)"
            echo "  build  — build only, no tests"
            echo "  test   — run tests (requires prior build)"
            echo "  clean  — remove build artifacts"
            echo ""
            echo "Environment variables:"
            echo "  DEBUG=true           debug build"
            echo "  JOBS=N               parallelism (default: nproc)"
            echo "  SKIP_TESTS=true      skip tests in 'all' mode"
            echo "  SKIP_CONFIGURE=true  force-skip ./configure"
            echo "  FORCE_CONFIGURE=true force re-run ./configure"
            exit 1
            ;;
    esac
}

main "$@"

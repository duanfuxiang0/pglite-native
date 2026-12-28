#!/usr/bin/env bash
# Build the embedded runtime, optional developer tools and contract suites.
set -euo pipefail
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$SCRIPT_DIR"
DIST_DIR="$SCRIPT_DIR/dist"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"
CC="${CC:-cc}"
export CC PGLITE_BUILD_MODE=native
export LC_ALL=C
info() { echo "[INFO] $*"; }
ok()   { echo "[OK]   $*"; }
warn() { echo "[WARN] $*" >&2; }
fail() { echo "[FAIL] $*" >&2; }
step() { printf '\n── %s ──\n' "$*"; }
die() { fail "$@"; exit 1; }
timer_start() { _T_START=$(date +%s); }
timer_show() { echo "  elapsed: $(( $(date +%s) - _T_START ))s"; }

SAN_FLAGS=()
if [[ "${1:-}" = sanitize || "${SANITIZE:-}" = true ]]; then
    export SANITIZE=true
    # Darwin's ASan runtime can fail during pthread cleanup after a PG
    # error longjmp. Run UBSan there and exercise both on Linux.
    default_sanitizers=address,undefined
    if [[ $(uname -s) = Darwin ]]; then default_sanitizers=undefined; fi
    export SANITIZERS="${SANITIZERS:-$default_sanitizers}"
    SAN_FLAGS=("-fsanitize=$SANITIZERS" -fno-omit-frame-pointer)
    if "$CC" --version | grep -qi clang; then
        # Stock PG17 casts callbacks for its expression walkers and hash
        # tables. Clang's function-type check rejects those upstream casts.
        SAN_FLAGS+=(-fno-sanitize=function)
    fi
    export ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}"
    export UBSAN_OPTIONS="${UBSAN_OPTIONS:-halt_on_error=1:print_stacktrace=1}"
fi
case "$(uname -s)" in
    Darwin)
        LIB=libpglite.dylib
        RPATH=@loader_path/../lib
        if command -v brew >/dev/null; then
            export PATH="$(brew --prefix)/opt/bison/bin:$PATH"
        fi
        SDKROOT="${SDKROOT:-$(xcrun --show-sdk-path)}"
        export SDKROOT
        export PREFERRED_SEMAPHORES=NAMED_POSIX
        XML_INCLUDE="$SDKROOT/usr/include/libxml2"
        ;;
    Linux)
        LIB=libpglite.so
        RPATH='$ORIGIN/../lib'
        XML_INCLUDE="${INSTALL_PREFIX:-/usr}/include/libxml2"
        ;;
    *) die "supported hosts: Linux and macOS" ;;
esac
export PATH="$DIST_DIR/bin:$PATH"

do_configure() {
    local flags="-D__PGLITE__ -DPGLITE_NATIVE_BUILD -fPIC -Wno-declaration-after-statement -Wno-unused-function -Wno-missing-prototypes"
    if [[ "${DEBUG:-}" = true ]]; then
        flags="$flags -O0 -g"
    else
        flags="$flags -O2 -g1"
    fi
    flags="$flags ${SAN_FLAGS[*]:-} ${CFLAGS:-}"
    local config="$SCRIPT_DIR $CC $flags $XML_INCLUDE ${INSTALL_PREFIX:-} ${LDFLAGS:-} ${CPPFLAGS:-}"
    if [[ "${SKIP_CONFIGURE:-}" = true ]]; then return; fi
    if [[ "${FORCE_CONFIGURE:-}" != true && -f config.status && -f native-build.config &&
          "$(cat native-build.config)" = "$config" && configure -ot config.status ]]; then
        return
    fi
    step "Configure PostgreSQL for the host platform"
    if [[ -f src/Makefile.global ]]; then
        make -s -C src clean >/dev/null
        make -s -C contrib/hstore clean >/dev/null
    fi
    local includes="$XML_INCLUDE:$SCRIPT_DIR/pglite/includes"
    local libs=()
    if [[ -n "${INSTALL_PREFIX:-}" ]]; then
        includes="$INSTALL_PREFIX/include:$includes"
        libs=("--with-libraries=$INSTALL_PREFIX/lib")
    fi
    CFLAGS="$flags" ./configure --enable-depend --without-llvm --without-pam \
        --without-readline --without-icu --with-zlib --with-libxml --with-libxslt \
        --with-includes="$includes" ${libs[@]+"${libs[@]}"} --prefix="$DIST_DIR"
    echo "$config" >native-build.config
}

do_build() {
    do_configure
    step "Build the native library and runtime files"
    timer_start
    make -s -j"$JOBS" -C src/backend generated-headers
    local comp
    for comp in src/port src/common src/timezone; do
        make -s -j"$JOBS" -C "$comp" all
    done
    make -s -j"$JOBS" -C src/backend install-native
    for comp in src/include/catalog src/timezone src/backend/utils/mb/conversion_procs src/backend/snowball \
                src/pl/plpgsql/src contrib/hstore src/interfaces/libpq; do
        make -s -j"$JOBS" -C "$comp" install
    done
    mkdir -p "$DIST_DIR"/{include,bin,lib/pkgconfig}
    cp pglite/includes/{pglite.h,pglite-protocol.h} "$DIST_DIR/include/"
    local tool
    for tool in pglite-initdb:pglite_initdb_tool pglite-wire:pglite_wire_server; do
        "$CC" -O2 -g1 ${SAN_FLAGS[@]+"${SAN_FLAGS[@]}"} -I"$SCRIPT_DIR/pglite/includes" \
            -o "$DIST_DIR/bin/${tool%:*}" "$SCRIPT_DIR/pglite-native/${tool#*:}.c" \
            -L"$DIST_DIR/lib" -lpglite "-Wl,-rpath,$RPATH"
    done
    make -s -j"$JOBS" -C src/bin/psql all
    cp src/bin/psql/psql pglite-native/pglite "$DIST_DIR/bin/"
    if [[ "$LIB" = *.dylib ]]; then
        install_name_tool -add_rpath "$RPATH" "$DIST_DIR/bin/psql"
    fi
    cat > "$DIST_DIR/lib/pkgconfig/pglite.pc" <<'PC'
prefix=${pcfiledir}/../..
libdir=${prefix}/lib
includedir=${prefix}/include

Name: pglite
Description: Embedded PostgreSQL 17 as a C library
Version: 0.1.0
Libs: -L${libdir} -Wl,-rpath,${libdir} -lpglite
Cflags: -I${includedir}
PC
    ok "$DIST_DIR/lib/$LIB"
    timer_show
}

do_vector() {
    step "Build the optional pinned pgvector module"
    [[ -f pglite/vector/vector.control ]] ||
        die "initialize pgvector first: git submodule update --init pglite/vector"
    [[ -f "$DIST_DIR/lib/$LIB" ]] || die "run ./build.sh build first"
    local ext=so version
    local link=(-shared '-Wl,-rpath,$ORIGIN/..')
    if [[ $LIB = *.dylib ]]; then
        ext=dylib
        link=(-bundle -Wl,-rpath,@loader_path/..)
    fi
    version="$(awk -F"'" '/default_version/ {print $2}' pglite/vector/vector.control)"
    [[ $version =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "invalid pgvector version"
    # Compile sources untouched against this checkout's generated headers.
    "$CC" -O2 -fPIC -D__PGLITE__ -DPGLITE_NATIVE_BUILD -Isrc/include -Ipglite/includes \
        ${SAN_FLAGS[@]+"${SAN_FLAGS[@]}"} "${link[@]}" pglite/vector/src/*.c \
        -L"$DIST_DIR/lib" -lpglite -lm -o "$DIST_DIR/lib/postgresql/vector.$ext"
    cp pglite/vector/vector.control "$DIST_DIR/share/postgresql/extension/"
    cp pglite/vector/sql/vector.sql "$DIST_DIR/share/postgresql/extension/vector--$version.sql"
    cp pglite/vector/LICENSE "$DIST_DIR/pgvector-LICENSE"
    make -s -C native-tests t_extensions
    PGLITE_NATIVE_DIST="$DIST_DIR" PGLITE_TEST_VECTOR=1 ./native-tests/t_extensions
    ok "pgvector $version: HNSW nearest-neighbor query"
}

do_release() {
    step "Release packaging"
    timer_start

    local REL_DIR="$SCRIPT_DIR/dist-release"
    rm -rf "$REL_DIR"
    cp -R "$DIST_DIR" "$REL_DIR"
    cp COPYRIGHT NOTICE "$REL_DIR/"
    cp -R LICENSES "$REL_DIR/"
    # Debug bundles can include developer paths. Keep them local.
    find "$REL_DIR" -name '*.dSYM' -type d -prune -exec rm -rf {} +
    # Regression-only support library can be left by a previous regress run.
    rm -f "$REL_DIR"/lib/postgresql/libpqwalreceiver.*
    if [[ $LIB = *.so ]]; then
        strip --strip-unneeded "$REL_DIR/lib/$LIB"
    fi

    # Compile and run from a new installation. No environment override
    # or copy of the installation into the database directory is needed.
    local VERIFY_DIR
    VERIFY_DIR="$(mktemp -d /tmp/pglite-release-verify-XXXXXX)"
    mv "$REL_DIR" "$VERIFY_DIR/runtime"
    (
        unset PGLITE_NATIVE_DIST PGLITE_DIST PGLITE_INITDB_HELPER
        export PKG_CONFIG_PATH="$VERIFY_DIR/runtime/lib/pkgconfig"
        "$CC" -o "$VERIFY_DIR/consumer" bindings/c/example.c $(pkg-config --cflags --libs pglite)
        cd "$VERIFY_DIR"
        local first second
        first=$(./consumer ./db)
        second=$(./consumer ./db)
        [[ $first = 1$'\t'* && $second = 2$'\t'* ]] || die "reopen lost persistent data"
        ./runtime/bin/pglite ./db -c "SELECT count(*) AS visits FROM visits" \
            | grep -Eq '^[[:space:]]+2[[:space:]]*$' || die "relocated shell failed"
    )
    mv "$VERIFY_DIR/runtime" "$REL_DIR"
    rm -rf "$VERIFY_DIR"
    ok "relocated package verified (pkg-config + two process lifetimes)"

    COPYFILE_DISABLE=1 tar -C "$SCRIPT_DIR" -czf "$SCRIPT_DIR/dist-release.tar.gz" \
        "$(basename "$REL_DIR")"
    ok "tarball -> $SCRIPT_DIR/dist-release.tar.gz"
    ls -lh "$REL_DIR/lib/$LIB" "$SCRIPT_DIR/dist-release.tar.gz"
    timer_show
}

do_test_regress() {
    step "PostgreSQL official regression suite (pg_regress over wire mode)"
    timer_start

    info "building pg_regress, regression support modules and WAL receiver..."
    make -s -C src/test/regress all -j"$JOBS"
    # The subscription catalog tests dynamically load this module even
    # with connect=false. It does not enable replication workers.
    make -s -C src/backend/replication/libpqwalreceiver install -j"$JOBS"

    local RDIR
    RDIR="$(mktemp -d /tmp/pglite-regress-XXXXXX)"
    local SOCK_DIR="$RDIR/sock"
    local PORT=55444
    mkdir -p "$SOCK_DIR"
    mkdir -p "$RDIR/db"
    cp -R "$DIST_DIR" "$RDIR/runtime"
    local SHARE="$RDIR/runtime/share"
    if [[ -d "$SHARE/postgresql" ]]; then SHARE="$SHARE/postgresql"; fi
    trap 'if [[ -n "${PGLITE_TEST_PID:-}" ]]; then kill "$PGLITE_TEST_PID" 2>/dev/null || true; wait "$PGLITE_TEST_PID" || true; fi' EXIT

    # Stock "make check" overlays the regression-specific tsearch sample
    # files (deliberately invalid affix variants etc.) into the instance's
    # share/tsearch_data; tsdicts depends on them.
    if [ -d "$SCRIPT_DIR/src/test/regress/data/tsearch_data" ]; then
        cp "$SCRIPT_DIR/src/test/regress/data/tsearch_data/"* \
            "$SHARE/tsearch_data/"
    fi

    # Boot once into "postgres" (creates cluster + pglite.json descriptor),
    # stop, add the conventional "regression" database via the single-user
    # feed, then serve with the backend booted directly into "regression".
    # Stock pg_regress --use-existing neither drops nor creates the test
    # database, and many expected outputs contain the database name.
    PGLITE_NATIVE_DIST="$RDIR/runtime" \
    TZ="America/Los_Angeles" \
    PGLITE_BACKEND_OPTIONS="max_prepared_transactions=2 log_autovacuum_min_duration=-1 datestyle=Postgres,MDY timezone=America/Los_Angeles" \
        "$RDIR/runtime/bin/pglite-wire" \
        "$RDIR/db" "$SOCK_DIR/.s.PGSQL.$PORT" > "$RDIR/server0.log" 2>&1 &
    local BOOT_PID=$!
    PGLITE_TEST_PID=$BOOT_PID
    for _ in $(seq 1 120); do
        [ -S "$SOCK_DIR/.s.PGSQL.$PORT" ] && break
        kill -0 $BOOT_PID 2>/dev/null || { cat "$RDIR/server0.log"; die "bootstrap wire server died"; }
        sleep 1
    done
    kill -TERM $BOOT_PID 2>/dev/null
    wait $BOOT_PID || die "bootstrap shutdown failed"
    PGLITE_TEST_PID=
    rm -f "$SOCK_DIR/.s.PGSQL.$PORT"

    cat > "$RDIR/mkregress.sql" <<'SQL'
CREATE DATABASE regression TEMPLATE template0 ENCODING 'UTF8' LC_COLLATE 'C' LC_CTYPE 'C' STRATEGY file_copy;
SQL
    PGLITE_NATIVE_DIST="$RDIR/runtime" \
        "$RDIR/runtime/bin/pglite-initdb" --single-feed "$RDIR/db" template1 \
        "$RDIR/mkregress.sql" > "$RDIR/initdb.log" 2>&1 \
        || { cat "$RDIR/initdb.log"; die "create regression db failed"; }

    info "starting embedded wire server..."
    # pg_regress expects these session defaults (stock pg_regress sets them
    # before starting its temp instance; our backend starts inside
    # pglite-wire, so the environment must be set here).
    PGLITE_NATIVE_DIST="$RDIR/runtime" \
    PGLITE_DATABASE=regression \
    TZ="America/Los_Angeles" \
    PGTZ="America/Los_Angeles" PGDATESTYLE="Postgres, MDY" \
    PGLITE_BACKEND_OPTIONS="max_prepared_transactions=2 log_autovacuum_min_duration=-1 datestyle=Postgres,MDY timezone=America/Los_Angeles" \
        "$RDIR/runtime/bin/pglite-wire" \
        "$RDIR/db" "$SOCK_DIR/.s.PGSQL.$PORT" > "$RDIR/server.log" 2>&1 &
    local SERVER_PID=$!
    PGLITE_TEST_PID=$SERVER_PID

    for _ in $(seq 1 120); do
        [ -S "$SOCK_DIR/.s.PGSQL.$PORT" ] && break
        kill -0 $SERVER_PID 2>/dev/null || { cat "$RDIR/server.log"; die "wire server died"; }
        sleep 1
    done
    [ -S "$SOCK_DIR/.s.PGSQL.$PORT" ] || die "wire server socket never appeared"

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
    local timeout_cmd=()
    if command -v timeout >/dev/null; then timeout_cmd=(timeout 2400); fi
    (cd "$REGRESS_DIR" || exit 1
     if [[ $LIB = *.dylib ]]; then
         export DYLD_LIBRARY_PATH="$DIST_DIR/lib${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
     fi
     PGUSER=postgres ${timeout_cmd[@]+"${timeout_cmd[@]}"} ./pg_regress \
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
    wait $SERVER_PID || die "wire shutdown failed"
    PGLITE_TEST_PID=
    trap - EXIT

    echo ""
    local PASSED FAILED
    PASSED=$(grep -c "^ok " "$RDIR/pg_regress.log" || true)
    FAILED=$(grep -c "^not ok" "$RDIR/pg_regress.log" || true)
    echo -e "pg_regress: $PASSED passed, $FAILED failed"
    echo "  logs:    $RDIR/pg_regress.log"
    echo "  diffs:   $OUT_DIR/regression.diffs"
    local observed=$((PASSED + FAILED))
    local planned
    planned=$(awk '/^1[.][.][0-9]+/ {print substr($1, 4); exit}' "$RDIR/pg_regress.log")
    if (( RC > 1 || observed == 0 )) || [[ "$observed" != "$planned" ]] ||
       { [[ "$RC" != 0 ]] && [[ ! -s "$OUT_DIR/regression.diffs" ]]; }; then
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
        awk '/^not ok/ {print $5}' "$RDIR/pg_regress.log" | sort -u \
            > "$ACTUAL_FILE"
        awk 'NF && $1 !~ /^#/ {print $1}' "$BASELINE" | sort -u \
            > "$EXPECTED_FILE"

        local UNEXPECTED FIXED
        UNEXPECTED=$(comm -23 "$ACTUAL_FILE" "$EXPECTED_FILE")
        FIXED=$(comm -13 "$ACTUAL_FILE" "$EXPECTED_FILE")

        if [[ -z "$TESTS" && -n "$FIXED" ]]; then
            echo ""
            echo -e "fixed since baseline (remove from regress-baseline.txt):"
            echo "$FIXED" | sed 's/^/    /'
        fi
        if [ -n "$UNEXPECTED" ]; then
            echo ""
            echo -e "UNEXPECTED failures (not in baseline):"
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
    step "Native contracts"
    timer_start
    make -s -C native-tests clean
    make -s -j"$JOBS" -C native-tests PGLITE_DIST_DIR="$DIST_DIR" all
    local passed=0 failed=0 src test log logs
    logs="$(mktemp -d "${TMPDIR:-/tmp}/pglite-tests-XXXXXX")"
    info "test logs in $logs"
    for src in native-tests/t_*.c; do
        test="${src%.c}"
        log="$logs/${test##*/}.log"
        printf "  %-43s" "${test##*/}"
        if (ulimit -c 0; PGLITE_NATIVE_DIST="$DIST_DIR" "./$test") >"$log" 2>&1 &&
           ! grep -Eq 'PANIC:|ERROR: AddressSanitizer|runtime error:' "$log"; then
            echo PASS
            passed=$((passed + 1))
        else
            echo "FAIL ($log)"
            tail -12 "$log"
            failed=$((failed + 1))
        fi
    done
    timer_show
    [[ $failed -eq 0 && $passed -gt 0 ]] || die "$failed failed, $passed passed"
    ok "$passed native tests passed"
}

do_clean() {
    step "Cleaning build artifacts"
    make -C native-tests clean 2>/dev/null || true
    rm -rf "$DIST_DIR"
    ok "clean done"
}

case "${1:-all}" in
    all|sanitize)
        do_build
        if [[ "${SKIP_TESTS:-}" != true ]]; then do_test; fi ;;
    build) do_build ;;
    test) [[ -f "$DIST_DIR/lib/$LIB" ]] || die "run ./build.sh build first"; do_test ;;
    regress) do_test_regress ;;
    vector) do_vector ;;
    release) do_build; do_release ;;
    clean) do_clean ;;
    *) echo "Usage: ./build.sh [all|build|test|regress|sanitize|vector|release|clean]" >&2; exit 2 ;;
esac

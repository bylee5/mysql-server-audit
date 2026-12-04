#!/usr/bin/env bash
# Sanitizer builds of server_audit (test only, not for production).
#
#   bash scripts/sanitize.sh                       # MySQL 8.4.7 (default)
#   MYSQL_VERSION=9.7.4 bash scripts/sanitize.sh
#
# 1. Unit tests built and run with ASAN+UBSAN and with TSAN.
# 2. The plugin built with ASAN+UBSAN and with TSAN, plus the sanitizer
#    runtimes (the official mysqld is not instrumented; the runtime is
#    LD_PRELOADed, see tests/integration/sanitize.sh):
#      out/sanitize/mysql-<version>/{asan,tsan}/server_audit.so
#      out/sanitize/mysql-<version>/lib/{libasan,libubsan,libtsan}.so.*
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MYSQL_VERSION="${MYSQL_VERSION:-8.4.7}"
IMAGE="${IMAGE:-server-audit-build:$MYSQL_VERSION}"
OUT="$ROOT/out/sanitize/mysql-$MYSQL_VERSION"

docker image inspect "$IMAGE" >/dev/null 2>&1 ||
  { echo "run first: MYSQL_VERSION=$MYSQL_VERSION bash scripts/build.sh"; exit 1; }
mkdir -p "$OUT/asan" "$OUT/tsan" "$OUT/lib"

MSYS_NO_PATHCONV=1 docker run --rm --security-opt seccomp=unconfined \
  -v "$ROOT/src/server_audit:/src/mysql-server/plugin/server_audit:ro" \
  -v "$ROOT/tests:/tests:ro" \
  -v "$OUT:/out" \
  "$IMAGE" bash -euo pipefail -c '
    dnf -y -q install libasan libubsan libtsan >/dev/null 2>&1 || true
    defs=""
    h=/src/mysql-server/include/my_sqlcommand.h
    grep -q SQLCOM_CREATE_LIBRARY $h && defs="$defs -DSERVER_AUDIT_HAVE_SQLCOM_LIBRARY"
    grep -q SQLCOM_CREATE_MASKING_POLICY $h && defs="$defs -DSERVER_AUDIT_HAVE_SQLCOM_MASKING_POLICY"
    unit() { # name sanitizer [extra flags]
      g++ -std=c++17 -O1 -g -fno-omit-frame-pointer -fsanitize=$2 -pthread $defs ${3:-} \
          -I/src/mysql-server/plugin/server_audit -I/src/mysql-server/include \
          /tests/unit/test_main.cc \
          /src/mysql-server/plugin/server_audit/audit_format.cc \
          /src/mysql-server/plugin/server_audit/audit_log_writer.cc \
          -o /tmp/unit_$1
    }
    echo "== unit tests: ASAN + UBSAN"
    unit asan address,undefined
    ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
      UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 /tmp/unit_asan | tail -1
    echo "== unit tests: TSAN"
    # libtsan of GCC 11 does not intercept pthread_cond_clockwait (used by
    # condition_variable::wait_for), so TSAN would miss the unlock inside the
    # wait and report false double locks and races. Make libstdc++ use
    # pthread_cond_timedwait, as CMakeLists.txt does for the plugin.
    printf "#include <bits/c++config.h>\n#undef _GLIBCXX_USE_PTHREAD_COND_CLOCKWAIT\n" > /tmp/tsan_compat.h
    unit tsan thread "-include /tmp/tsan_compat.h"
    # TSAN of GCC 11 needs a fixed address layout on recent kernels
    TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1 \
      setarch "$(uname -m)" -R /tmp/unit_tsan | tail -1

    cd /build
    for kind in asan tsan; do
      [ $kind = asan ] && san=address,undefined || san=thread
      echo "== plugin: $kind ($san)"
      cmake . -DSERVER_AUDIT_SANITIZE=$san > /tmp/cmake.log 2>&1 || { tail -40 /tmp/cmake.log; exit 1; }
      touch /src/mysql-server/plugin/server_audit/*.cc 2>/dev/null || true
      make server_audit 2>&1 | grep -E "error|Built target server_audit" || true
      so=$(find /build -name server_audit.so | head -1)
      nm -D "$so" | grep -q __${kind}_ 2>/dev/null || ldd "$so" | grep -q lib${kind} ||
        { echo "$so is not instrumented"; exit 1; }
      cp "$so" /out/$kind/server_audit.so
      rm -f "$so"
    done
    cp -L /usr/lib64/libasan.so.[0-9] /usr/lib64/libubsan.so.[0-9] /usr/lib64/libtsan.so.[0-9] /out/lib/
    cp -L "$(command -v setarch)" /out/lib/setarch  # not in the mysql image (TSAN)
    ls -l /out/asan /out/tsan /out/lib
  '

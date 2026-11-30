#!/usr/bin/env bash
# Build server_audit.so for one MySQL server version on Amazon Linux 2023
# inside Docker, and run the unit tests.
#
#   bash scripts/build.sh                       # MySQL 8.4.7 (default)
#   MYSQL_VERSION=9.7.4 bash scripts/build.sh   # MySQL 9.7.4
#
# Output: out/mysql-<version>/server_audit.so
# The plugin must be built from the source of the exact server version it is
# loaded into.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
MYSQL_VERSION="${MYSQL_VERSION:-8.4.7}"
IMAGE="${IMAGE:-server-audit-build:$MYSQL_VERSION}"
OUT="$ROOT/out/mysql-$MYSQL_VERSION"

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
  docker build --build-arg MYSQL_VERSION="$MYSQL_VERSION" \
    -f "$ROOT/docker/build.Dockerfile" -t "$IMAGE" "$ROOT/docker"
fi

mkdir -p "$OUT"

# MSYS_NO_PATHCONV keeps Git Bash on Windows from rewriting the container paths.
MSYS_NO_PATHCONV=1 docker run --rm \
  -v "$ROOT/src/server_audit:/src/mysql-server/plugin/server_audit:ro" \
  -v "$ROOT/tests:/tests:ro" \
  -v "$OUT:/out" \
  "$IMAGE" bash -euo pipefail -c '
    echo "== unit tests (MySQL '"$MYSQL_VERSION"')"
    # same version dependent defines as CMakeLists.txt
    defs=""
    h=/src/mysql-server/include/my_sqlcommand.h
    grep -q SQLCOM_CREATE_LIBRARY $h && defs="$defs -DSERVER_AUDIT_HAVE_SQLCOM_LIBRARY"
    grep -q SQLCOM_CREATE_MASKING_POLICY $h && defs="$defs -DSERVER_AUDIT_HAVE_SQLCOM_MASKING_POLICY"
    g++ -std=c++17 -O1 -g -Wall -Wextra -pthread $defs \
        -I/src/mysql-server/plugin/server_audit -I/src/mysql-server/include \
        /tests/unit/test_main.cc \
        /src/mysql-server/plugin/server_audit/audit_format.cc \
        /src/mysql-server/plugin/server_audit/audit_log_writer.cc \
        -o /tmp/unit_tests
    /tmp/unit_tests

    echo "== plugin"
    cd /build
    cmake . > /tmp/cmake.log 2>&1 || { tail -40 /tmp/cmake.log; exit 1; }
    make server_audit 2>&1 | grep -E "error|warning|Built target server_audit" || true
    so=$(find /build -name server_audit.so -newer /tmp/unit_tests | head -1)
    [ -n "$so" ] || { echo "server_audit.so was not built"; exit 1; }
    cp "$so" /out/server_audit.so
    ls -l /out/server_audit.so
  '

#!/usr/bin/env bash
# Build server_audit.so for MySQL 8.4.7 / Amazon Linux 2023 inside Docker,
# and run the unit tests.
# Output: out/server_audit.so
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="${IMAGE:-server-audit-build:8.4.7}"

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
  docker build -f "$ROOT/docker/build.Dockerfile" -t "$IMAGE" "$ROOT/docker"
fi

mkdir -p "$ROOT/out"

# MSYS_NO_PATHCONV keeps Git Bash on Windows from rewriting the container paths.
MSYS_NO_PATHCONV=1 docker run --rm \
  -v "$ROOT/src/server_audit:/src/mysql-server/plugin/server_audit:ro" \
  -v "$ROOT/tests:/tests:ro" \
  -v "$ROOT/out:/out" \
  "$IMAGE" bash -euo pipefail -c '
    echo "== unit tests"
    g++ -std=c++17 -O1 -g -Wall -Wextra -pthread \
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

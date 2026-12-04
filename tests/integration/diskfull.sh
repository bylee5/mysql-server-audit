#!/usr/bin/env bash
# Disk full behaviour of server_audit (Docker; MYSQL_VERSION, default 8.4.7).
# The audit log goes to a small tmpfs that is filled up with a filler file.
# For every write strategy:
#   - the server keeps serving queries while the log disk is full,
#   - failed writes are counted (Server_audit_writes_failed / events_lost) and
#     reported in the error log without flooding it,
#   - logging resumes by itself once space is freed,
#   - the log file never contains a partial line.
# Usage: tests/integration/diskfull.sh   (after scripts/build.sh)
set -uo pipefail
export MSYS_NO_PATHCONV=1

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
MYSQL_VERSION="${MYSQL_VERSION:-8.4.7}"
SO="$ROOT/out/mysql-$MYSQL_VERSION/server_audit.so"
[ -f "$SO" ] || { echo "run: MYSQL_VERSION=$MYSQL_VERSION bash scripts/build.sh"; exit 1; }
STRATEGIES="${STRATEGIES:-ASYNC ASYNC_NOLOSS PERFORMANCE SYNC}"
C=sa-diskfull
PASS=0
FAIL=0
ok()  { PASS=$((PASS+1)); echo "  ok   $1"; }
bad() { FAIL=$((FAIL+1)); echo "  FAIL $1"; }
sql() { docker exec $C mysql -h127.0.0.1 -uroot -proot -N -e "$1" 2>/dev/null; }
st()  { sql "SHOW GLOBAL STATUS LIKE '$1'" | cut -f2; }

start_server() { # strategy
  docker rm -f $C >/dev/null 2>&1
  docker run -d --name $C -e MYSQL_ROOT_PASSWORD=root \
    --tmpfs /auditlog:size=64m,mode=1777 \
    -v "$SO:/usr/lib64/mysql/plugin/server_audit.so:ro" \
    mysql:$MYSQL_VERSION --plugin-load-add=server_audit.so \
    --loose-server-audit-events=CONNECT,QUERY \
    --loose-server-audit-write-strategy="$1" \
    --loose-server-audit-file-path=/auditlog/audit.log >/dev/null
  for _ in $(seq 1 200); do sql "SELECT 1" >/dev/null && return 0; sleep 3; done
  echo "server did not start"; docker logs $C 2>&1 | tail; exit 1
}
trap 'docker rm -f $C >/dev/null 2>&1' EXIT

# Queries are sent from one client session (one connection, many statements),
# so the test measures the plugin rather than connection setup.
run_queries() { # n tag
  docker exec -i $C mysql -h127.0.0.1 -uroot -proot -N >/dev/null 2>&1 < <(
    for i in $(seq 1 "$1"); do echo "SELECT '$2 $i padding padding padding padding';"; done)
}

for S in $STRATEGIES; do
  echo "== $S"
  start_server "$S"
  failed0=$(st Server_audit_writes_failed); lost0=$(st Server_audit_events_lost)
  errlog0=$(docker logs $C 2>&1 | grep -c "server_audit" || true)

  # fill the disk, leaving a few KB so that a batch is written only in part
  docker exec $C sh -c 'dd if=/dev/zero of=/auditlog/fill bs=4k >/dev/null 2>&1; truncate -s -3000 /auditlog/fill'
  t0=$(date +%s)
  run_queries 3000 "full-$S"
  t1=$(date +%s)
  sql "SELECT 'probe $S'" >/dev/null && ok "server answers while the log disk is full ($((t1-t0))s for 3000 queries)" ||
    bad "server does not answer while the disk is full"
  # use up the last few KB too, so that every write fails while checking
  # (with room left, small writes succeed in between and clear the error).
  # tmpfs allocates whole pages, so the free tail of the log's last page is
  # filled with empty lines (whole lines; they are ignored below).
  docker exec $C sh -c 'dd if=/dev/zero of=/auditlog/fill2 bs=512 >/dev/null 2>&1
    while printf "\n" >> /auditlog/audit.log 2>/dev/null; do :; done; true'
  run_queries 20 "full2-$S"
  sleep 1 # let the writer thread flush
  failed1=$(st Server_audit_writes_failed); lost1=$(st Server_audit_events_lost)
  [ "$failed1" -gt "$failed0" ] && ok "Server_audit_writes_failed increased ($failed0 -> $failed1)" ||
    bad "Server_audit_writes_failed did not increase ($failed0 -> $failed1)"
  [ "$((lost1 - lost0))" -ge 2900 ] && ok "Server_audit_events_lost counts the lost events ($lost0 -> $lost1)" ||
    bad "Server_audit_events_lost did not count the lost events ($lost0 -> $lost1)"
  lerr=$(st Server_audit_last_error)
  echo "$lerr" | grep -q "No space left" && ok "Server_audit_last_error: $lerr" || bad "Server_audit_last_error: '$lerr'"
  [ "$(st Server_audit_active)" = "OFF" ] && ok "Server_audit_active is OFF" || bad "Server_audit_active is not OFF"
  errlog1=$(docker logs $C 2>&1 | grep -c "server_audit" || true)
  nerr=$((errlog1 - errlog0))
  [ "$nerr" -le 2 ] && ok "error log not flooded ($nerr new server_audit lines)" ||
    bad "error log flooded ($nerr new server_audit lines)"

  # free the space: logging must resume without any action
  docker exec $C rm -f /auditlog/fill /auditlog/fill2
  sql "SELECT 'after-space-$S'" >/dev/null
  sleep 1
  docker exec $C grep -q "after-space-$S" /auditlog/audit.log && ok "logging resumes after space is freed" ||
    bad "logging did not resume"
  lerr=$(st Server_audit_last_error)
  [ -z "$lerr" ] && ok "Server_audit_last_error cleared" || bad "Server_audit_last_error still '$lerr'"
  [ "$(st Server_audit_active)" = "ON" ] && ok "Server_audit_active is ON again" || bad "Server_audit_active is not ON"
  docker logs $C 2>&1 | grep -q "works again;" && ok "recovery reported in the error log" ||
    bad "no recovery message in the error log"
  # every line must be complete: the file ends with a newline and every line
  # ends with the return code field
  last=$(docker exec $C sh -c 'tail -c 1 /auditlog/audit.log | od -An -c' | tr -d ' ')
  badlines=$(docker exec $C sh -c "grep -cvE ',-?[0-9]+\$|^\$' /auditlog/audit.log" || true)
  [ "$badlines" = "0" ] && [ "$last" = '\n' ] && ok "no partial lines in the log" || {
    bad "partial lines in the log ($badlines lines, last byte '$last')"
    docker exec $C sh -c "grep -nvE ',-?[0-9]+\$|^\$' /auditlog/audit.log | head -3 | cut -c1-200"
  }
done

echo "== error log (server_audit)"
docker logs $C 2>&1 | grep "server_audit" | tail -12 | cut -c1-220

echo
echo "passed: $PASS  failed: $FAIL"
[ "$FAIL" = 0 ]

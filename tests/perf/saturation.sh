#!/usr/bin/env bash
# Buffer saturation test: the audit log is a FIFO drained at about 640 KB/s
# (a slow / stalled disk), the buffer is the minimum (64 KB), and
# oltp_point_select produces far more log data than that. At the same time a
# client runs DDL in fresh connections.
#
# Expected, per write strategy:
#   ASYNC         DML records are dropped (events_lost > 0); every CONNECT,
#                 DISCONNECT and DDL record of the DDL client is in the log
#   ASYNC_NOLOSS  nothing is dropped; sysbench slows down to the log speed
#   PERFORMANCE   records of any kind may be dropped
#
#   tests/perf/saturation.sh [strategy...]    (default: ASYNC ASYNC_NOLOSS PERFORMANCE)
# Results: out/perf/saturation.txt
set -uo pipefail
export MSYS_NO_PATHCONV=1

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
MYSQL_VERSION="${MYSQL_VERSION:-8.4.7}"   # server version to test
SO="$ROOT/out/mysql-$MYSQL_VERSION/server_audit.so"
[ -f "$SO" ] || { echo "run: MYSQL_VERSION=$MYSQL_VERSION bash scripts/build.sh"; exit 1; }
OUT="$ROOT/out/perf/mysql-$MYSQL_VERSION"
STRATEGIES=${*:-"ASYNC ASYNC_NOLOSS PERFORMANCE"}
DUR=${DUR:-40}
N_DDL=${N_DDL:-30}
NET=sa-perf
SRV=sa-perf-mysql

mkdir -p "$OUT"

sql() { docker exec $SRV mysql -h127.0.0.1 -uroot -proot -N -e "$1" 2>/dev/null; }
status() { sql "SHOW GLOBAL STATUS LIKE 'Server_audit_events_$1'" | cut -f2; }
cleanup() { docker rm -f $SRV >/dev/null 2>&1; }
trap cleanup EXIT
PASS=0; FAIL=0
check() { if eval "$1"; then PASS=$((PASS+1)); echo "  ok   $2"; else FAIL=$((FAIL+1)); echo "  FAIL $2"; fi; }

run_one() { # strategy
  local s=$1
  echo "== $s"
  cleanup
  # data in tmpfs, see tests/perf/run.sh
  docker run -d --name $SRV --network $NET --memory=3g \
    --tmpfs /var/lib/mysql:rw,size=1500m,mode=0777 -e MYSQL_ROOT_PASSWORD=root \
    -v "$SO:/usr/lib64/mysql/plugin/server_audit.so:ro" \
    mysql:$MYSQL_VERSION --innodb-buffer-pool-size=1G --innodb-flush-log-at-trx-commit=2 \
    --disable-log-bin --plugin-load-add=server_audit.so \
    --loose-server-audit-write-strategy="$s" \
    --loose-server-audit-buffer-size=65536 \
    --loose-server-audit-file-rotations=0 \
    --loose-server-audit-events=CONNECT,QUERY >/dev/null
  local up=0
  for _ in $(seq 1 200); do sql "SELECT 1" >/dev/null && { up=1; break; }; sleep 2; done
  [ $up = 1 ] || { echo "  FAIL server did not start"; FAIL=$((FAIL+1)); return; }
  sql "SET GLOBAL server_audit_logging=OFF;
       CREATE DATABASE sbtest; CREATE USER sb@'%' IDENTIFIED BY 'sb'; GRANT ALL ON sbtest.* TO sb@'%';
       CREATE DATABASE sat; CREATE USER ddl@'%' IDENTIFIED BY 'ddl'; GRANT ALL ON sat.* TO ddl@'%'"
  docker run --rm --network $NET sa-sysbench oltp_point_select --db-driver=mysql \
    --mysql-host=$SRV --mysql-user=sb --mysql-password=sb --mysql-db=sbtest \
    --tables=8 --table-size=100000 --threads=8 prepare >/dev/null
  sql "SET GLOBAL server_audit_logging=ON"
  docker exec $SRV mysql -h127.0.0.1 -usb -psb -e "SELECT 1" >/dev/null 2>&1

  # the slow disk: a FIFO read 64 KB every 0.1 s into captured.log
  # (owned by mysql so that the server can open it; the reader must be
  # running first, or opening the FIFO for writing blocks)
  docker exec $SRV sh -c 'cd /var/lib/mysql && rm -f fifo.log captured.log &&
    mkfifo fifo.log && chown mysql:mysql fifo.log'
  docker exec -d $SRV sh -c 'cd /var/lib/mysql; exec 3<fifo.log;
    while :; do head -c 65536 <&3 >> captured.log || break; sleep 0.1; done'
  sleep 1
  sql "SET GLOBAL server_audit_file_path='/var/lib/mysql/fifo.log'"
  local cur
  cur=$(sql "SHOW GLOBAL STATUS LIKE 'Server_audit_current_log'" | cut -f2)
  [ "$cur" = /var/lib/mysql/fifo.log ] || { echo "  FAIL could not switch to the FIFO ($cur)"; FAIL=$((FAIL+1)); return; }
  local w0 l0; w0=$(status written); l0=$(status lost)

  docker run --rm --network $NET sa-sysbench oltp_point_select --db-driver=mysql \
    --mysql-host=$SRV --mysql-user=sb --mysql-password=sb --mysql-db=sbtest \
    --tables=8 --table-size=100000 --threads=32 --time="$DUR" run > "$OUT/sat_$s.sysbench" 2>&1 &
  local sbpid=$!
  sleep 5
  local t0 t1
  t0=$(date +%s)
  docker exec $SRV bash -c "for i in \$(seq 1 $N_DDL); do
      mysql -h127.0.0.1 -uddl -pddl -e \"CREATE TABLE sat.t\$i (id INT); DROP TABLE sat.t\$i\" 2>/dev/null; done"
  t1=$(date +%s)
  wait $sbpid

  # let the reader drain the buffer, then close the FIFO by switching files
  local prev=-1 cur
  for _ in $(seq 1 60); do
    cur=$(docker exec $SRV stat -c %s /var/lib/mysql/captured.log)
    [ "$cur" = "$prev" ] && break; prev=$cur; sleep 1
  done
  sql "SET GLOBAL server_audit_file_path='/var/lib/mysql/after.log'"
  sleep 1
  local w1 l1; w1=$(status written); l1=$(status lost)
  docker exec $SRV cat /var/lib/mysql/captured.log > "$OUT/sat_$s.log"
  local L="$OUT/sat_$s.log"

  local tps lost=$(( l1 - l0 )) written=$(( w1 - w0 ))
  tps=$(awk '/transactions:/ {gsub(/\(/,"",$3); print $3}' "$OUT/sat_$s.sysbench")
  local n_conn n_disc n_create n_drop n_lines n_bad
  n_conn=$(grep -c ',ddl,[^,]*,[0-9]*,0,CONNECT,' "$L")
  n_disc=$(grep -c ',ddl,[^,]*,[0-9]*,0,DISCONNECT,' "$L")
  n_create=$(grep -c "'CREATE TABLE sat\.t[0-9]* (id INT)',0$" "$L")
  n_drop=$(grep -c "'DROP TABLE sat\.t[0-9]*',0$" "$L")
  n_lines=$(wc -l < "$L")
  n_bad=$(grep -cvE '^[0-9]{8} [0-9]{2}:[0-9]{2}:[0-9]{2},.*,-?[0-9]+$' "$L")
  echo "  sysbench tps=$tps  written=$written  lost=$lost  lines=$n_lines"
  echo "  ddl client: ${N_DDL} iterations in $((t1 - t0))s; CONNECT=$n_conn DISCONNECT=$n_disc CREATE=$n_create DROP=$n_drop"
  check "[ $n_bad = 0 ]" "$s: every line is complete ($n_bad broken)"
  # the status queries around the run are logged too: allow a few lines
  local diff=$(( n_lines - written )); diff=${diff#-}
  check "[ $diff -le 5 ]" "$s: lines in file ~= events_written (diff $diff)"
  case $s in
    ASYNC)
      check "[ $lost -gt 0 ]" "ASYNC: DML records dropped under saturation ($lost)"
      check "[ $n_conn = $N_DDL ] && [ $n_disc = $N_DDL ]" "ASYNC: all CONNECT/DISCONNECT kept"
      check "[ $n_create = $N_DDL ] && [ $n_drop = $N_DDL ]" "ASYNC: all DDL kept";;
    ASYNC_NOLOSS)
      check "[ $lost = 0 ]" "ASYNC_NOLOSS: nothing dropped"
      check "[ $n_create = $N_DDL ] && [ $n_drop = $N_DDL ]" "ASYNC_NOLOSS: all DDL kept";;
    PERFORMANCE)
      check "[ $lost -gt 0 ]" "PERFORMANCE: records dropped ($lost)";;
  esac
}

{
  for s in $STRATEGIES; do run_one "$s"; done
  echo; echo "passed: $PASS  failed: $FAIL"
} 2>&1 | tee "$OUT/saturation.txt"

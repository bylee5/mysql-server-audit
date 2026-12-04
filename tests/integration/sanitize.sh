#!/usr/bin/env bash
# Runs the sanitizer builds of server_audit (scripts/sanitize.sh) inside the
# official mysqld (Docker; MYSQL_VERSION, default 8.4.7):
#   1. tests/integration/features.sh with the instrumented plugin,
#   2. a concurrent load: sysbench connect + oltp_read_write while another
#      session keeps rotating the log, switching files and changing the
#      user filters,
#   3. a clean shutdown (LeakSanitizer runs at exit).
# mysqld itself is not instrumented: the sanitizer runtime is LD_PRELOADed.
# Only reports that involve server_audit.so count as failures; the others
# (e.g. leaks inside mysqld) are listed for information.
#
# Usage: KINDS="asan tsan" tests/integration/sanitize.sh
set -uo pipefail
export MSYS_NO_PATHCONV=1

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
MYSQL_VERSION="${MYSQL_VERSION:-8.4.7}"
KINDS="${KINDS:-asan tsan}"
LOAD_SECONDS="${LOAD_SECONDS:-60}"
SAN="$ROOT/out/sanitize/mysql-$MYSQL_VERSION"
[ -f "$SAN/asan/server_audit.so" ] ||
  { echo "run: MYSQL_VERSION=$MYSQL_VERSION bash scripts/sanitize.sh"; exit 1; }
NET=sa-san-net
C=sa-san
TOTAL_FAIL=0

lib() { ls "$SAN/lib" | grep "^lib$1\.so\." | head -1; }

docker image inspect sa-sysbench >/dev/null 2>&1 ||
  docker build -q -t sa-sysbench -f "$ROOT/docker/sysbench.Dockerfile" "$ROOT/docker" >/dev/null

for kind in $KINDS; do
  echo "################ $kind"
  LOGDIR="$SAN/logs-$kind"
  mkdir -p "$LOGDIR"
  rm -f "$LOGDIR"/*.log.* "$LOGDIR"/*.txt 2>/dev/null
  chmod 777 "$LOGDIR" 2>/dev/null || true
  if [ $kind = asan ]; then
    PRELOAD="/san/lib/$(lib asan)"
    OPTS="-e ASAN_OPTIONS=detect_leaks=1:log_path=/sanlog/asan.log:abort_on_error=0:handle_segv=0:allow_user_segv_handler=1:detect_odr_violation=0 -e UBSAN_OPTIONS=print_stacktrace=1:log_path=/sanlog/ubsan.log"
  else
    PRELOAD="/san/lib/$(lib tsan)"
    OPTS="-e TSAN_OPTIONS=exitcode=0:log_path=/sanlog/tsan.log:report_signal_unsafe=0:second_deadlock_stack=1:history_size=4 -e SAN_SETARCH=1"
  fi
  # san-entrypoint.sh preloads the runtime into mysqld only
  # (one line: features.sh reads it with `read -a`)
  RUN_ARGS="--security-opt seccomp=unconfined --stop-timeout 300 -e MYSQL_INITDB_SKIP_TZINFO=1 --entrypoint /san/entrypoint.sh -e SAN_PRELOAD=$PRELOAD $OPTS -v $ROOT/tests/integration/san-entrypoint.sh:/san/entrypoint.sh:ro -v $SAN/lib:/san/lib:ro -v $LOGDIR:/sanlog"
  IMAGE_ARGS="--basedir=/usr"

  echo "== features.sh ($kind)"
  FEAT_CONTAINER=sa-feat-$kind WAIT_ROUNDS=600 \
  SO="$SAN/$kind/server_audit.so" DOCKER_RUN_ARGS="$RUN_ARGS" MYSQL_ENTRYPOINT_ARGS="$IMAGE_ARGS" \
    MYSQL_VERSION=$MYSQL_VERSION bash "$ROOT/tests/integration/features.sh" > "$LOGDIR/features.txt" 2>&1
  grep -E "^passed|FAIL" "$LOGDIR/features.txt"

  echo "== concurrent load ($kind, ${LOAD_SECONDS}s)"
  docker rm -f $C >/dev/null 2>&1
  docker network create $NET >/dev/null 2>&1
  # shellcheck disable=SC2086
  docker run -d --name $C --network $NET -e MYSQL_ROOT_PASSWORD=root $RUN_ARGS \
    -v "$SAN/$kind/server_audit.so:/usr/lib64/mysql/plugin/server_audit.so:ro" \
    mysql:$MYSQL_VERSION $IMAGE_ARGS --plugin-load-add=server_audit.so \
    --loose-server-audit-events=CONNECT,QUERY \
    --loose-server-audit-buffer-size=65536 \
    --loose-server-audit-file-rotate-size=1000000 --max-connections=500 >/dev/null
  sql() { docker exec $C mysql -h127.0.0.1 -uroot -proot -N -e "$1" 2>/dev/null; }
  for _ in $(seq 1 600); do sql "SELECT 1" >/dev/null && break; sleep 3; done
  # an instrumented plugin only loads when the runtime is preloaded
  st=$(sql "SELECT plugin_status FROM information_schema.plugins WHERE plugin_name='server_audit'")
  [ "$st" = "ACTIVE" ] && echo "     instrumented plugin ACTIVE" ||
    { echo "     FAIL: plugin not active ($st)"; TOTAL_FAIL=$((TOTAL_FAIL+1)); }
  sql "CREATE DATABASE sbtest; CREATE USER sb@'%' IDENTIFIED BY 'sb'; GRANT ALL ON sbtest.* TO sb@'%'"
  docker exec $C mysql -h127.0.0.1 -usb -psb -e "SELECT 1" >/dev/null 2>&1
  sb() { # script threads cmd
    docker run --rm --network $NET -v "$ROOT/tests/perf:/perf:ro" \
      --sysctl net.ipv4.tcp_tw_reuse=1 --sysctl net.ipv4.ip_local_port_range="1024 65000" \
      sa-sysbench "$1" --db-driver=mysql --mysql-host=$C --mysql-user=sb --mysql-password=sb \
      --mysql-db=sbtest --tables=4 --table-size=10000 --threads=$2 --time=$LOAD_SECONDS "$3"
  }
  sb oltp_read_write 4 prepare >/dev/null 2>&1
  sb oltp_read_write 8 run > "$LOGDIR/load-rw.txt" 2>&1 &
  p1=$!
  sb /perf/connect.lua 8 run > "$LOGDIR/load-connect.txt" 2>&1 &
  p2=$!
  # concurrent configuration changes while the load runs
  end=$(( $(date +%s) + LOAD_SECONDS ))
  i=0
  while [ "$(date +%s)" -lt $end ]; do
    i=$((i+1))
    sql "SET GLOBAL server_audit_file_rotate_now=ON;
         SET GLOBAL server_audit_incl_users='sb,root,u$i';
         SET GLOBAL server_audit_excl_users='';
         SET GLOBAL server_audit_incl_users='';
         SET GLOBAL server_audit_excl_users='nobody$i';
         SET GLOBAL server_audit_events='CONNECT,QUERY_DML,QUERY_DDL';
         SET GLOBAL server_audit_events='CONNECT,QUERY';
         SET GLOBAL server_audit_query_log_limit=$((100 + i % 900));
         SET GLOBAL server_audit_file_path='/var/lib/mysql/audit_$((i % 2)).log';
         SET GLOBAL server_audit_logging=OFF; SET GLOBAL server_audit_logging=ON" >/dev/null
  done
  wait $p1 $p2
  grep -E "transactions:|queries:|ignored errors" "$LOGDIR/load-rw.txt" | sed 's/^/     rw: /'
  grep -E "events/s|total number of events" "$LOGDIR/load-connect.txt" | sed 's/^/     connect: /'
  echo "     config changes: $i rounds"
  sql "SHOW GLOBAL STATUS LIKE 'Server_audit_events%'" | sed 's/^/     /'
  echo "== shutdown ($kind)"
  docker stop -t 300 $C >/dev/null
  docker logs $C > "$LOGDIR/mysqld.txt" 2>&1
  docker rm -f $C >/dev/null 2>&1
  docker network rm $NET >/dev/null 2>&1
  grep -qE "Shutdown complete" "$LOGDIR/mysqld.txt" && echo "     clean shutdown" ||
    { echo "     FAIL: no clean shutdown"; TOTAL_FAIL=$((TOTAL_FAIL+1)); }

  echo "== sanitizer reports ($kind)"
  # A report is a plugin issue when a frame of one of its access / allocation
  # stacks is in the plugin. Context sections do not count: "Thread T.. created
  # by" (TSAN reuses the ids of finished threads, so this can even show an
  # unrelated thread), "Location is ..." and "Mutex M.. created at".
  plugin=0 other=0
  for f in "$LOGDIR"/*.log.*; do
    [ -f "$f" ] || continue
    n_plugin=$(awk '
      /WARNING: ThreadSanitizer|==ERROR:|runtime error:|^(Direct|Indirect) leak/ { flagged = 0; ctx = 0 }
      /^ *#[0-9]+ / {
        if (!ctx && !flagged && /server_audit\.so|server_audit::|server_audit\.cc|audit_log_writer|audit_format/) { c++; flagged = 1 }
        next
      }
      NF { ctx = ($0 ~ /Thread T[0-9]+.*created|Location is|Mutex M[0-9]+.*created/) }
      END { print c+0 }' "$f")
    n_all=$(grep -cE "^(==[0-9]+==ERROR|WARNING: ThreadSanitizer|SUMMARY:|.*runtime error:)" "$f" || true)
    plugin=$((plugin + n_plugin)); other=$((other + n_all))
  done
  echo "     report files: $(ls "$LOGDIR"/*.log.* 2>/dev/null | wc -l), report lines: $other, blocks mentioning server_audit: $plugin"
  grep -hE "^SUMMARY:" "$LOGDIR"/*.log.* 2>/dev/null | sort | uniq -c | sort -rn | head -10 | sed 's/^/     /'
  if [ "$plugin" -gt 0 ]; then
    TOTAL_FAIL=$((TOTAL_FAIL+1))
    echo "     FAIL: sanitizer reports involve server_audit (see $LOGDIR)"
  else
    echo "     ok: no sanitizer report involves server_audit"
  fi
  grep -q "^passed: .* failed: 0" "$LOGDIR/features.txt" || TOTAL_FAIL=$((TOTAL_FAIL+1))
done

echo
echo "failed checks: $TOTAL_FAIL"
[ "$TOTAL_FAIL" = 0 ]

#!/usr/bin/env bash
# sysbench overhead measurement of server_audit on MySQL (Docker; MYSQL_VERSION, default 8.4.7).
#
#   tests/perf/run.sh                 full run (DUR=60 ROUNDS=3, about 1 hour)
#   DUR=10 ROUNDS=1 tests/perf/run.sh smoke run
#
# For each write strategy (ASYNC, SYNC) the server is started once and the
# configurations below are measured in turn, repeated ROUNDS times
# (interleaved, to spread drift of the host over all configurations):
#   none      plugin uninstalled
#   connect   server_audit_events=CONNECT
#   ddl_dcl   server_audit_events=CONNECT,QUERY_DDL,QUERY_DCL
#   query     server_audit_events=CONNECT,QUERY
# Workloads: oltp_read_write, oltp_point_select, connect (tests/perf/connect.lua)
#
# Results: $CSV (default out/perf/results.csv, one line per run), ${CSV%.csv}_summary.txt
set -uo pipefail
export MSYS_NO_PATHCONV=1

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
MYSQL_VERSION="${MYSQL_VERSION:-8.4.7}"   # server version to test
SO="$ROOT/out/mysql-$MYSQL_VERSION/server_audit.so"
[ -f "$SO" ] || { echo "run: MYSQL_VERSION=$MYSQL_VERSION bash scripts/build.sh"; exit 1; }
OUT="$ROOT/out/perf/mysql-$MYSQL_VERSION"
DUR=${DUR:-60}
ROUNDS=${ROUNDS:-3}
STRATEGIES=${STRATEGIES:-"ASYNC SYNC"}
WORKLOADS=${WORKLOADS:-"oltp_read_write oltp_point_select connect"}
SERVER_CPUS=${SERVER_CPUS:-8}
NET=sa-perf
SRV=sa-perf-mysql
VOL=sa-perf-data
mkdir -p "$OUT"
docker image inspect sa-sysbench >/dev/null 2>&1 ||
  docker build -t sa-sysbench -f "$ROOT/docker/sysbench.Dockerfile" "$ROOT/docker"

sql() { docker exec $SRV mysql -h127.0.0.1 -uroot -proot -N -e "$1" 2>/dev/null; }
status() { sql "SHOW GLOBAL STATUS LIKE 'Server_audit_events_$1'" | cut -f2; }

cleanup() { docker rm -f $SRV >/dev/null 2>&1; }
trap cleanup EXIT

# InnoDB data lives in tmpfs: the Docker Desktop volume of the test PC does
# about 7 synchronous 16 KB writes per second, which would make every result a
# disk measurement. The server is CPU bound this way, which is the worst case
# for the relative overhead of the plugin. The audit log goes to a real
# (volume) disk, written with buffered appends as on a production server.
# Binary logging is off so that the tmpfs does not fill up.
start_server() { # strategy
  cleanup
  docker run --rm -v $VOL:/audit --entrypoint chown mysql:$MYSQL_VERSION mysql:mysql /audit
  docker run -d --name $SRV --network $NET --cpus="$SERVER_CPUS" --memory=3g \
    --tmpfs /var/lib/mysql:rw,size=1500m,mode=0777 \
    -e MYSQL_ROOT_PASSWORD=root -v $VOL:/audit \
    -v "$SO:/usr/lib64/mysql/plugin/server_audit.so:ro" \
    mysql:$MYSQL_VERSION \
    --innodb-buffer-pool-size=1G --innodb-flush-log-at-trx-commit=2 \
    --disable-log-bin --max-connections=2000 \
    --plugin-load-add=server_audit.so \
    --loose-server-audit-write-strategy="$1" \
    --loose-server-audit-file-path=/audit/server_audit.log \
    --loose-server-audit-file-rotate-size=200000000 \
    --loose-server-audit-file-rotations=2 >/dev/null
  local up=0
  for _ in $(seq 1 200); do sql "SELECT 1" >/dev/null && { up=1; break; }; sleep 2; done
  [ $up = 1 ] || { docker logs $SRV | tail -20; exit 1; }
  echo "== prepare ($1)"
  sql "CREATE DATABASE sbtest; CREATE USER sb@'%' IDENTIFIED BY 'sb';
       GRANT ALL ON sbtest.* TO sb@'%'; SET GLOBAL server_audit_logging=OFF"
  sb oltp_read_write 8 prepare >/dev/null
  sql "SET GLOBAL server_audit_logging=ON"
  # caching_sha2_password: one full (TLS) login puts sb in the auth cache so
  # that sysbench's plain connections can use fast authentication
  docker exec $SRV mysql -h127.0.0.1 -usb -psb -e "SELECT 1" >/dev/null 2>&1
}

sb() { # workload threads cmd [extra...]
  local w=$1 t=$2 cmd=$3; shift 3
  local script=$w
  [ "$w" = connect ] && script=/perf/connect.lua
  # connect workload: reuse TIME_WAIT ports, or the client runs out of them
  docker run --rm --network $NET -v "$ROOT/tests/perf:/perf:ro" \
    --sysctl net.ipv4.tcp_tw_reuse=1 \
    --sysctl net.ipv4.ip_local_port_range="1024 65000" sa-sysbench \
    $script --db-driver=mysql --mysql-host=$SRV --mysql-user=sb \
    --mysql-password=sb --mysql-db=sbtest --tables=8 --table-size=100000 \
    --threads=$t --percentile=99 "$@" $cmd
}

threads_of() { case $1 in oltp_read_write) echo 16;; oltp_point_select) echo 32;; connect) echo 16;; esac; }

set_config() { # config
  local installed
  installed=$(sql "SELECT COUNT(*) FROM information_schema.plugins WHERE plugin_name='server_audit'")
  if [ "$1" = none ]; then
    [ "$installed" = 1 ] && sql "UNINSTALL PLUGIN server_audit"
    return
  fi
  [ "$installed" = 0 ] && sql "INSTALL PLUGIN server_audit SONAME 'server_audit.so'"
  case $1 in
    connect) sql "SET GLOBAL server_audit_events='CONNECT'";;
    ddl_dcl) sql "SET GLOBAL server_audit_events='CONNECT,QUERY_DDL,QUERY_DCL'";;
    query)   sql "SET GLOBAL server_audit_events='CONNECT,QUERY'";;
  esac
}

docker network create $NET >/dev/null 2>&1
docker volume rm $VOL >/dev/null 2>&1
docker volume create $VOL >/dev/null

CSV=${CSV:-"$OUT/results.csv"}
[ -f "$CSV" ] || echo "strategy,workload,config,round,tps,qps,p99_ms,written,lost,errors" > "$CSV"

for strategy in $STRATEGIES; do
  start_server "$strategy"
  configs=${CONFIGS:-"none connect ddl_dcl query"}
  [ "$strategy" = SYNC ] && configs="none query"
  echo "== $strategy warm-up"
  set_config none
  sb oltp_read_write 16 run --time=$((DUR / 2 + 10)) >/dev/null
  for round in $(seq 1 "$ROUNDS"); do
    for w in $WORKLOADS; do
      for cfg in $configs; do
        set_config "$cfg"
        w0=$(status written); l0=$(status lost)
        res=$(sb "$w" "$(threads_of "$w")" run --time="$DUR" 2>&1)
        w1=$(status written); l1=$(status lost)
        tps=$(echo "$res" | awk '/transactions:/ {gsub(/\(/,"",$3); print $3}')
        qps=$(echo "$res" | awk '/queries:/ && /per sec/ {gsub(/\(/,"",$3); print $3}')
        p99=$(echo "$res" | awk '/99th percentile:/ {print $3}')
        err=$(echo "$res" | awk '/ignored errors:/ {print $3}')
        dw=$(( ${w1:-0} - ${w0:-0} )); dl=$(( ${l1:-0} - ${l0:-0} ))
        [ "$cfg" = none ] && { dw=0; dl=0; }
        echo "$strategy,$w,$cfg,$round,$tps,$qps,$p99,$dw,$dl,${err:-0}" | tee -a "$CSV"
        [ -z "$tps" ] && echo "$res" | tail -20
      done
    done
  done
done

bash "$ROOT/tests/perf/summary.sh" "$CSV" | tee "${CSV%.csv}_summary.txt"

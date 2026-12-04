#!/usr/bin/env bash
# server_audit in a replication setup (Docker; MYSQL_VERSION, default 8.4.7).
# Source and replica both load the plugin (events CONNECT,QUERY); GTID based
# asynchronous replication with the default multi-threaded applier.
# Checks that replication works with the plugin and what each side records.
# Usage: tests/integration/replication.sh   (after scripts/build.sh)
set -uo pipefail
export MSYS_NO_PATHCONV=1

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
MYSQL_VERSION="${MYSQL_VERSION:-8.4.7}"
SO="$ROOT/out/mysql-$MYSQL_VERSION/server_audit.so"
[ -f "$SO" ] || { echo "run: MYSQL_VERSION=$MYSQL_VERSION bash scripts/build.sh"; exit 1; }
NET=sa-repl-net
SRC=sa-repl-src
REP=sa-repl-rep
OUT="$ROOT/out/it/mysql-$MYSQL_VERSION"
mkdir -p "$OUT"
PASS=0
FAIL=0
ok()  { PASS=$((PASS+1)); echo "  ok   $1"; }
bad() { FAIL=$((FAIL+1)); echo "  FAIL $1"; }
on()  { local c=$1; shift; docker exec $c mysql -h127.0.0.1 -uroot -proot -N -e "$1" 2>/dev/null; }
logf() { docker exec $1 sh -c 'cat /var/lib/mysql/server_audit.log'; }
count() { logf $1 | grep -c -- "$2" || true; }
expect_count() { # container pattern expected description
  local n; n=$(count "$1" "$2")
  [ "$n" = "$3" ] && ok "$4" || bad "$4 (expected $3, got $n)"
}
expect_min() { # container pattern minimum description
  local n; n=$(count "$1" "$2")
  [ "$n" -ge "$3" ] && ok "$4 ($n)" || bad "$4 (expected >= $3, got $n)"
}

cleanup() { docker rm -f $SRC $REP >/dev/null 2>&1; docker network rm $NET >/dev/null 2>&1; }
cleanup
trap cleanup EXIT
docker network create $NET >/dev/null

start() { # name server_id
  docker run -d --name $1 --network $NET -e MYSQL_ROOT_PASSWORD=root \
    -v "$SO:/usr/lib64/mysql/plugin/server_audit.so:ro" \
    mysql:$MYSQL_VERSION --plugin-load-add=server_audit.so \
    --loose-server-audit-events=CONNECT,QUERY \
    --server-id=$2 --gtid-mode=ON --enforce-gtid-consistency=ON >/dev/null
}
start $SRC 1
start $REP 2
for c in $SRC $REP; do
  for _ in $(seq 1 200); do on $c "SELECT 1" >/dev/null && break; sleep 3; done
  on $c "SELECT 1" >/dev/null || { echo "$c did not start"; docker logs $c 2>&1 | tail; exit 1; }
done

echo "== set up replication"
on $SRC "CREATE USER repl@'%' IDENTIFIED BY 'Repl#Secret1'; GRANT REPLICATION SLAVE ON *.* TO repl@'%';
         CREATE USER app@'%' IDENTIFIED BY 'App#123'; GRANT ALL ON shop.* TO app@'%'"
on $REP "CHANGE REPLICATION SOURCE TO SOURCE_HOST='$SRC', SOURCE_USER='repl',
           SOURCE_PASSWORD='Repl#Secret1', SOURCE_AUTO_POSITION=1, GET_SOURCE_PUBLIC_KEY=1;
         START REPLICA"
for _ in $(seq 1 30); do
  io=$(on $REP "SELECT SERVICE_STATE FROM performance_schema.replication_connection_status")
  [ "$io" = "ON" ] && break; sleep 1
done
[ "$io" = "ON" ] && ok "replica connected (IO thread $io)" || bad "replica IO thread: $io"
workers=$(on $REP "SELECT @@replica_parallel_workers")
echo "     replica_parallel_workers=$workers"

echo "== workload on the source"
docker exec $SRC mysql -h127.0.0.1 -uapp -pApp#123 -e "
  CREATE DATABASE shop; CREATE TABLE shop.t (id INT PRIMARY KEY, v VARCHAR(100));
  INSERT INTO shop.t VALUES (1,'repl-row-1'),(2,'repl-row-2');
  UPDATE shop.t SET v='repl-updated' WHERE id=1;
  DELETE FROM shop.t WHERE id=2;
  CREATE USER IF NOT EXISTS u_repl@'%' IDENTIFIED BY 'U#Secret2'" 2>/dev/null
on $SRC "CREATE USER u_repl2@'%' IDENTIFIED BY 'U#Secret3'"
for i in $(seq 1 200); do echo "INSERT INTO shop.t VALUES ($((i+100)), 'bulk $i');"; done |
  docker exec -i $SRC mysql -h127.0.0.1 -uroot -proot 2>/dev/null

# wait until the replica has applied everything
gtid=$(on $SRC "SELECT @@gtid_executed" | tr -d '\n')
on $REP "SELECT WAIT_FOR_EXECUTED_GTID_SET('$gtid', 60)" >/dev/null
rows=$(on $REP "SELECT COUNT(*) FROM shop.t")
v1=$(on $REP "SELECT v FROM shop.t WHERE id=1")
[ "$rows" = "201" ] && [ "$v1" = "repl-updated" ] && ok "replica applied all changes ($rows rows)" ||
  bad "replica has $rows rows, id=1 '$v1'"
err=$(on $REP "SELECT CONCAT(LAST_ERROR_NUMBER, ' ', LAST_ERROR_MESSAGE) FROM performance_schema.replication_applier_status_by_worker WHERE LAST_ERROR_NUMBER <> 0 LIMIT 1")
[ -z "$err" ] && ok "no applier errors" || bad "applier error: $err"

echo "== reads on the replica"
docker exec $REP mysql -h127.0.0.1 -uroot -proot -e "SELECT 'read on replica', COUNT(*) FROM shop.t" >/dev/null 2>&1

echo "== source log"
expect_min $SRC ",repl,.*,CONNECT," 1 "replication connection (repl CONNECT) logged"
expect_count $SRC "Repl#Secret1\|U#Secret" 0 "no plain password on the source"
expect_count $SRC ",app,.*,QUERY,.*'INSERT INTO shop.t VALUES (1,\\\\'repl-row-1" 1 "client statements logged"
logf $SRC | grep ",repl," | cut -d, -f3,7- | sort | uniq -c | sort -rn | head -8 | sed 's/^/     /'

echo "== replica log"
expect_count $REP "CHANGE REPLICATION SOURCE TO .*SOURCE_PASSWORD = \*\*\*\*\*" 1 "CHANGE REPLICATION SOURCE logged, password masked"
expect_count $REP "Repl#Secret1\|U#Secret" 0 "no plain password on the replica"
expect_count $REP "'START REPLICA'" 1 "START REPLICA logged"
expect_count $REP "repl-row\|bulk [0-9]\|u_repl" 0 "replicated changes are not logged on the replica"
expect_count $REP "read on replica" 1 "client statements on the replica logged"
expect_count $REP ",repl,\|,app," 0 "no records for users that never connected to the replica"

echo "== replica restart"
on $REP "STOP REPLICA"
docker restart $REP >/dev/null
for _ in $(seq 1 200); do on $REP "SELECT 1" >/dev/null && break; sleep 3; done
on $SRC "INSERT INTO shop.t VALUES (1000, 'after restart')"
gtid=$(on $SRC "SELECT @@gtid_executed" | tr -d '\n')
on $REP "SELECT WAIT_FOR_EXECUTED_GTID_SET('$gtid', 60)" >/dev/null
v=$(on $REP "SELECT v FROM shop.t WHERE id=1000")
[ "$v" = "after restart" ] && ok "replication resumes after replica restart" || bad "replica did not catch up ('$v')"
expect_count $REP "'STOP REPLICA'" 1 "STOP REPLICA logged"
st=$(on $REP "SELECT plugin_status FROM information_schema.plugins WHERE plugin_name='server_audit'")
[ "$st" = "ACTIVE" ] && ok "plugin active on the replica after restart" || bad "plugin status $st"

echo "== error logs"
for c in $SRC $REP; do
  docker logs $c 2>&1 | grep -iE "server_audit.*(error|warn)|\[ERROR\].*(Replica|Slave)" | tail -3 | sed "s/^/     $c: /"
done
logf $SRC > "$OUT/replication-source.log"
logf $REP > "$OUT/replication-replica.log"

echo
echo "passed: $PASS  failed: $FAIL"
[ "$FAIL" = 0 ]

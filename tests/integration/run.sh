#!/usr/bin/env bash
# Integration test: load out/mysql-<version>/server_audit.so into MySQL (MYSQL_VERSION, default 8.4.7), run
# the scenario, and run the same scenario against MariaDB server_audit as the
# reference. Results:
#   out/it/mysql.log     audit log written by our plugin
#   out/it/mariadb.log   audit log written by MariaDB server_audit
#   out/it/*.norm        same logs with variable fields masked
set -euo pipefail
export MSYS_NO_PATHCONV=1

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
MYSQL_VERSION="${MYSQL_VERSION:-8.4.7}"   # server version to test
SO="$ROOT/out/mysql-$MYSQL_VERSION/server_audit.so"
[ -f "$SO" ] || { echo "run: MYSQL_VERSION=$MYSQL_VERSION bash scripts/build.sh"; exit 1; }
OUT="$ROOT/out/it/mysql-$MYSQL_VERSION"
mkdir -p "$OUT"

cleanup() { docker rm -f sa-mysql sa-mariadb >/dev/null 2>&1 || true; }
trap cleanup EXIT
cleanup

docker run -d --name sa-mysql -e MYSQL_ROOT_PASSWORD=root -e TZ=UTC \
  -v "$SO:/usr/lib64/mysql/plugin/server_audit.so:ro" \
  -v "$ROOT/tests/integration:/it:ro" \
  mysql:$MYSQL_VERSION --plugin-load-add=server_audit.so >/dev/null

docker run -d --name sa-mariadb -e MARIADB_ROOT_PASSWORD=root -e TZ=UTC \
  -v "$ROOT/tests/integration:/it:ro" \
  mariadb:11.4 --plugin-load-add=server_audit >/dev/null

wait_ready() { # container client
  for _ in $(seq 1 200); do
    if docker exec "$1" "$2" -h127.0.0.1 -uroot -proot -e "SELECT 1" >/dev/null 2>&1; then return 0; fi
    sleep 2
  done
  docker logs "$1" | tail -30
  return 1
}
wait_ready sa-mysql mysql
wait_ready sa-mariadb mariadb

SETUP="SET GLOBAL server_audit_file_path='/var/lib/mysql/scenario.log';
       SET GLOBAL server_audit_events='CONNECT,QUERY';
       SET GLOBAL server_audit_logging=ON;"
docker exec sa-mysql mysql -h127.0.0.1 -uroot -proot -e "$SETUP" 2>/dev/null
docker exec sa-mariadb mariadb -h127.0.0.1 -uroot -proot -e "$SETUP" 2>/dev/null

docker exec sa-mysql bash /it/scenario.sh mysql >/dev/null 2>&1 || true
docker exec sa-mariadb bash /it/scenario.sh mariadb >/dev/null 2>&1 || true
sleep 1

docker exec sa-mysql cat /var/lib/mysql/scenario.log > "$OUT/mysql.log"
docker exec sa-mariadb cat /var/lib/mysql/scenario.log > "$OUT/mariadb.log"

# Mask fields that differ by nature: timestamp, serverhost, connection id,
# query id.
normalize() {
  awk -F, 'BEGIN{OFS=","} {$1="TS"; $2="HOST"; $5="CID"; $6="QID"; print}' "$1"
}
normalize "$OUT/mysql.log" > "$OUT/mysql.norm"
normalize "$OUT/mariadb.log" > "$OUT/mariadb.norm"

echo "== status (mysql)"
docker exec sa-mysql mysql -h127.0.0.1 -uroot -proot -e \
  "SHOW GLOBAL STATUS LIKE 'Server_audit%'; SHOW GLOBAL VARIABLES LIKE 'server_audit%'" 2>/dev/null
echo "== error log (mysql)"
docker logs sa-mysql 2>&1 | grep -i "server_audit" | tail -10 || true

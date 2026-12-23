#!/usr/bin/env bash
# Feature checks of server_audit on MySQL (Docker; MYSQL_VERSION, default 8.4.7).
# Usage: tests/integration/features.sh   (after scripts/build.sh)
set -uo pipefail
export MSYS_NO_PATHCONV=1

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
MYSQL_VERSION="${MYSQL_VERSION:-8.4.7}"   # server version to test
SO="${SO:-$ROOT/out/mysql-$MYSQL_VERSION/server_audit.so}"
# extra docker run arguments, e.g. sanitizer runtime (tests/integration/sanitize.sh)
read -r -a EXTRA_RUN_ARGS <<< "${DOCKER_RUN_ARGS:-}"
IMAGE_ARGS="${MYSQL_ENTRYPOINT_ARGS:-}"
[ -f "$SO" ] || { echo "run: MYSQL_VERSION=$MYSQL_VERSION bash scripts/build.sh"; exit 1; }
C="${FEAT_CONTAINER:-sa-feat}"
PASS=0
FAIL=0

ok()   { PASS=$((PASS+1)); echo "  ok   $1"; }
bad()  { FAIL=$((FAIL+1)); echo "  FAIL $1"; }
sql()  { docker exec $C mysql -h127.0.0.1 -uroot -proot -N -e "$1" 2>/dev/null; }
app()  { docker exec $C mysql -h127.0.0.1 -uapp -pApp#123 -N -e "$1" 2>/dev/null; }
logf() { docker exec $C sh -c "cat /var/lib/mysql/$1 2>/dev/null"; }
# reset the log: switch to a fresh file
newlog() { sql "SET GLOBAL server_audit_file_path='/var/lib/mysql/$1'"; }
count() { logf "$1" | grep -c -- "$2" || true; }
expect_count() { # file pattern expected description
  local n; n=$(count "$1" "$2")
  [ "$n" = "$3" ] && ok "$4" || bad "$4 (expected $3, got $n)"
}

docker rm -f $C >/dev/null 2>&1
docker run -d --name $C -e MYSQL_ROOT_PASSWORD=root "${EXTRA_RUN_ARGS[@]}" \
  -v "$SO:/usr/lib64/mysql/plugin/server_audit.so:ro" \
  mysql:$MYSQL_VERSION $IMAGE_ARGS --plugin-load-add=server_audit.so \
  --loose-server-audit-events=CONNECT,QUERY >/dev/null
trap 'docker rm -f $C >/dev/null 2>&1' EXIT
wait_server() {
  for _ in $(seq 1 ${WAIT_ROUNDS:-200}); do sql "SELECT 1" >/dev/null && return 0; sleep 3; done
  echo "server did not start"; docker logs $C 2>&1 | tail -20; exit 1
}
wait_server
sql "SELECT COUNT(*) FROM information_schema.plugins WHERE plugin_name='server_audit' AND plugin_status='ACTIVE'" | grep -q 1 ||
  { echo "server_audit plugin is not active"; docker logs $C 2>&1 | grep -i audit; exit 1; }

sql "CREATE DATABASE shop; CREATE TABLE shop.t (id INT PRIMARY KEY, v VARCHAR(100));
     CREATE USER app@'%' IDENTIFIED BY 'App#123'; GRANT ALL ON shop.* TO app@'%'"

echo "== password masking"
newlog pw.log
sql "CREATE USER u1@'%' IDENTIFIED BY 'Secret#1'"
sql "ALTER USER u1@'%' IDENTIFIED BY 'Secret#2'"
sql "SET PASSWORD FOR u1@'%' = 'Secret#3'"
sql "CREATE USER u2@'%' IDENTIFIED WITH caching_sha2_password BY 'Secret#4'"
sql "DROP USER u1@'%', u2@'%'"
expect_count pw.log "Secret#" 0 "no plain password in the log"
expect_count pw.log "\*\*\*\*\*" 4 "4 masked statements"

# Statements the server does not rewrite: parse errors, stored program
# bodies, failed account statements. Every PW_ value must be masked.
newlog pw2.log
for q in \
  "CREATE USERR a1 IDENTIFIED BY 'PW_01'" \
  "CREATE USER a2 IDENTIFIED WITH caching_sha2_password BY 'PW_02' X" \
  "ALTER USER app@'%' IDENTIFIED BY 'PW_03' REPLACE 'PW_04' X" \
  "SET PASSWORD FOR app@'%' = 'PW_05' X" \
  "ALTER USER app@'%' IDENTIFIED WITH caching_sha2_password AS '\$A\$005\$PW_06'" \
  "CREATE PROCEDURE shop.p_pw() CREATE USER a3 IDENTIFIED BY 'PW_07'" \
  "CREATE EVENT shop.e_pw ON SCHEDULE EVERY 1 DAY DO ALTER USER a3 IDENTIFIED BY 'PW_08'" \
  "CHANGE REPLICATION SOURCE TO SOURCE_PASSWORD='PW_09' X" \
  "START REPLICA USER='r' PASSWORD='PW_10'"; do
  sql "$q"
done
expect_count pw2.log "PW_" 0 "no plain password (parse errors, stored programs)"
expect_count pw2.log "IDENTIFIED BY \*\*\*\*\*" 4 "IDENTIFIED BY masked"
expect_count pw2.log "AS \*\*\*\*\*',1827$" 1 "IDENTIFIED ... AS masked"
expect_count pw2.log "<secret>" 0 "server <secret> token normalised"
expect_count pw2.log "'CREATE PROCEDURE shop.p_pw() CREATE USER a3 IDENTIFIED BY \*\*\*\*\*',0$" 1 "procedure body masked"

echo "== events filter"
newlog ev.log
sql "SET GLOBAL server_audit_events='QUERY_DDL'"
app "INSERT INTO shop.t VALUES (1,'a'); SELECT * FROM shop.t"
app "CREATE TABLE shop.t2 (id INT)"
sql "SET GLOBAL server_audit_events='CONNECT,QUERY'"
expect_count ev.log ",app,.*,CONNECT," 0 "QUERY_DDL: no CONNECT records"
expect_count ev.log "INSERT INTO" 0 "QUERY_DDL: no DML"
expect_count ev.log "CREATE TABLE shop.t2" 1 "QUERY_DDL: DDL logged"

newlog ev2.log
sql "SET GLOBAL server_audit_events='QUERY_DML_NO_SELECT'"
app "INSERT INTO shop.t VALUES (2,'b'); SELECT * FROM shop.t"
sql "SET GLOBAL server_audit_events='CONNECT,QUERY'"
expect_count ev2.log "INSERT INTO" 1 "QUERY_DML_NO_SELECT: INSERT logged"
expect_count ev2.log "SELECT \* FROM shop.t" 0 "QUERY_DML_NO_SELECT: SELECT skipped"

newlog ev4.log
sql "SET GLOBAL server_audit_events='QUERY_DML_SELECT'"
app "INSERT INTO shop.t VALUES (3,'c'); SELECT * FROM shop.t WHERE id=3; CREATE TABLE shop.t3 (id INT); SET @x=1"
sql "SET GLOBAL server_audit_events='CONNECT,QUERY'"
expect_count ev4.log ",app,.*,CONNECT," 0 "QUERY_DML_SELECT: no CONNECT records"
expect_count ev4.log "SELECT \* FROM shop.t WHERE id=3" 1 "QUERY_DML_SELECT: SELECT logged"
expect_count ev4.log "INSERT INTO" 0 "QUERY_DML_SELECT: INSERT skipped"
expect_count ev4.log "CREATE TABLE shop.t3" 0 "QUERY_DML_SELECT: DDL skipped"
expect_count ev4.log "SET @x" 0 "QUERY_DML_SELECT: SET skipped"

# syntax errors: the groups cannot select them when the server could not tell
# the kind of statement; QUERY_SYNTAX_ERROR selects them by error code
newlog ev5.log
sql "SET GLOBAL server_audit_events='QUERY_DDL,QUERY_DCL,QUERY_DML_SELECT'"
app "CREAT TABLE shop.zs_ddl (id INT)"
app "GRANTT SELECT ON shop.* TO zs_dcl"
app "SELEC 1 AS zs_sel"
sql "SET GLOBAL server_audit_events='CONNECT,QUERY'"
expect_count ev5.log "zs_ddl\|zs_dcl\|zs_sel" 0 "groups only: unclassified syntax errors not logged"

newlog ev6.log
sql "SET GLOBAL server_audit_events='QUERY_SYNTAX_ERROR'"
app "CREAT TABLE shop.zs_ddl (id INT)"
app "GRANTT SELECT ON shop.* TO zs_dcl"
app "SELEC 1 AS zs_sel"
app "CREATE TABLE shop.zs_paren (id INT"
app "DROP TABLE shop.zs_tail zz"
app "SELECT * FROM shop.zs_missing"
app "SELECT 1 AS zs_ok"
app "INSERT INTO shop.t VALUES (4,'zs_ins')"
sql "SET GLOBAL server_audit_events='CONNECT,QUERY'"
expect_count ev6.log ",app,.*,CONNECT," 0 "QUERY_SYNTAX_ERROR: no CONNECT records"
expect_count ev6.log "CREAT TABLE shop.zs_ddl.*,1064$" 1 "QUERY_SYNTAX_ERROR: misspelled DDL logged"
expect_count ev6.log "GRANTT SELECT.*zs_dcl',1064$" 1 "QUERY_SYNTAX_ERROR: misspelled DCL logged"
expect_count ev6.log "SELEC 1 AS zs_sel',1064$" 1 "QUERY_SYNTAX_ERROR: misspelled SELECT logged"
expect_count ev6.log "zs_paren.*,1064$" 1 "QUERY_SYNTAX_ERROR: incomplete statement logged"
expect_count ev6.log "zs_tail zz',1064$" 1 "QUERY_SYNTAX_ERROR: classified statement with syntax error logged"
expect_count ev6.log "zs_missing" 0 "QUERY_SYNTAX_ERROR: other errors (1146) skipped"
expect_count ev6.log "zs_ok" 0 "QUERY_SYNTAX_ERROR: successful SELECT skipped"
expect_count ev6.log "zs_ins" 0 "QUERY_SYNTAX_ERROR: successful INSERT skipped"

newlog ev7.log
sql "SET GLOBAL server_audit_events='QUERY_DML_SELECT,QUERY_SYNTAX_ERROR'"
app "SELECT 1 AS zs_ok2"
app "SELEC 1 AS zs_sel2"
app "INSERT INTO shop.t VALUES (5,'zs_ins2')"
sql "SET GLOBAL server_audit_events='CONNECT,QUERY'"
expect_count ev7.log "SELECT 1 AS zs_ok2',0$" 1 "QUERY_DML_SELECT,QUERY_SYNTAX_ERROR: SELECT logged"
expect_count ev7.log "SELEC 1 AS zs_sel2',1064$" 1 "QUERY_DML_SELECT,QUERY_SYNTAX_ERROR: syntax error logged"
expect_count ev7.log "zs_ins2" 0 "QUERY_DML_SELECT,QUERY_SYNTAX_ERROR: INSERT skipped"

newlog ev3.log
sql "SET GLOBAL server_audit_events='CONNECT'"
app "SELECT 1"
sql "SET GLOBAL server_audit_events='CONNECT,QUERY'"
expect_count ev3.log ",app,.*,CONNECT," 1 "CONNECT only: connect logged"
expect_count ev3.log ",QUERY,.*SELECT 1" 0 "CONNECT only: query skipped"

echo "== user filters"
newlog us.log
sql "SET GLOBAL server_audit_excl_users='app'"
app "SELECT 'excluded'"
sql "SET GLOBAL server_audit_excl_users=''"
sql "SET GLOBAL server_audit_incl_users='app'"
sql "SELECT 'root not included'"
app "SELECT 'included'"
sql "SET GLOBAL server_audit_incl_users=''"
expect_count us.log "excluded" 0 "excl_users skips app"
expect_count us.log "root not included" 0 "incl_users skips root"
expect_count us.log "SELECT \\\\'included" 1 "incl_users logs app"

echo "== query_log_limit"
newlog lim.log
sql "SET GLOBAL server_audit_query_log_limit=20"
sql "SELECT 'abcdefghijklmnopqrstuvwxyz'"
sql "SET GLOBAL server_audit_query_log_limit=1024"
expect_count lim.log ",'SELECT \\\\'abcdefghijk',0" 1 "query cut to 20 output bytes"

echo "== statements"
newlog st.log
app "USE shop; PREPARE s FROM 'SELECT v FROM t WHERE id=?'; SET @a=1; EXECUTE s USING @a"
app "SELECT 1; SELECT 2"
docker exec $C mysql -h127.0.0.1 -uapp -pApp#123 shop -e "CALL no_such_proc()" >/dev/null 2>&1
expect_count st.log "'PREPARE s FROM" 1 "PREPARE logged"
expect_count st.log "'SELECT v FROM t WHERE id=1'" 1 "EXECUTE logged as the executed statement"
expect_count st.log "'SELECT 1'" 1 "multi statement: 1st"
expect_count st.log "'SELECT 2'" 1 "multi statement: 2nd"
expect_count st.log "CALL no_such_proc().*,1305$" 1 "error code recorded"

# Binary protocol and COM_CHANGE_USER need a real client (tests/client).
docker image inspect sa-client >/dev/null 2>&1 ||
  docker build -q -t sa-client -f "$ROOT/docker/client.Dockerfile" "$ROOT/tests/client" >/dev/null
client() { docker run --rm -i --network container:$C sa-client >/dev/null; }

echo "== binary protocol (COM_STMT_PREPARE / COM_STMT_EXECUTE)"
newlog ps.log
client <<'EOF'
connect app App#123 shop
prepare INSERT INTO t (id, v) VALUES (?, ?)
exec 101|it's
exec 102|\N
exec 101|dup
prepare SELECT v FROM t WHERE id = ?
exec 101
exec 102
prepare INSERT INTO t (id, v) VALUES (103, ?)
longdata 0 long-data-value
prepare SELEC bad
prepare SELECT * FROM mysql.user
prepare ALTER USER app@'%' IDENTIFIED BY 'Secret#PS1' BAD
prepare CREATE USER ps1@'%' IDENTIFIED BY 'Secret#PS2'
exec
query SELECT 'after ps'
EOF
expect_count ps.log ",app,.*,QUERY,shop,'INSERT INTO t (id, v) VALUES (\\\\'101\\\\', \\\\'it\\\\\\\\\\\\'s\\\\')',0$" 1 "execute: params filled in and escaped"
expect_count ps.log "VALUES (\\\\'102\\\\', NULL)',0$" 1 "execute: NULL param"
expect_count ps.log "VALUES (\\\\'101\\\\', \\\\'dup\\\\')',1062$" 1 "execute: error code"
expect_count ps.log "'SELECT v FROM t WHERE id = \\\\'10[12]\\\\'',0$" 2 "execute: one record per execution"
expect_count ps.log "VALUES (103, \\\\'long-data-value\\\\')',0$" 1 "execute: COM_STMT_SEND_LONG_DATA value"
expect_count ps.log "'INSERT INTO t (id, v) VALUES (?, ?)'" 0 "successful prepare not logged"
expect_count ps.log "'SELEC bad',1064$" 1 "failed prepare (syntax) logged"
expect_count ps.log "'SELECT \* FROM mysql.user',1142$" 1 "failed prepare (privilege) logged"
expect_count ps.log "Secret#PS" 0 "no plain password (prepare / execute)"
expect_count ps.log "ALTER USER .*IDENTIFIED BY \*\*\*\*\*',1064$" 1 "failed prepare: password masked"
expect_count ps.log "CREATE USER .*IDENTIFIED BY \*\*\*\*\*',1227$" 1 "execute: password masked"
expect_count ps.log "'SELECT \\\\'after ps\\\\'',0$" 1 "text protocol after prepared statements"

newlog ps2.log
sql "SET GLOBAL server_audit_events='QUERY_DML_NO_SELECT'"
client <<'EOF'
connect app App#123 shop
prepare INSERT INTO t (id, v) VALUES (?, 'f')
exec 110
prepare SELECT v FROM t WHERE id = ?
exec 110
prepare INSERT INTO no_such_table_ps VALUES (1)
prepare SELECT * FROM no_such_table_ps
EOF
sql "SET GLOBAL server_audit_events='CONNECT,QUERY'"
expect_count ps2.log "VALUES (\\\\'110\\\\', \\\\'f\\\\')" 1 "QUERY_DML_NO_SELECT: executed INSERT logged"
expect_count ps2.log "SELECT v FROM" 0 "QUERY_DML_NO_SELECT: executed SELECT skipped"
expect_count ps2.log "'INSERT INTO no_such_table_ps VALUES (1)',1146$" 1 "QUERY_DML_NO_SELECT: failed INSERT prepare logged"
expect_count ps2.log "SELECT \* FROM no_such_table_ps" 0 "QUERY_DML_NO_SELECT: failed SELECT prepare skipped"

newlog ps3.log
sql "SET GLOBAL server_audit_events='QUERY_DML_SELECT'"
client <<'EOF'
connect app App#123 shop
prepare INSERT INTO t (id, v) VALUES (?, 'g')
exec 111
prepare SELECT v FROM t WHERE id = ?
exec 111
EOF
sql "SET GLOBAL server_audit_events='CONNECT,QUERY'"
expect_count ps3.log "VALUES (\\\\'111\\\\', \\\\'g\\\\')" 0 "QUERY_DML_SELECT: executed INSERT skipped"
expect_count ps3.log "SELECT v FROM t WHERE id = \\\\'111\\\\'" 1 "QUERY_DML_SELECT: executed SELECT logged"

newlog ps4.log
sql "SET GLOBAL server_audit_events='QUERY_SYNTAX_ERROR'"
client <<'EOF'
connect app App#123 shop
prepare SELEC zs_ps_bad
prepare SELECT * FROM zs_ps_missing
prepare SELECT v FROM t WHERE id = ?
exec 111
EOF
sql "SET GLOBAL server_audit_events='CONNECT,QUERY'"
expect_count ps4.log "'SELEC zs_ps_bad',1064$" 1 "QUERY_SYNTAX_ERROR: failed prepare (syntax) logged"
expect_count ps4.log "zs_ps_missing" 0 "QUERY_SYNTAX_ERROR: failed prepare (1146) skipped"
expect_count ps4.log "SELECT v FROM t" 0 "QUERY_SYNTAX_ERROR: executed SELECT skipped"

echo "== COM_CHANGE_USER"
newlog cu.log
client <<'EOF'
connect root root
change app App#123 shop
query SELECT 'as app'
change app wrong shop
EOF
client <<'EOF'
connect root root
change app App#123
EOF
sql "SET GLOBAL server_audit_excl_users='app'"
client <<'EOF'
connect root root
change app App#123 shop
query SELECT 'excluded after change'
EOF
sql "SET GLOBAL server_audit_excl_users=''"
expect_count cu.log ",app,127.0.0.1,[0-9]*,0,CHANGEUSER,shop,,0$" 1 "CHANGEUSER: new user and database"
expect_count cu.log ",app,.*,QUERY,shop,'SELECT \\\\'as app\\\\'',0$" 1 "queries after CHANGEUSER use the new user"
expect_count cu.log ",app,127.0.0.1,[0-9]*,0,CHANGEUSER,,,1045$" 1 "failed CHANGEUSER: error code"
expect_count cu.log ",app,127.0.0.1,[0-9]*,0,CHANGEUSER,,,0$" 1 "CHANGEUSER without database"
expect_count cu.log ",app,.*,CHANGEUSER,shop,,0$" 1 "excl_users: CHANGEUSER to app skipped"
expect_count cu.log "excluded after change" 0 "excl_users: queries after CHANGEUSER skipped"
cu_id=$(logf cu.log | grep ",CHANGEUSER,shop,,0$" | cut -d, -f5)
expect_count cu.log ",root,127.0.0.1,$cu_id,0,CONNECT," 1 "CHANGEUSER keeps the connection id"

if [ "${MYSQL_VERSION%%.*}" -ge 9 ]; then
  # LIBRARY -> QUERY_DDL, MASKING POLICY -> QUERY_DCL. Without the masking
  # component (Community) masking policy statements fail after parsing; they
  # are still classified and logged with their error code.
  echo "== MySQL 9.x commands"
  newlog v9.log
  LIB="LANGUAGE JAVASCRIPT AS 'export function f(n) { return n; }'"
  MP="(i) CASE WHEN CURRENT_USER_IN ('app') THEN i ELSE 'x' END"
  sql "SET GLOBAL server_audit_events='QUERY_DDL'"
  sql "CREATE LIBRARY shop.lib1 $LIB; ALTER LIBRARY shop.lib1 COMMENT 'c'; DROP LIBRARY shop.lib1"
  sql "CREATE MASKING POLICY mp_in_ddl$MP"
  sql "SET GLOBAL server_audit_events='QUERY_DCL'"
  sql "CREATE MASKING POLICY mp_in_dcl$MP"
  sql "DROP MASKING POLICY mp_in_dcl"
  sql "CREATE LIBRARY shop.lib_in_dcl $LIB"
  sql "SET GLOBAL server_audit_events='CONNECT,QUERY'"
  expect_count v9.log "'CREATE LIBRARY shop.lib1 " 1 "QUERY_DDL: CREATE LIBRARY"
  expect_count v9.log "'ALTER LIBRARY shop.lib1 " 1 "QUERY_DDL: ALTER LIBRARY"
  expect_count v9.log "'DROP LIBRARY shop.lib1'" 1 "QUERY_DDL: DROP LIBRARY"
  expect_count v9.log "mp_in_ddl" 0 "QUERY_DDL: no MASKING POLICY"
  expect_count v9.log "'CREATE MASKING POLICY mp_in_dcl" 1 "QUERY_DCL: CREATE MASKING POLICY"
  expect_count v9.log "'DROP MASKING POLICY mp_in_dcl'" 1 "QUERY_DCL: DROP MASKING POLICY"
  expect_count v9.log "lib_in_dcl" 0 "QUERY_DCL: no LIBRARY"
  logf v9.log | cut -d, -f7- | sed 's/^/     /'
fi

echo "== rotation"
newlog rot.log
sql "SET GLOBAL server_audit_file_rotate_now=ON"
sql "SELECT 'after rotate'"
expect_count rot.log.1 "server_audit_file_rotate_now" 0 "rotated file exists (rotate_now)"
docker exec $C test -f /var/lib/mysql/rot.log.1 && ok "rot.log.1 created" || bad "rot.log.1 created"
expect_count rot.log "after rotate" 1 "new file receives new records"
sql "SET GLOBAL server_audit_file_rotate_size=1000"
for i in $(seq 1 30); do sql "SELECT 'fill $i padding padding padding padding'" ; done
n=$(docker exec $C sh -c 'ls /var/lib/mysql/rot.log* | wc -l')
[ "$n" -ge 3 ] && ok "size based rotation ($n files)" || bad "size based rotation ($n files)"
sql "SET GLOBAL server_audit_file_rotations=0"
sql "SET GLOBAL server_audit_file_rotate_size=1000000"

echo "== file permissions"
mode=$(docker exec $C stat -c %a /var/lib/mysql/rot.log)
[ "$mode" = "640" ] && ok "mode 640" || bad "mode $mode"

echo "== logging off/on"
newlog off.log
sql "SET GLOBAL server_audit_logging=OFF"
sql "SELECT 'while off'"
sql "SET GLOBAL server_audit_logging=ON"
sql "SELECT 'back on'"
expect_count off.log "while off" 0 "nothing logged while OFF"
expect_count off.log "back on" 1 "logging resumes"

echo "== bad file path"
sql "SET GLOBAL server_audit_file_path='/nonexistent/x.log'"
cur=$(sql "SHOW GLOBAL VARIABLES LIKE 'server_audit_file_path'" | cut -f2)
[ "$cur" = "/var/lib/mysql/off.log" ] && ok "invalid path rejected, old file kept" || bad "file_path is $cur"

echo "== uninstall / install"
sql "UNINSTALL PLUGIN server_audit"
st=$(sql "SELECT COUNT(*) FROM information_schema.plugins WHERE plugin_name='server_audit'")
sql "INSTALL PLUGIN server_audit SONAME 'server_audit.so'"
st2=$(sql "SELECT plugin_status FROM information_schema.plugins WHERE plugin_name='server_audit'")
[ "$st" = "0" ] && [ "$st2" = "ACTIVE" ] && ok "uninstall + install" || bad "uninstall/install ($st/$st2)"
sql "SELECT 'after reinstall'"
expect_count server_audit.log "after reinstall" 1 "logs again after reinstall (default file)"

echo "== shutdown flushes buffer"
sql "SELECT 'last before shutdown'"
docker restart $C >/dev/null
wait_server
expect_count server_audit.log "last before shutdown" 1 "record written before shutdown"

echo "== error log"
docker logs $C 2>&1 | grep -iE "server_audit.*(error|warn)" | tail -5

echo
echo "passed: $PASS  failed: $FAIL"
[ "$FAIL" = 0 ]

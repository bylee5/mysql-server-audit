#!/usr/bin/env bash
# Runs inside the database container. $1 = client binary (mysql | mariadb).
# The same statements are executed against MySQL + our plugin and against
# MariaDB + its server_audit plugin (reference) to compare the audit logs.
C="$1"
R="$C -h127.0.0.1 -uroot -proot"
A="$C -h127.0.0.1 -uapp -pAppPass#2"

$R -e "CREATE DATABASE shop"
$R shop -e "CREATE TABLE orders (id INT PRIMARY KEY, status VARCHAR(20))"
$R -e "CREATE USER 'app'@'%' IDENTIFIED BY 'AppPass#1'"
$R -e "GRANT SELECT, INSERT, UPDATE ON shop.* TO 'app'@'%'"
$R -e "ALTER USER 'app'@'%' IDENTIFIED BY 'AppPass#2'"

$A shop -e "INSERT INTO orders VALUES (7,'NEW')"
$A shop -e "UPDATE orders SET status='PAID' WHERE id=7"
$A shop -e "SELECT * FROM orders WHERE status = 'PAID' /* 한글 주석 */"
$A shop -e "SELECT * FROM no_such_table" || true
$A -e "SELECT 'multi
line', 'tab	x', 'back\\\\slash', \"dq'sq\""
$A -e "USE shop; SELECT 1; DELETE FROM orders WHERE id=999" || true
$A shop -e "  /* leading comment */ SELECT COUNT(*) FROM orders"

$C -h127.0.0.1 -uapp -pwrong -e "SELECT 1" || true
$C -h127.0.0.1 -unobody -pwrong -e "SELECT 1" || true

$R -e "DROP USER 'app'@'%'"
$R -e "DROP DATABASE shop"

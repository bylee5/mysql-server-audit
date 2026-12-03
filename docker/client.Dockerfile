# Test client for the binary protocol / COM_CHANGE_USER checks
# (tests/client/audit_client.c, used by tests/integration/features.sh).
# Linked against the official MySQL client library (libmysqlclient; the
# mysql84 release package installs the current LTS client, 9.7 as of 2026-12).
# The client protocol is the same for 8.4 / 9.7 / 26.10 servers.
FROM oraclelinux:9-slim
RUN rpm -i https://repo.mysql.com/mysql84-community-release-el9.rpm \
 && microdnf -y install gcc mysql-community-devel \
 && microdnf clean all
COPY audit_client.c /src/audit_client.c
RUN gcc -O2 -Wall -o /usr/local/bin/audit_client /src/audit_client.c \
        $(mysql_config --cflags --libs)
ENTRYPOINT ["audit_client"]

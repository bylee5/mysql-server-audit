# server_audit plugin for MySQL Community Server 8.4 / 9.7 / 26.10.
# Copy (or mount) this directory to <mysql-source>/plugin/server_audit.

# SQL commands that only exist in some server versions (MySQL 9.x and later).
# scripts/build.sh does the same check for the unit tests.
FILE(READ ${CMAKE_SOURCE_DIR}/include/my_sqlcommand.h SERVER_AUDIT_SQLCOMMAND_H)
IF(SERVER_AUDIT_SQLCOMMAND_H MATCHES "SQLCOM_CREATE_LIBRARY")
  ADD_DEFINITIONS(-DSERVER_AUDIT_HAVE_SQLCOM_LIBRARY)
ENDIF()
IF(SERVER_AUDIT_SQLCOMMAND_H MATCHES "SQLCOM_CREATE_MASKING_POLICY")
  ADD_DEFINITIONS(-DSERVER_AUDIT_HAVE_SQLCOM_MASKING_POLICY)
ENDIF()

MYSQL_ADD_PLUGIN(server_audit
  server_audit.cc
  audit_format.cc
  audit_log_writer.cc
  MODULE_ONLY
  MODULE_OUTPUT_NAME "server_audit"
  )

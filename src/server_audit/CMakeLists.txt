# server_audit plugin for MySQL Community Server 8.4.
# Copy (or mount) this directory to <mysql-source>/plugin/server_audit.
MYSQL_ADD_PLUGIN(server_audit
  server_audit.cc
  audit_format.cc
  audit_log_writer.cc
  MODULE_ONLY
  MODULE_OUTPUT_NAME "server_audit"
  )

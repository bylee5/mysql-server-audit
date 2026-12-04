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

# Test builds only (scripts/sanitize.sh): instrument the plugin, e.g.
# -DSERVER_AUDIT_SANITIZE=address,undefined or =thread. The server itself is
# not instrumented; the sanitizer runtime is LD_PRELOADed into mysqld.
IF(SERVER_AUDIT_SANITIZE)
  TARGET_COMPILE_OPTIONS(server_audit PRIVATE
    -fsanitize=${SERVER_AUDIT_SANITIZE} -fno-omit-frame-pointer -O1 -g)
  TARGET_LINK_OPTIONS(server_audit PRIVATE -fsanitize=${SERVER_AUDIT_SANITIZE})
  IF(SERVER_AUDIT_SANITIZE MATCHES "thread")
    # libtsan of GCC 11 does not intercept pthread_cond_clockwait, which
    # libstdc++ uses for condition_variable::wait_for: TSAN then misses the
    # unlock inside the wait and reports false double locks / races. Make
    # libstdc++ use pthread_cond_timedwait instead (test builds only).
    FILE(WRITE ${CMAKE_CURRENT_BINARY_DIR}/tsan_compat.h
      "#include <bits/c++config.h>\n#undef _GLIBCXX_USE_PTHREAD_COND_CLOCKWAIT\n")
    TARGET_COMPILE_OPTIONS(server_audit PRIVATE
      -include ${CMAKE_CURRENT_BINARY_DIR}/tsan_compat.h)
  ENDIF()
ENDIF()

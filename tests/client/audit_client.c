/*
 * Test client for the server_audit integration tests.
 *
 * Sends protocol commands that the mysql CLI cannot send:
 *   COM_STMT_PREPARE / COM_STMT_EXECUTE / COM_STMT_SEND_LONG_DATA (binary protocol)
 *   COM_CHANGE_USER
 *
 * Reads one command per line from stdin:
 *   connect <user> <password> [db]
 *   query <sql>
 *   prepare <sql>               prepares the (single) current statement
 *   exec [p1|p2|...]            executes it; params are sent as strings, \N = NULL
 *   longdata <n> <text>         COM_STMT_SEND_LONG_DATA for param n, then exec
 *   close                       closes the statement
 *   change <user> <password> [db]
 *   quit
 * Prints "ok" or "ERR <errno> <message>" per command.
 */
#include <mysql.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PARAMS 16

static MYSQL *conn;
static MYSQL_STMT *stmt;

static void report(int failed, unsigned int err, const char *msg) {
  if (failed)
    printf("ERR %u %s\n", err, msg);
  else
    printf("ok\n");
  fflush(stdout);
}

static void conn_err(void) { report(1, mysql_errno(conn), mysql_error(conn)); }
static void stmt_err(void) {
  report(1, mysql_stmt_errno(stmt), mysql_stmt_error(stmt));
}

/* Consume every result set, so that the connection stays usable. */
static void drain_stmt(void) {
  do {
    if (mysql_stmt_field_count(stmt) > 0) {
      mysql_stmt_store_result(stmt);
      mysql_stmt_free_result(stmt);
    }
  } while (mysql_stmt_next_result(stmt) == 0);
}

static void do_connect(char *args) {
  char *user = strtok(args, " ");
  char *pass = strtok(NULL, " ");
  char *db = strtok(NULL, " ");
  if (conn) mysql_close(conn);
  conn = mysql_init(NULL);
  unsigned int ssl_mode = SSL_MODE_REQUIRED; /* caching_sha2_password */
  mysql_options(conn, MYSQL_OPT_SSL_MODE, &ssl_mode);
  if (!mysql_real_connect(conn, "127.0.0.1", user, pass, db, 3306, NULL,
                          CLIENT_MULTI_RESULTS))
    conn_err();
  else
    report(0, 0, NULL);
}

static void do_query(const char *sql) {
  if (mysql_query(conn, sql)) {
    conn_err();
    return;
  }
  do {
    MYSQL_RES *r = mysql_store_result(conn);
    if (r) mysql_free_result(r);
  } while (mysql_next_result(conn) == 0);
  report(0, 0, NULL);
}

static void do_prepare(const char *sql) {
  if (stmt) mysql_stmt_close(stmt);
  stmt = mysql_stmt_init(conn);
  if (mysql_stmt_prepare(stmt, sql, strlen(sql)))
    stmt_err();
  else
    report(0, 0, NULL);
}

/* Binds params (strings separated by '|'); long_param >= 0 is sent with
   mysql_stmt_send_long_data instead. */
static void do_exec(char *args, int long_param, const char *long_text) {
  MYSQL_BIND bind[MAX_PARAMS];
  bool is_null[MAX_PARAMS];
  unsigned long len[MAX_PARAMS];
  char *vals[MAX_PARAMS];
  unsigned long n = mysql_stmt_param_count(stmt);
  if (n > MAX_PARAMS) n = MAX_PARAMS;

  memset(bind, 0, sizeof(bind));
  char *save = NULL;
  char *tok = args ? strtok_r(args, "|", &save) : NULL;
  for (unsigned long i = 0; i < n; i++) {
    vals[i] = tok ? tok : "";
    tok = tok ? strtok_r(NULL, "|", &save) : NULL;
    is_null[i] = strcmp(vals[i], "\\N") == 0;
    len[i] = strlen(vals[i]);
    bind[i].buffer_type = MYSQL_TYPE_STRING;
    bind[i].buffer = vals[i];
    bind[i].buffer_length = len[i];
    bind[i].length = &len[i];
    bind[i].is_null = &is_null[i];
  }
  if (n > 0 && mysql_stmt_bind_param(stmt, bind)) {
    stmt_err();
    return;
  }
  if (long_param >= 0 &&
      mysql_stmt_send_long_data(stmt, (unsigned int)long_param, long_text,
                                strlen(long_text))) {
    stmt_err();
    return;
  }
  if (mysql_stmt_execute(stmt)) {
    stmt_err();
    return;
  }
  drain_stmt();
  report(0, 0, NULL);
}

static void do_change(char *args) {
  char *user = strtok(args, " ");
  char *pass = strtok(NULL, " ");
  char *db = strtok(NULL, " ");
  if (stmt) {
    mysql_stmt_close(stmt);
    stmt = NULL;
  }
  if (mysql_change_user(conn, user, pass, db))
    conn_err();
  else
    report(0, 0, NULL);
}

int main(void) {
  char line[65536];
  while (fgets(line, sizeof(line), stdin)) {
    line[strcspn(line, "\r\n")] = 0;
    char *arg = strchr(line, ' ');
    if (arg) *arg++ = 0;
    if (!strcmp(line, "connect"))
      do_connect(arg);
    else if (!strcmp(line, "query"))
      do_query(arg);
    else if (!strcmp(line, "prepare"))
      do_prepare(arg);
    else if (!strcmp(line, "exec"))
      do_exec(arg, -1, NULL);
    else if (!strcmp(line, "longdata")) {
      char *text = strchr(arg, ' ');
      if (text) *text++ = 0;
      do_exec(NULL, atoi(arg), text ? text : "");
    } else if (!strcmp(line, "close")) {
      if (stmt) mysql_stmt_close(stmt);
      stmt = NULL;
      report(0, 0, NULL);
    } else if (!strcmp(line, "change"))
      do_change(arg);
    else if (!strcmp(line, "quit") || !line[0])
      break;
    else
      printf("ERR 0 unknown command %s\n", line);
  }
  if (stmt) mysql_stmt_close(stmt);
  if (conn) mysql_close(conn);
  return 0;
}

// Unit tests for server_audit (no mysqld needed).
// Build: see scripts/run-unit-tests.sh
#include <dirent.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "audit_format.h"
#include "audit_log_writer.h"
#include "my_sqlcommand.h"

using namespace server_audit;

static int g_failed = 0;
static int g_passed = 0;

#define EXPECT_EQ(actual, expected)                                       \
  do {                                                                    \
    auto _a = (actual);                                                   \
    auto _e = (expected);                                                 \
    if (!(_a == _e)) {                                                    \
      std::ostringstream _os;                                             \
      _os << _a;                                                          \
      std::ostringstream _es;                                             \
      _es << _e;                                                          \
      fprintf(stderr, "FAIL %s:%d\n  expected: [%s]\n  actual:   [%s]\n", \
              __FILE__, __LINE__, _es.str().c_str(), _os.str().c_str());  \
      ++g_failed;                                                         \
    } else {                                                              \
      ++g_passed;                                                         \
    }                                                                     \
  } while (0)

#define EXPECT_TRUE(c) EXPECT_EQ(static_cast<bool>(c), true)
#define EXPECT_FALSE(c) EXPECT_EQ(static_cast<bool>(c), false)

static std::string esc(std::string_view s, size_t limit = 0) {
  std::string out;
  append_escaped(out, s, limit);
  return out;
}

static std::string obj(int cmd, std::string_view q, unsigned limit = 1024,
                       int error_code = 0) {
  std::string out;
  append_query_object(out, cmd, q, limit, error_code);
  return out;
}

/* failed statement (e.g. parse error 1064) */
static std::string failed(int cmd, std::string_view q, unsigned limit = 1024) {
  return obj(cmd, q, limit, 1064);
}

static void test_escape() {
  EXPECT_EQ(esc("select 1"), std::string("select 1"));
  EXPECT_EQ(esc("a'b\\c\nd\te\rf"), std::string("a\\'b\\\\c\\nd\\te\\rf"));
  EXPECT_EQ(esc("x\by\fz"), std::string("x\\by\\fz"));
  // multi-byte UTF-8 passes through unchanged
  EXPECT_EQ(esc("SELECT '한글'"), std::string("SELECT \\'한글\\'"));
  // output limit
  EXPECT_EQ(esc("abcdef", 4), std::string("abcd"));
  // an escape pair is never split
  EXPECT_EQ(esc("abc'", 4), std::string("abc"));
}

static void test_query_object() {
  // limit applies to the input first
  EXPECT_EQ(obj(SQLCOM_SELECT, "select 12345", 8), std::string("select 1"));
  EXPECT_EQ(obj(SQLCOM_SELECT, "select 12345", 0), std::string("select 12345"));

  // password already rewritten by MySQL
  EXPECT_EQ(obj(SQLCOM_CREATE_USER,
                "CREATE USER 'u'@'%' IDENTIFIED BY <secret>"),
            std::string("CREATE USER \\'u\\'@\\'%\\' IDENTIFIED BY *****"));
  EXPECT_EQ(obj(SQLCOM_ALTER_USER,
                "ALTER USER 'u'@'%' IDENTIFIED BY <secret> REPLACE <secret>"),
            std::string("ALTER USER \\'u\\'@\\'%\\' IDENTIFIED BY ***** "
                        "REPLACE *****"));
  EXPECT_EQ(obj(SQLCOM_SET_PASSWORD, "SET PASSWORD FOR 'u'@'%'=<secret>"),
            std::string("SET PASSWORD FOR \\'u\\'@\\'%\\'=*****"));
  // <secret> in a non password statement is left alone
  EXPECT_EQ(obj(SQLCOM_SELECT, "select '<secret>'"),
            std::string("select \\'<secret>\\'"));

  // fallback: keyword masking
  EXPECT_EQ(obj(SQLCOM_GRANT,
                "GRANT ALL ON *.* TO 'u'@'%' IDENTIFIED BY 'pw'"),
            std::string("GRANT ALL ON *.* TO \\'u\\'@\\'%\\' IDENTIFIED BY "
                        "*****"));
  EXPECT_EQ(obj(SQLCOM_CREATE_USER,
                "create user u identified   by \"p'w\" "),
            std::string("create user u identified   by ***** "));
  EXPECT_EQ(obj(SQLCOM_SET_OPTION, "SET PASSWORD = PASSWORD('x')"),
            std::string("SET PASSWORD = PASSWORD(*****)"));
  // doubled quotes and backslash escapes stay inside the masked literal
  EXPECT_EQ(obj(SQLCOM_CREATE_USER,
                "CREATE USER 'a'@'%' IDENTIFIED BY 'it''s\\'x' COMMENT 'c'"),
            std::string("CREATE USER \\'a\\'@\\'%\\' IDENTIFIED BY ***** "
                        "COMMENT \\'c\\'"));
  EXPECT_EQ(obj(SQLCOM_ALTER_USER,
                "ALTER USER u IDENTIFIED WITH 'caching_sha2_password' BY 'pw' "
                "REPLACE 'old'"),
            std::string("ALTER USER u IDENTIFIED WITH \\'caching_sha2_password"
                        "\\' BY ***** REPLACE *****"));
  EXPECT_EQ(obj(SQLCOM_ALTER_USER,
                "ALTER USER u IDENTIFIED WITH caching_sha2_password AS '$A$x'"),
            std::string("ALTER USER u IDENTIFIED WITH caching_sha2_password "
                        "AS *****"));
  EXPECT_EQ(obj(SQLCOM_SET_PASSWORD, "SET PASSWORD FOR 'u'@'%' = 'pw'"),
            std::string("SET PASSWORD FOR \\'u\\'@\\'%\\' = *****"));
  EXPECT_EQ(obj(SQLCOM_CHANGE_REPLICATION_SOURCE,
                "CHANGE REPLICATION SOURCE TO SOURCE_USER='r', "
                "SOURCE_PASSWORD = 'pw'"),
            std::string("CHANGE REPLICATION SOURCE TO SOURCE_USER=\\'r\\', "
                        "SOURCE_PASSWORD = *****"));
  EXPECT_EQ(obj(SQLCOM_CREATE_SERVER,
                "CREATE SERVER s OPTIONS (USER 'u', PASSWORD 'pw')"),
            std::string("CREATE SERVER s OPTIONS (USER \\'u\\', PASSWORD "
                        "*****)"));
  EXPECT_EQ(obj(SQLCOM_REPLICA_START,
                "START REPLICA USER = 'r' PASSWORD = <secret>"),
            std::string("START REPLICA USER = \\'r\\' PASSWORD = *****"));
  // RANDOM PASSWORD has no literal
  EXPECT_EQ(obj(SQLCOM_CREATE_USER, "CREATE USER u IDENTIFIED BY RANDOM PASSWORD"),
            std::string("CREATE USER u IDENTIFIED BY RANDOM PASSWORD"));
  // keywords inside literals and quoted identifiers are not keywords
  EXPECT_EQ(obj(SQLCOM_SET_OPTION, "SET @a = 'PASSWORD', @b = 'x'"),
            std::string("SET @a = \\'PASSWORD\\', @b = \\'x\\'"));
  EXPECT_EQ(obj(SQLCOM_SET_OPTION, "SET @`password` = 'x'"),
            std::string("SET @`password` = \\'x\\'"));
  // the output limit is kept when masking
  EXPECT_EQ(obj(SQLCOM_GRANT, "GRANT X IDENTIFIED BY 'pw'", 0),
            std::string("GRANT X IDENTIFIED BY *****"));
  EXPECT_EQ(obj(SQLCOM_GRANT, "GRANT X IDENTIFIED BY 'pw'", 24),
            std::string("GRANT X IDENTIFIED BY "));
  // a literal cut by query_log_limit is still masked
  EXPECT_EQ(obj(SQLCOM_GRANT, "GRANT X IDENTIFIED BY 'secretpw'", 27),
            std::string("GRANT X IDENTIFIED BY *****"));

  // stored program bodies are never rewritten by the server
  EXPECT_EQ(obj(SQLCOM_CREATE_PROCEDURE,
                "CREATE PROCEDURE p() CREATE USER a IDENTIFIED BY 'pw'"),
            std::string("CREATE PROCEDURE p() CREATE USER a IDENTIFIED BY "
                        "*****"));
  EXPECT_EQ(obj(SQLCOM_CREATE_EVENT,
                "CREATE EVENT e ON SCHEDULE EVERY 1 DAY DO "
                "ALTER USER a IDENTIFIED BY 'pw'"),
            std::string("CREATE EVENT e ON SCHEDULE EVERY 1 DAY DO "
                        "ALTER USER a IDENTIFIED BY *****"));
  EXPECT_EQ(obj(SQLCOM_CREATE_PROCEDURE,
                "CREATE PROCEDURE p() SELECT 'IDENTIFIED BY x'"),
            std::string("CREATE PROCEDURE p() SELECT \\'IDENTIFIED BY x\\'"));

  // failed statements (not parsed, so not rewritten by the server)
  EXPECT_EQ(failed(SQLCOM_END, "CREATE USERR u IDENTIFIED BY 'pw'"),
            std::string("CREATE USERR u IDENTIFIED BY *****"));
  EXPECT_EQ(failed(SQLCOM_END, "SET PASSWORD FOR u = 'pw' X"),
            std::string("SET PASSWORD FOR u = ***** X"));
  EXPECT_EQ(failed(SQLCOM_SELECT, "SELECT 'pw' FROM x WHERE"),
            std::string("SELECT \\'pw\\' FROM x WHERE"));
  // successful ordinary statements are not touched
  EXPECT_EQ(obj(SQLCOM_UPDATE, "UPDATE t SET password = 'x'"),
            std::string("UPDATE t SET password = \\'x\\'"));
  EXPECT_EQ(failed(SQLCOM_UPDATE, "UPDATE t SET password = 'x'"),
            std::string("UPDATE t SET password = *****"));
}

static void test_classification() {
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_SELECT),
            (unsigned long long)(EV_QUERY_DML | EV_QUERY_DML_SELECT));
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_INSERT_SELECT),
            (unsigned long long)(EV_QUERY_DML | EV_QUERY_DML_NO_SELECT));
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_INSERT),
            (unsigned long long)(EV_QUERY_DML | EV_QUERY_DML_NO_SELECT));
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_CREATE_TABLE), (unsigned long long)EV_QUERY_DDL);
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_TRUNCATE), (unsigned long long)EV_QUERY_DDL);
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_GRANT), (unsigned long long)EV_QUERY_DCL);
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_ALTER_USER), (unsigned long long)EV_QUERY_DCL);
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_SET_OPTION), (unsigned long long)EV_QUERY_ALL);
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_END), (unsigned long long)EV_QUERY_ALL);
#ifdef SERVER_AUDIT_HAVE_SQLCOM_LIBRARY  // MySQL 9.x
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_CREATE_LIBRARY), (unsigned long long)EV_QUERY_DDL);
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_ALTER_LIBRARY), (unsigned long long)EV_QUERY_DDL);
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_DROP_LIBRARY), (unsigned long long)EV_QUERY_DDL);
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_SHOW_CREATE_LIBRARY), (unsigned long long)EV_QUERY_ALL);
  printf("  (MySQL 9.x LIBRARY commands checked)\n");
#endif
#ifdef SERVER_AUDIT_HAVE_SQLCOM_MASKING_POLICY  // MySQL 9.x
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_CREATE_MASKING_POLICY), (unsigned long long)EV_QUERY_DCL);
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_DROP_MASKING_POLICY), (unsigned long long)EV_QUERY_DCL);
  EXPECT_EQ(sql_command_to_cmdtype(SQLCOM_SHOW_CREATE_MASKING_POLICY), (unsigned long long)EV_QUERY_ALL);
  printf("  (MySQL 9.x MASKING POLICY commands checked)\n");
#endif

  const auto sel = sql_command_to_cmdtype(SQLCOM_SELECT);
  const auto ins = sql_command_to_cmdtype(SQLCOM_INSERT);
  const auto ddl = sql_command_to_cmdtype(SQLCOM_CREATE_TABLE);
  const auto set = sql_command_to_cmdtype(SQLCOM_SET_OPTION);

  EXPECT_TRUE(query_selected(0, sel));        // '' = everything
  EXPECT_FALSE(query_selected(EV_CONNECT, sel));
  EXPECT_TRUE(query_selected(EV_QUERY_ALL, set));
  EXPECT_TRUE(query_selected(EV_QUERY_DDL, ddl));
  EXPECT_FALSE(query_selected(EV_QUERY_DDL, sel));
  EXPECT_FALSE(query_selected(EV_QUERY_DDL, set));
  EXPECT_TRUE(query_selected(EV_QUERY_DML, sel));
  EXPECT_FALSE(query_selected(EV_QUERY_DML_NO_SELECT, sel));
  EXPECT_TRUE(query_selected(EV_QUERY_DML_NO_SELECT, ins));
  EXPECT_TRUE(query_selected(EV_QUERY_DML_SELECT, sel));
  EXPECT_FALSE(query_selected(EV_QUERY_DML_SELECT, ins));
  EXPECT_FALSE(query_selected(EV_QUERY_DML_SELECT, ddl));
  EXPECT_FALSE(query_selected(EV_QUERY_DML_SELECT, set));

  // QUERY_SYNTAX_ERROR: selected by error code, not by statement group
  EXPECT_FALSE(query_selected(EV_QUERY_SYNTAX_ERROR, set));
  EXPECT_FALSE(query_selected(EV_QUERY_SYNTAX_ERROR, sel));
  EXPECT_TRUE(syntax_error_selected(EV_QUERY_SYNTAX_ERROR, 1064));
  EXPECT_TRUE(syntax_error_selected(EV_QUERY_SYNTAX_ERROR, 1149));
  EXPECT_TRUE(syntax_error_selected(EV_QUERY_SYNTAX_ERROR | EV_QUERY_DML_SELECT, 1064));
  EXPECT_FALSE(syntax_error_selected(EV_QUERY_SYNTAX_ERROR, 0));
  EXPECT_FALSE(syntax_error_selected(EV_QUERY_SYNTAX_ERROR, 1146));
  EXPECT_FALSE(syntax_error_selected(EV_QUERY_DML_SELECT, 1064));
  EXPECT_FALSE(syntax_error_selected(EV_QUERY_ALL, 1064));
  EXPECT_FALSE(syntax_error_selected(0, 1064));
  EXPECT_TRUE(query_class_enabled(EV_QUERY_SYNTAX_ERROR));
  EXPECT_FALSE(connect_enabled(EV_QUERY_SYNTAX_ERROR));
  EXPECT_FALSE(connect_enabled(EV_QUERY_DML_SELECT));
  EXPECT_TRUE(query_class_enabled(EV_QUERY_DML_SELECT));

  EXPECT_TRUE(connect_enabled(0));
  EXPECT_TRUE(connect_enabled(EV_CONNECT | EV_QUERY_DDL));
  EXPECT_FALSE(connect_enabled(EV_QUERY_ALL));
  EXPECT_TRUE(is_dml_cmdtype(sel));
  EXPECT_FALSE(is_dml_cmdtype(ddl));
}

static void test_users() {
  UserList l(" app, batch ,  ,admin user2,last");
  EXPECT_EQ(l.size(), (size_t)4);
  EXPECT_TRUE(l.contains("app"));
  EXPECT_TRUE(l.contains("batch"));
  EXPECT_TRUE(l.contains("admin"));  // "admin user2" -> token stops at space
  EXPECT_TRUE(l.contains("last"));
  EXPECT_FALSE(l.contains("App"));   // case sensitive

  UserList none;
  UserList incl("app");
  UserList excl("rdsadmin,monitor");
  EXPECT_TRUE(user_selected(none, none, "x", ""));
  EXPECT_TRUE(user_selected(incl, excl, "app", ""));
  EXPECT_FALSE(user_selected(incl, excl, "other", ""));
  EXPECT_TRUE(user_selected(none, excl, "other", ""));
  EXPECT_FALSE(user_selected(none, excl, "monitor", ""));
  EXPECT_FALSE(user_selected(none, excl, "other", "monitor"));

  EXPECT_EQ(user_from_general_user("root[root] @ localhost []"),
            std::string_view("root"));
  EXPECT_EQ(user_from_general_user("app[app] @  [10.0.0.5]"),
            std::string_view("app"));
  EXPECT_EQ(user_from_general_user("garbage"), std::string_view());
}

static void test_lines() {
  std::string out;
  format_connection_line(out, 0, "db1", "app", "", "10.0.0.5", 42, "CONNECT",
                         "shop", 0);
  EXPECT_EQ(out, std::string("19700101 00:00:00,db1,app,10.0.0.5,42,0,CONNECT,"
                             "shop,,0\n"));
  out.clear();
  format_connection_line(out, 0, "db1", "bad", "", "10.0.0.9", 43,
                         "FAILED_CONNECT", "", 1045);
  EXPECT_EQ(out, std::string("19700101 00:00:00,db1,bad,10.0.0.9,43,0,"
                             "FAILED_CONNECT,,,1045\n"));
  out.clear();
  format_query_line(out, 0, "db1", "app", "localhost", "127.0.0.1", 42, 7,
                    "shop", SQLCOM_UPDATE,
                    "UPDATE orders SET status='PAID' WHERE id=7", 1024, 0);
  EXPECT_EQ(out, std::string("19700101 00:00:00,db1,app,localhost,42,7,QUERY,"
                             "shop,'UPDATE orders SET status=\\'PAID\\' WHERE "
                             "id=7',0\n"));
}

/* ---------------- writer ---------------- */

static std::string read_file(const std::string &p) {
  std::ifstream f(p);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}

static bool exists(const std::string &p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0;
}

static size_t lines_in(const std::string &s) {
  size_t n = 0;
  for (char c : s) n += c == '\n';
  return n;
}

static void test_writer_rotation(WriteStrategy strategy) {
  char tmpl[] = "/tmp/sa_test_XXXXXX";
  std::string dir = mkdtemp(tmpl);

  WriterConfig cfg;
  cfg.path = resolve_log_path(dir);  // directory -> dir/server_audit.log
  EXPECT_EQ(cfg.path, dir + "/server_audit.log");
  cfg.rotate_size = 100;
  cfg.rotations = 3;
  cfg.strategy = strategy;

  LogWriter w;
  std::string err;
  EXPECT_TRUE(w.start(cfg, &err));
  std::string line(29, 'x');
  line.push_back('\n');  // 30 bytes
  for (int i = 0; i < 20; ++i) w.write(line, false);
  w.stop();

  // 20 lines * 30 bytes; a file is rotated once it reached 100 bytes, i.e.
  // after 4 lines (120 bytes). 20 lines -> 5 files, only 1 + 3 are kept.
  EXPECT_TRUE(exists(cfg.path));
  EXPECT_TRUE(exists(cfg.path + ".1"));
  EXPECT_TRUE(exists(cfg.path + ".2"));
  EXPECT_TRUE(exists(cfg.path + ".3"));
  EXPECT_FALSE(exists(cfg.path + ".4"));
  EXPECT_EQ(lines_in(read_file(cfg.path + ".1")), (size_t)4);
  EXPECT_EQ(w.events_written(), (uint64_t)20);
  EXPECT_EQ(w.events_lost(), (uint64_t)0);
  EXPECT_FALSE(w.running());

  // file permissions
  struct stat st;
  stat(cfg.path.c_str(), &st);
  EXPECT_EQ((unsigned)(st.st_mode & 0777), 0640u);

  system(("rm -rf " + dir).c_str());
}

static void test_writer_rotate_now_and_reopen() {
  char tmpl[] = "/tmp/sa_test_XXXXXX";
  std::string dir = mkdtemp(tmpl);
  WriterConfig cfg;
  cfg.path = dir + "/a.log";
  cfg.rotations = 12;  // 2 digit suffix like MariaDB: a.log.01
  LogWriter w;
  std::string err;
  EXPECT_TRUE(w.start(cfg, &err));
  w.write("one\n", false);
  w.rotate_now();
  w.write("two\n", false);
  EXPECT_TRUE(w.reopen(dir + "/b.log", &err));
  w.write("three\n", false);
  EXPECT_FALSE(w.reopen("/nonexistent/dir/x.log", &err));  // keeps b.log
  w.write("four\n", false);
  w.stop();

  EXPECT_EQ(read_file(dir + "/a.log.01"), std::string("one\n"));
  EXPECT_EQ(read_file(dir + "/a.log"), std::string("two\n"));
  EXPECT_EQ(read_file(dir + "/b.log"), std::string("three\nfour\n"));
  system(("rm -rf " + dir).c_str());
}

// Lines reach the file within kFlushInterval without stop(), and a full
// buffer (ASYNC_NOLOSS, tiny buffer, many threads) loses nothing.
static void test_writer_flush_and_concurrency() {
  char tmpl[] = "/tmp/sa_test_XXXXXX";
  std::string dir = mkdtemp(tmpl);
  WriterConfig cfg;
  cfg.path = dir + "/f.log";
  cfg.rotations = 0;
  LogWriter w;
  std::string err;
  EXPECT_TRUE(w.start(cfg, &err));
  w.write("timed\n", false);
  usleep(200 * 1000);  // >> kFlushInterval
  EXPECT_EQ(read_file(cfg.path), std::string("timed\n"));
  w.stop();

  cfg.path = dir + "/c.log";
  cfg.buffer_size = 4096;
  cfg.strategy = WriteStrategy::ASYNC_NOLOSS;
  const uint64_t written0 = w.events_written();  // counters are cumulative
  EXPECT_TRUE(w.start(cfg, &err));
  const int kThreads = 8, kLines = 20000;
  std::vector<std::thread> ts;
  for (int t = 0; t < kThreads; ++t)
    ts.emplace_back([&w, t] {
      std::string l = "thread " + std::to_string(t) + " line\n";
      for (int i = 0; i < kLines; ++i) w.write(l, true);
    });
  for (auto &t : ts) t.join();
  w.stop();
  EXPECT_EQ(lines_in(read_file(cfg.path)), (size_t)(kThreads * kLines));
  EXPECT_EQ(w.events_written() - written0, (uint64_t)(kThreads * kLines));
  EXPECT_EQ(w.events_lost(), (uint64_t)0);
  system(("rm -rf " + dir).c_str());
}

static void test_writer_unwritable() {
  WriterConfig cfg;
  cfg.path = "/nonexistent/dir/server_audit.log";
  LogWriter w;
  std::string err;
  EXPECT_FALSE(w.start(cfg, &err));
  EXPECT_FALSE(err.empty());
  EXPECT_FALSE(w.write("x\n", false));  // not running
}

static int g_reports[3];
static std::string g_last_report;
static void count_report(int level, const char *msg) {
  ++g_reports[level];
  g_last_report = msg;
}

/* /dev/full fails every write with ENOSPC, like a full disk. */
static void test_writer_disk_full(WriteStrategy strategy) {
  WriterConfig cfg;
  cfg.path = "/dev/full";
  cfg.strategy = strategy;
  cfg.rotations = 0;
  LogWriter w;
  memset(g_reports, 0, sizeof(g_reports));
  w.set_error_reporter(count_report);
  std::string err;
  EXPECT_TRUE(w.start(cfg, &err));
  const uint64_t lost0 = w.events_lost();
  for (int i = 0; i < 50; i++) {
    w.write("a\nb\n", false);
    w.write("c\n", true);
  }
  w.rotate_now();  // rotations = 0: only drains the buffer
  EXPECT_EQ(w.events_lost() - lost0, uint64_t{150});
  EXPECT_TRUE(w.writes_failed() >= 1);
  EXPECT_TRUE(w.last_error().find("No space left") != std::string::npos);
  EXPECT_EQ(g_reports[2], 1);  // one error message, not one per write
  EXPECT_FALSE(w.active());

  // space is back: logging resumes, the error is cleared and reported once
  const std::string path = "/tmp/sa_unit_full.log";
  unlink(path.c_str());
  EXPECT_TRUE(w.reopen(path, &err));
  w.write("d\n", false);
  w.stop();
  EXPECT_EQ(read_file(path), std::string("d\n"));
  EXPECT_TRUE(w.last_error().empty());
  EXPECT_EQ(g_reports[1], 1);
  EXPECT_TRUE(g_last_report.find("150 events were lost") != std::string::npos);
  unlink(path.c_str());
}

/* A write that fails part way (RLIMIT_FSIZE makes write() stop at the limit
   and then fail with EFBIG) leaves no partial line, also when the file was
   truncated behind the writer's back (logrotate copytruncate). */
static void test_writer_partial_write() {
  const std::string path = "/tmp/sa_unit_partial.log";
  unlink(path.c_str());
  WriterConfig cfg;
  cfg.path = path;
  cfg.strategy = WriteStrategy::SYNC;
  cfg.rotations = 0;
  LogWriter w;
  std::string err;
  EXPECT_TRUE(w.start(cfg, &err));
  EXPECT_TRUE(w.write("line-1\n", false));

  signal(SIGXFSZ, SIG_IGN);
  struct rlimit old_limit, limit;
  getrlimit(RLIMIT_FSIZE, &old_limit);
  limit = old_limit;
  limit.rlim_cur = 20;  // 7 bytes used: room for 13 more
  setrlimit(RLIMIT_FSIZE, &limit);
  const uint64_t lost0 = w.events_lost();
  w.write("line-2-is-too-long\nline-3\n", false);
  EXPECT_EQ(read_file(path), std::string("line-1\n"));
  EXPECT_EQ(w.events_lost() - lost0, uint64_t{2});

  // copytruncate: the file is emptied, the writer's size is now stale
  EXPECT_EQ(truncate(path.c_str(), 0), 0);
  w.write("0123456789-0123456789-too-long\n", false);  // fails part way
  EXPECT_EQ(read_file(path), std::string(""));       // no NUL padding

  setrlimit(RLIMIT_FSIZE, &old_limit);
  EXPECT_TRUE(w.write("line-4\n", false));
  w.stop();
  EXPECT_EQ(read_file(path), std::string("line-4\n"));
  unlink(path.c_str());
}

/* An almost full disk alternates between failing and working writes: the
   error log must not get a message pair per alternation. */
static void test_writer_disk_flapping() {
  WriterConfig cfg;
  cfg.path = "/dev/full";
  cfg.strategy = WriteStrategy::SYNC;
  cfg.rotations = 0;
  LogWriter w;
  memset(g_reports, 0, sizeof(g_reports));
  w.set_error_reporter(count_report);
  std::string err;
  const std::string path = "/tmp/sa_unit_flap.log";
  unlink(path.c_str());
  EXPECT_TRUE(w.start(cfg, &err));
  for (int i = 0; i < 20; i++) {
    w.reopen("/dev/full", &err);
    w.write("x\n", false);  // fails
    w.reopen(path, &err);
    w.write("y\n", false);  // works
  }
  w.stop();
  EXPECT_EQ(g_reports[2], 1);  // first failure only
  EXPECT_EQ(g_reports[1], 1);  // recovery after the reported failure
  EXPECT_TRUE(w.last_error().empty());
  unlink(path.c_str());
}

int main() {
  setenv("TZ", "UTC", 1);
  tzset();
  test_escape();
  test_query_object();
  test_classification();
  test_users();
  test_lines();
  test_writer_rotation(WriteStrategy::ASYNC);
  test_writer_rotation(WriteStrategy::SYNC);
  test_writer_rotate_now_and_reopen();
  test_writer_flush_and_concurrency();
  test_writer_unwritable();
  test_writer_disk_full(WriteStrategy::ASYNC);
  test_writer_disk_full(WriteStrategy::SYNC);
  test_writer_disk_flapping();
  test_writer_partial_write();
  printf("%d passed, %d failed\n", g_passed, g_failed);
  return g_failed ? 1 : 0;
}

/* Copyright (c) 2026, server_audit for MySQL Community 8.4 authors.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   server_audit: audit plugin for MySQL Community Server 8.4.
   Log format and system variables are compatible with the MariaDB
   server_audit plugin as used by the AWS RDS for MySQL
   MARIADB_AUDIT_PLUGIN option. This is an independent implementation on
   top of the MySQL audit plugin API. */

#include <mysql/plugin.h>
#include <mysql/plugin_audit.h>
#include <mysql/service_my_plugin_log.h>
#include <mysql/service_plugin_registry.h>
#include <mysql/components/services/mysql_string.h>
#include <mysql/components/services/mysql_thd_attributes.h>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

#include "audit_format.h"
#include "audit_log_writer.h"
#include "typelib.h"

#define SERVER_AUDIT_VERSION 0x0007
#define SERVER_AUDIT_VERSION_STR "0.7.0"

using server_audit::LogWriter;
using server_audit::UserList;
using server_audit::WriterConfig;
using server_audit::WriteStrategy;

namespace {

MYSQL_PLUGIN g_plugin = nullptr;
LogWriter g_writer;

char g_servhost[256];
size_t g_servhost_len = 0;

std::atomic<bool> g_logging{false};
std::atomic<unsigned long long> g_events{server_audit::EV_CONNECT};
std::atomic<unsigned> g_query_log_limit{1024};
std::atomic<unsigned long long> g_query_counter{0};

struct UserFilters {
  UserList incl;
  UserList excl;
};
/*
  Current user filters, read on every event without a lock. nullptr means
  "no filter". Replaced versions are kept until the plugin is unloaded, so a
  session that still reads an old version never sees freed memory; filters
  change only through SET GLOBAL, so the list stays short.
  (std::atomic_load on a shared_ptr takes a global lock in libstdc++, which
  made the filter check a contention point under load.)
*/
std::atomic<const UserFilters *> g_filters{nullptr};
std::mutex g_filters_mutex;
std::vector<std::unique_ptr<const UserFilters>> g_filters_versions;

/* Component services used to read the current database of a session. */
SERVICE_TYPE(registry) *g_registry = nullptr;
SERVICE_TYPE(mysql_thd_attributes) *g_thd_attr = nullptr;
SERVICE_TYPE(mysql_string_converter) *g_str_conv = nullptr;
SERVICE_TYPE(mysql_string_factory) *g_str_factory = nullptr;

/* ------------------------------------------------------------------ */
/* System variables                                                    */
/* ------------------------------------------------------------------ */

const char *event_names[] = {"CONNECT",   "QUERY",     "TABLE",
                             "QUERY_DDL", "QUERY_DML", "QUERY_DCL",
                             "QUERY_DML_NO_SELECT", "QUERY_DML_SELECT",
                             "QUERY_SYNTAX_ERROR", nullptr};
TYPELIB events_typelib = {std::size(event_names) - 1, "", event_names,
                          nullptr};

const char *output_type_names[] = {"file", nullptr};
TYPELIB output_typelib = {std::size(output_type_names) - 1, "",
                          output_type_names, nullptr};

const char *strategy_names[] = {"ASYNC", "ASYNC_NOLOSS", "PERFORMANCE", "SYNC",
                                nullptr};
TYPELIB strategy_typelib = {std::size(strategy_names) - 1, "",
                            strategy_names, nullptr};

bool sv_logging = true;
ulonglong sv_events = server_audit::EV_CONNECT;
char *sv_incl_users = nullptr;
char *sv_excl_users = nullptr;
char *sv_file_path = nullptr;
ulonglong sv_file_rotate_size = 1000000;
uint sv_file_rotations = 9;
bool sv_file_rotate_now = false;
uint sv_query_log_limit = 1024;
ulong sv_output_type = 0;
ulong sv_write_strategy = 0;
ulong sv_buffer_size = 8 * 1024 * 1024;
char *sv_file_mode = nullptr;

/* Storage for string variables changed with SET GLOBAL. */
char incl_users_buf[1024];
char excl_users_buf[1024];
char file_path_buf[1024];

void report(int level, const char *msg) {
  plugin_log_level l = level >= 2   ? MY_ERROR_LEVEL
                       : level == 1 ? MY_WARNING_LEVEL
                                    : MY_INFORMATION_LEVEL;
  my_plugin_log_message(&g_plugin, l, "%s", msg);
}

void rebuild_filters() {
  auto f = std::make_unique<UserFilters>();
  if (sv_incl_users) f->incl.parse(sv_incl_users);
  if (sv_excl_users) f->excl.parse(sv_excl_users);
  std::lock_guard<std::mutex> lk(g_filters_mutex);
  if (f->incl.empty() && f->excl.empty()) {
    g_filters.store(nullptr, std::memory_order_release);
    return;
  }
  g_filters.store(f.get(), std::memory_order_release);
  g_filters_versions.push_back(std::move(f));
}

void free_filters() {
  std::lock_guard<std::mutex> lk(g_filters_mutex);
  g_filters.store(nullptr, std::memory_order_release);
  g_filters_versions.clear();
}

bool user_passes(std::string_view user, std::string_view proxy) {
  const UserFilters *f = g_filters.load(std::memory_order_acquire);
  return f == nullptr ||
         server_audit::user_selected(f->incl, f->excl, user, proxy);
}

WriterConfig make_writer_config() {
  WriterConfig cfg;
  cfg.path = server_audit::resolve_log_path(sv_file_path ? sv_file_path : "");
  cfg.rotate_size = sv_file_rotate_size;
  cfg.rotations = sv_file_rotations;
  cfg.buffer_size = sv_buffer_size;
  cfg.strategy = static_cast<WriteStrategy>(sv_write_strategy);
  cfg.file_mode = sv_file_mode
                      ? static_cast<unsigned>(strtoul(sv_file_mode, nullptr, 8))
                      : 0640;
  if (cfg.file_mode == 0 || cfg.file_mode > 0777) cfg.file_mode = 0640;
  return cfg;
}

bool start_logging() {
  std::string err;
  WriterConfig cfg = make_writer_config();
  if (!g_writer.start(cfg, &err)) {
    report(2, err.c_str());
    g_logging = false;
    return false;
  }
  std::string msg = "logging started to the file " + cfg.path;
  report(0, msg.c_str());
  g_logging = true;
  return true;
}

void stop_logging() {
  g_logging = false;
  g_writer.stop();
}

void copy_str_var(void *var_ptr, const void *save, char *buf, size_t buf_size) {
  const char *val = *static_cast<const char *const *>(save);
  if (!val) val = "";
  strncpy(buf, val, buf_size - 1);
  buf[buf_size - 1] = 0;
  *static_cast<char **>(var_ptr) = buf;
}

void update_logging(MYSQL_THD, SYS_VAR *, void *var_ptr, const void *save) {
  bool on = *static_cast<const bool *>(save);
  *static_cast<bool *>(var_ptr) = on;
  if (on && !g_writer.running())
    start_logging();
  else if (!on && g_writer.running()) {
    report(0, "logging was stopped.");
    stop_logging();
  }
  if (on && g_writer.running()) g_logging = true;
  /* start_logging() may fail: reflect the real state in the variable. */
  *static_cast<bool *>(var_ptr) = g_logging.load();
}

void update_events(MYSQL_THD, SYS_VAR *, void *var_ptr, const void *save) {
  ulonglong v = *static_cast<const ulonglong *>(save);
  *static_cast<ulonglong *>(var_ptr) = v;
  g_events = v;
}

void update_incl_users(MYSQL_THD, SYS_VAR *, void *var_ptr, const void *save) {
  copy_str_var(var_ptr, save, incl_users_buf, sizeof(incl_users_buf));
  rebuild_filters();
}

void update_excl_users(MYSQL_THD, SYS_VAR *, void *var_ptr, const void *save) {
  copy_str_var(var_ptr, save, excl_users_buf, sizeof(excl_users_buf));
  rebuild_filters();
}

void update_file_path(MYSQL_THD, SYS_VAR *, void *var_ptr, const void *save) {
  const char *val = *static_cast<const char *const *>(save);
  std::string path = server_audit::resolve_log_path(val ? val : "");
  if (g_writer.running()) {
    std::string err;
    if (!g_writer.reopen(path, &err)) {
      report(2, err.c_str());
      return; /* keep the old value */
    }
    std::string msg = "logging started to the file " + path;
    report(0, msg.c_str());
  }
  copy_str_var(var_ptr, save, file_path_buf, sizeof(file_path_buf));
}

void update_file_rotate_size(MYSQL_THD, SYS_VAR *, void *var_ptr,
                             const void *save) {
  *static_cast<ulonglong *>(var_ptr) = *static_cast<const ulonglong *>(save);
  g_writer.set_rotation(sv_file_rotate_size, sv_file_rotations);
}

void update_file_rotations(MYSQL_THD, SYS_VAR *, void *var_ptr,
                           const void *save) {
  *static_cast<uint *>(var_ptr) = *static_cast<const uint *>(save);
  g_writer.set_rotation(sv_file_rotate_size, sv_file_rotations);
}

void update_file_rotate_now(MYSQL_THD, SYS_VAR *, void *, const void *save) {
  if (*static_cast<const bool *>(save) && g_writer.running()) {
    report(0, "log rotation requested.");
    g_writer.rotate_now();
  }
  /* the variable itself always reads OFF */
}

void update_query_log_limit(MYSQL_THD, SYS_VAR *, void *var_ptr,
                            const void *save) {
  uint v = *static_cast<const uint *>(save);
  *static_cast<uint *>(var_ptr) = v;
  g_query_log_limit = v;
}

MYSQL_SYSVAR_BOOL(logging, sv_logging, PLUGIN_VAR_OPCMDARG,
                  "Turn on/off the logging.", nullptr, update_logging, true);

MYSQL_SYSVAR_SET(events, sv_events, PLUGIN_VAR_RQCMDARG,
                 "Specifies the set of events to monitor. Can be CONNECT, "
                 "QUERY, QUERY_DDL, QUERY_DML, QUERY_DML_NO_SELECT, "
                 "QUERY_DML_SELECT, QUERY_DCL, QUERY_SYNTAX_ERROR. Empty "
                 "means all events. TABLE is accepted for "
                 "compatibility but not implemented.",
                 nullptr, update_events, server_audit::EV_CONNECT,
                 &events_typelib);

MYSQL_SYSVAR_STR(incl_users, sv_incl_users, PLUGIN_VAR_RQCMDARG,
                 "Comma separated list of users to monitor.", nullptr,
                 update_incl_users, "");

MYSQL_SYSVAR_STR(excl_users, sv_excl_users, PLUGIN_VAR_RQCMDARG,
                 "Comma separated list of users to exclude from auditing.",
                 nullptr, update_excl_users, "");

MYSQL_SYSVAR_STR(file_path, sv_file_path, PLUGIN_VAR_RQCMDARG,
                 "Path to the log file.", nullptr, update_file_path,
                 "server_audit.log");

MYSQL_SYSVAR_ULONGLONG(file_rotate_size, sv_file_rotate_size,
                       PLUGIN_VAR_RQCMDARG,
                       "Maximum size of the log to start the rotation.",
                       nullptr, update_file_rotate_size, 1000000, 100,
                       0x7FFFFFFFFFFFFFFFULL, 1);

MYSQL_SYSVAR_UINT(file_rotations, sv_file_rotations, PLUGIN_VAR_RQCMDARG,
                  "Number of rotations before log is removed.", nullptr,
                  update_file_rotations, 9, 0, 999, 1);

MYSQL_SYSVAR_BOOL(file_rotate_now, sv_file_rotate_now, PLUGIN_VAR_OPCMDARG,
                  "Force log rotation now.", nullptr, update_file_rotate_now,
                  false);

MYSQL_SYSVAR_UINT(query_log_limit, sv_query_log_limit, PLUGIN_VAR_OPCMDARG,
                  "Limit on the length of the query string in a record.",
                  nullptr, update_query_log_limit, 1024, 0, 0x7FFFFFFF, 1);

MYSQL_SYSVAR_ENUM(output_type, sv_output_type, PLUGIN_VAR_RQCMDARG,
                  "Desired output type. Possible values - 'file'", nullptr,
                  nullptr, 0, &output_typelib);

MYSQL_SYSVAR_ENUM(write_strategy, sv_write_strategy,
                  PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                  "ASYNC (default): buffered, DML events are dropped when the "
                  "buffer is full and other events wait. ASYNC_NOLOSS: "
                  "buffered, all events wait. PERFORMANCE: buffered, all "
                  "events are dropped when the buffer is full. SYNC: no "
                  "buffer.",
                  nullptr, nullptr, 0, &strategy_typelib);

MYSQL_SYSVAR_ULONG(buffer_size, sv_buffer_size,
                   PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                   "Size of the in-memory audit buffer in bytes.", nullptr,
                   nullptr, 8 * 1024 * 1024, 65536, 1024UL * 1024 * 1024, 4096);

MYSQL_SYSVAR_STR(file_mode, sv_file_mode,
                 PLUGIN_VAR_RQCMDARG | PLUGIN_VAR_READONLY,
                 "Permission bits (octal) of the audit log files.", nullptr,
                 nullptr, "0640");

SYS_VAR *system_variables[] = {
    MYSQL_SYSVAR(incl_users),     MYSQL_SYSVAR(excl_users),
    MYSQL_SYSVAR(events),         MYSQL_SYSVAR(output_type),
    MYSQL_SYSVAR(file_path),      MYSQL_SYSVAR(file_rotate_size),
    MYSQL_SYSVAR(file_rotations), MYSQL_SYSVAR(file_rotate_now),
    MYSQL_SYSVAR(logging),        MYSQL_SYSVAR(query_log_limit),
    MYSQL_SYSVAR(write_strategy), MYSQL_SYSVAR(buffer_size),
    MYSQL_SYSVAR(file_mode),      nullptr};

/* ------------------------------------------------------------------ */
/* Status variables                                                    */
/* ------------------------------------------------------------------ */

int show_active(MYSQL_THD, SHOW_VAR *var, char *buf) {
  var->type = SHOW_BOOL;
  var->value = buf;
  *reinterpret_cast<bool *>(buf) = g_logging.load() && g_writer.active();
  return 0;
}

int show_string(SHOW_VAR *var, char *buf, const std::string &s) {
  var->type = SHOW_CHAR;
  var->value = buf;
  size_t n = std::min(s.size(), static_cast<size_t>(SHOW_VAR_FUNC_BUFF_SIZE));
  memcpy(buf, s.data(), n);
  buf[n] = 0;
  return 0;
}

int show_current_log(MYSQL_THD, SHOW_VAR *var, char *buf) {
  return show_string(var, buf, g_writer.current_path());
}

int show_last_error(MYSQL_THD, SHOW_VAR *var, char *buf) {
  return show_string(var, buf, g_writer.last_error());
}

int show_counter(SHOW_VAR *var, char *buf, uint64_t v) {
  var->type = SHOW_LONGLONG;
  var->value = buf;
  *reinterpret_cast<long long *>(buf) = static_cast<long long>(v);
  return 0;
}

int show_writes_failed(MYSQL_THD, SHOW_VAR *var, char *buf) {
  return show_counter(var, buf, g_writer.writes_failed());
}
int show_events_written(MYSQL_THD, SHOW_VAR *var, char *buf) {
  return show_counter(var, buf, g_writer.events_written());
}
int show_events_lost(MYSQL_THD, SHOW_VAR *var, char *buf) {
  return show_counter(var, buf, g_writer.events_lost());
}

SHOW_VAR status_variables[] = {
    {"Server_audit_active", reinterpret_cast<char *>(&show_active), SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {"Server_audit_current_log", reinterpret_cast<char *>(&show_current_log),
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Server_audit_last_error", reinterpret_cast<char *>(&show_last_error),
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {"Server_audit_writes_failed",
     reinterpret_cast<char *>(&show_writes_failed), SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {"Server_audit_events_written",
     reinterpret_cast<char *>(&show_events_written), SHOW_FUNC,
     SHOW_SCOPE_GLOBAL},
    {"Server_audit_events_lost", reinterpret_cast<char *>(&show_events_lost),
     SHOW_FUNC, SHOW_SCOPE_GLOBAL},
    {nullptr, nullptr, SHOW_UNDEF, SHOW_SCOPE_UNDEF}};

/* ------------------------------------------------------------------ */
/* Event handling                                                      */
/* ------------------------------------------------------------------ */

inline std::string_view sv(const MYSQL_LEX_CSTRING &s) {
  return (s.str && s.length) ? std::string_view(s.str, s.length)
                             : std::string_view();
}

/* Current database of the session, through the thd attributes service. */
size_t current_db(MYSQL_THD thd, char *buf, size_t buf_size) {
  buf[0] = 0;
  if (!g_thd_attr || !g_str_conv || !g_str_factory) return 0;
  my_h_string s = nullptr;
  if (g_thd_attr->get(thd, "schema", &s) || s == nullptr) return 0;
  size_t len = 0;
  if (!g_str_conv->convert_to_buffer(s, buf, buf_size, "utf8mb4"))
    len = strnlen(buf, buf_size - 1);
  buf[len] = 0;
  g_str_factory->destroy(s);
  return len;
}

bool is_logged_command(const mysql_event_general *e) {
  std::string_view cmd = sv(e->general_command);
  return cmd == "Query" || cmd == "Execute" ||
         (e->general_error_code != 0 && cmd == "Prepare");
}

std::string &line_buffer() {
  thread_local std::string buf;
  buf.clear();
  return buf;
}

void handle_connection(const mysql_event_connection *e,
                       unsigned long long events) {
  if (!server_audit::connect_enabled(events)) return;

  const char *op;
  switch (e->event_subclass) {
    case MYSQL_AUDIT_CONNECTION_CONNECT:
      op = e->status ? "FAILED_CONNECT" : "CONNECT";
      break;
    case MYSQL_AUDIT_CONNECTION_DISCONNECT:
      op = "DISCONNECT";
      break;
    case MYSQL_AUDIT_CONNECTION_CHANGE_USER:
      op = "CHANGEUSER";
      break;
    default:
      return;
  }

  std::string_view user = sv(e->user);
  std::string_view proxy = sv(e->proxy_user).empty() ? std::string_view()
                                                      : sv(e->priv_user);
  if (!user_passes(user, proxy)) return;

  std::string &line = line_buffer();
  server_audit::format_connection_line(
      line, time(nullptr), std::string_view(g_servhost, g_servhost_len), user,
      sv(e->host), sv(e->ip), e->connection_id, op, sv(e->database),
      e->status);
  g_writer.write(line, false);
}

/*
  Statement text of the last error raised in this thread.

  For COM_STMT_PREPARE the STATUS event carries no usable statement: the
  query is empty (or, for statements with passwords, only the rewritten text)
  and thd_sql_command() describes the session, not the prepared statement.
  The ERROR event raised while preparing still carries both, so they are
  kept here until the STATUS event of the same command. Only errors pay for
  this. Community Server runs each connection in its own thread, so a command
  never moves to another thread between its ERROR and STATUS events.
*/
struct ErrorStash {
  std::string query;
  int sql_command = 0;
  unsigned long thread_id = 0;
  bool set = false;
};

ErrorStash &error_stash() {
  thread_local ErrorStash stash;
  return stash;
}

void handle_general_error(MYSQL_THD thd, const mysql_event_general *e) {
  std::string_view query = sv(e->general_query);
  if (query.empty()) return;
  ErrorStash &stash = error_stash();
  stash.query.assign(query.data(), query.size());
  stash.sql_command = thd_sql_command(thd);
  stash.thread_id = e->general_thread_id;
  stash.set = true;
}

void handle_general(MYSQL_THD thd, const mysql_event_general *e,
                    unsigned long long events) {
  if (e->event_subclass == MYSQL_AUDIT_GENERAL_ERROR) {
    if (server_audit::query_class_enabled(events)) handle_general_error(thd, e);
    return;
  }
  if (e->event_subclass != MYSQL_AUDIT_GENERAL_STATUS) return;

  /* Take the stashed error text (if any) and reset it for the next command. */
  ErrorStash &stash = error_stash();
  const bool have_stash = stash.set;
  stash.set = false;

  if (!server_audit::query_class_enabled(events)) return;
  if (!is_logged_command(e)) return;

  std::string_view query;
  int sql_command;
  if (e->general_error_code != 0 && sv(e->general_command) == "Prepare") {
    /*
      Failed COM_STMT_PREPARE: use the text and command seen by the ERROR
      event. At STATUS time the session's own statement is restored, so
      thd_sql_command() no longer describes the prepared statement (and the
      query is either empty or the server's rewritten text).
    */
    if (!have_stash || stash.thread_id != e->general_thread_id) return;
    query = stash.query;
    sql_command = stash.sql_command;
  } else {
    query = sv(e->general_query);
    if (query.empty()) return;
    sql_command = thd_sql_command(thd);
  }

  const unsigned long long cmdtype =
      server_audit::sql_command_to_cmdtype(sql_command);
  if (!server_audit::query_selected(events, cmdtype) &&
      !server_audit::syntax_error_selected(events, e->general_error_code))
    return;

  std::string_view user =
      server_audit::user_from_general_user(sv(e->general_user));
  if (!user_passes(user, std::string_view())) return;

  char db[64 * 4 + 1];
  size_t db_len = current_db(thd, db, sizeof(db));

  time_t ts = e->general_time ? static_cast<time_t>(e->general_time)
                              : time(nullptr);
  const unsigned long long query_id = ++g_query_counter;

  std::string &line = line_buffer();
  server_audit::format_query_line(
      line, ts, std::string_view(g_servhost, g_servhost_len), user,
      sv(e->general_host), sv(e->general_ip), e->general_thread_id, query_id,
      std::string_view(db, db_len), sql_command, query,
      g_query_log_limit.load(std::memory_order_relaxed),
      e->general_error_code);
  g_writer.write(line, server_audit::is_dml_cmdtype(cmdtype));
}

int audit_notify(MYSQL_THD thd, mysql_event_class_t event_class,
                 const void *event) {
  if (!g_logging.load(std::memory_order_relaxed)) return 0;
  const unsigned long long events = g_events.load(std::memory_order_relaxed);

  switch (event_class) {
    case MYSQL_AUDIT_CONNECTION_CLASS:
      handle_connection(static_cast<const mysql_event_connection *>(event),
                        events);
      break;
    case MYSQL_AUDIT_GENERAL_CLASS:
      handle_general(thd, static_cast<const mysql_event_general *>(event),
                     events);
      break;
    default:
      break;
  }
  return 0; /* never block the statement */
}

/* ------------------------------------------------------------------ */
/* Init / deinit                                                       */
/* ------------------------------------------------------------------ */

template <typename T>
void acquire_service(const char *name, T **out) {
  my_h_service h = nullptr;
  if (g_registry && !g_registry->acquire(name, &h))
    *out = reinterpret_cast<T *>(h);
}

template <typename T>
void release_service(T **srv) {
  if (g_registry && *srv)
    g_registry->release(reinterpret_cast<my_h_service>(
        const_cast<std::remove_const_t<T> *>(*srv)));
  *srv = nullptr;
}

int server_audit_init(MYSQL_PLUGIN plugin) {
  g_plugin = plugin;

  if (gethostname(g_servhost, sizeof(g_servhost) - 1) != 0)
    strcpy(g_servhost, "unknown");
  g_servhost[sizeof(g_servhost) - 1] = 0;
  g_servhost_len = strlen(g_servhost);

  g_registry = mysql_plugin_registry_acquire();
  acquire_service("mysql_thd_attributes", &g_thd_attr);
  acquire_service("mysql_string_converter", &g_str_conv);
  acquire_service("mysql_string_factory", &g_str_factory);
  if (!g_thd_attr || !g_str_conv || !g_str_factory)
    report(1, "could not acquire thd attribute services; the database "
              "field of QUERY records will be empty.");

  g_events = sv_events;
  g_query_log_limit = sv_query_log_limit;
  rebuild_filters();
  g_writer.set_error_reporter(report);

  std::string msg = std::string("server_audit plugin ") +
                    SERVER_AUDIT_VERSION_STR + " initialized";
  report(0, msg.c_str());

  if (sv_logging) start_logging();
  sv_logging = g_logging.load();
  return 0;
}

int server_audit_deinit(MYSQL_PLUGIN) {
  stop_logging();
  free_filters();
  release_service(&g_thd_attr);
  release_service(&g_str_conv);
  release_service(&g_str_factory);
  if (g_registry) mysql_plugin_registry_release(g_registry);
  g_registry = nullptr;
  report(0, "server_audit plugin stopped.");
  return 0;
}

st_mysql_audit server_audit_descriptor = {
    MYSQL_AUDIT_INTERFACE_VERSION,
    nullptr, /* release_thd */
    audit_notify,
    {
        static_cast<unsigned long>(MYSQL_AUDIT_GENERAL_ERROR |
                                   MYSQL_AUDIT_GENERAL_STATUS), /* GENERAL */
        static_cast<unsigned long>(MYSQL_AUDIT_CONNECTION_CONNECT |
                                   MYSQL_AUDIT_CONNECTION_DISCONNECT |
                                   MYSQL_AUDIT_CONNECTION_CHANGE_USER),
        0, /* PARSE */
        0, /* AUTHORIZATION */
        0, /* TABLE_ACCESS */
        0, /* GLOBAL_VARIABLE */
        0, /* SERVER_STARTUP */
        0, /* SERVER_SHUTDOWN */
        0, /* COMMAND */
        0, /* QUERY */
        0, /* STORED_PROGRAM */
        0, /* AUTHENTICATION */
        0  /* MESSAGE */
    }};

}  // namespace

mysql_declare_plugin(server_audit){
    MYSQL_AUDIT_PLUGIN,
    &server_audit_descriptor,
    "server_audit",
    "server_audit for MySQL Community 8.4",
    "Audit log compatible with MariaDB server_audit / AWS RDS "
    "MARIADB_AUDIT_PLUGIN",
    PLUGIN_LICENSE_GPL,
    server_audit_init,
    nullptr, /* check_uninstall */
    server_audit_deinit,
    SERVER_AUDIT_VERSION,
    status_variables,
    system_variables,
    nullptr,
    0,
} mysql_declare_plugin_end;

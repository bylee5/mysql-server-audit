/* Copyright (c) 2026, server_audit for MySQL Community 8.4 authors.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   Log format, escaping and password masking rules follow the MariaDB
   server_audit plugin (Copyright (C) 2013, 2015, Alexey Botchkov and
   SkySQL Ab; Copyright (c) 2014, MariaDB), which is the plugin used by
   the AWS RDS for MySQL MARIADB_AUDIT_PLUGIN option. */

#ifndef SERVER_AUDIT_AUDIT_FORMAT_H
#define SERVER_AUDIT_AUDIT_FORMAT_H

/*
  Pure formatting / filtering helpers. This file must not depend on
  server internals so that it can be unit tested without mysqld.
*/

#include <ctime>
#include <set>
#include <string>
#include <string_view>

namespace server_audit {

/* Bits of server_audit_events. Values and order match MariaDB. */
enum : unsigned long long {
  EV_CONNECT = 1,
  EV_QUERY_ALL = 2, /* "QUERY": every statement */
  EV_TABLE = 4,     /* not implemented (RDS does not support it either) */
  EV_QUERY_DDL = 8,
  EV_QUERY_DML = 16,
  EV_QUERY_DCL = 32,
  EV_QUERY_DML_NO_SELECT = 64,
  /* Not in MariaDB: SELECT statements only (the complement of
     QUERY_DML_NO_SELECT within QUERY_DML). */
  EV_QUERY_DML_SELECT = 128,
  /* Not in MariaDB: statements that failed with a syntax error, whatever
     their kind. The server may not know the kind of such a statement
     (e.g. "SELEC 1"), so the groups above cannot select it. */
  EV_QUERY_SYNTAX_ERROR = 256,
};
/* Error codes treated as syntax errors: ER_PARSE_ERROR, ER_SYNTAX_ERROR. */
constexpr int ERR_PARSE_ERROR = 1064;
constexpr int ERR_SYNTAX_ERROR = 1149;
/* Any query related bit. */
constexpr unsigned long long EV_QUERY_ANY = EV_QUERY_ALL | EV_QUERY_DDL |
                                            EV_QUERY_DML | EV_QUERY_DCL |
                                            EV_QUERY_DML_NO_SELECT |
                                            EV_QUERY_DML_SELECT |
                                            EV_QUERY_SYNTAX_ERROR;

/*
  Map a SQLCOM_* value to EV_QUERY_* bits.
  Returns EV_QUERY_ALL for statements that are in no specific group
  (SET, SHOW, USE, ...), which are logged only when QUERY is enabled.
*/
unsigned long long sql_command_to_cmdtype(int sql_command);

/* True when the statement is DML (SELECT included). */
inline bool is_dml_cmdtype(unsigned long long cmdtype) {
  return (cmdtype & EV_QUERY_DML) != 0;
}

/* server_audit_events = '' means "log everything", as in MariaDB. */
inline bool connect_enabled(unsigned long long events) {
  return events == 0 || (events & EV_CONNECT);
}
/* QUERY_SYNTAX_ERROR: log a statement that failed with a syntax error. */
inline bool syntax_error_selected(unsigned long long events, int error_code) {
  return (events & EV_QUERY_SYNTAX_ERROR) &&
         (error_code == ERR_PARSE_ERROR || error_code == ERR_SYNTAX_ERROR);
}
inline bool query_class_enabled(unsigned long long events) {
  return events == 0 || (events & EV_QUERY_ANY);
}
/* Whether a statement of the given type passes server_audit_events. */
bool query_selected(unsigned long long events, unsigned long long cmdtype);

/*
  Users list of server_audit_incl_users / server_audit_excl_users.
  Entries are user names (no host part), separated by commas.
  Comparison is case sensitive, like MariaDB.
*/
class UserList {
 public:
  UserList() = default;
  explicit UserList(std::string_view spec) { parse(spec); }
  void parse(std::string_view spec);
  bool empty() const { return names_.empty(); }
  bool contains(std::string_view name) const {
    return names_.find(name) != names_.end();
  }
  size_t size() const { return names_.size(); }

 private:
  std::set<std::string, std::less<>> names_;
};

/*
  incl_users has priority: when it is not empty only the listed users are
  logged. Otherwise users in excl_users are skipped.
  `proxy` is the proxied (privilege) user, may be empty.
*/
bool user_selected(const UserList &incl, const UserList &excl,
                   std::string_view user, std::string_view proxy);

/*
  Extract the login user name from the MySQL general event user string:
    "priv_user[user] @ host [ip]"
  Returns an empty view if the string does not have that shape.
*/
std::string_view user_from_general_user(std::string_view general_user);

/* "YYYYMMDD HH:MM:SS" in local time. Cached per thread per second. */
void append_timestamp(std::string &out, time_t ts);

/*
  Common header:
    timestamp,serverhost,username,host,connectionid,queryid,operation
  When host is empty the IP address is used instead (MariaDB behaviour).
*/
void append_header(std::string &out, time_t ts, std::string_view serverhost,
                   std::string_view user, std::string_view host,
                   std::string_view ip, unsigned long connection_id,
                   unsigned long long query_id, std::string_view operation);

/*
  Escape a query for the object field. Implements the MariaDB rules:
  \b \t \n \f \r ' and \ are backslash-escaped, the result is cut so it
  never exceeds `out_limit` bytes (0 = unlimited) and a backslash pair is
  never split.
*/
void append_escaped(std::string &out, std::string_view str, size_t out_limit);

/*
  Escape like append_escaped and replace every quoted literal that follows a
  credential keyword by "*****" (quotes included):
    <word ending in PASSWORD> [=|(] 'x'   (also ... PASSWORD FOR <user> = 'x')
    IDENTIFIED [WITH <plugin>] BY|AS 'x'
    REPLACE 'x'
  Keywords inside quoted literals / identifiers are ignored.
*/
void append_escaped_mask_credentials(std::string &out, std::string_view str,
                                     size_t out_limit);

/*
  Build the object field content (without the surrounding quotes) for a
  statement:
   - the statement is first cut to `query_log_limit` input bytes
     (0 = unlimited),
   - passwords are masked. MySQL already replaces passwords with "<secret>"
     in the query text given to audit plugins; that token is turned into
     the MariaDB "*****" form. Statements the server does not rewrite go
     through keyword based masking (append_escaped_mask_credentials):
     password statements without "<secret>", stored program bodies
     (CREATE PROCEDURE/FUNCTION/TRIGGER/EVENT, ALTER EVENT) and any
     statement that failed (error_code != 0), e.g. one that did not parse.
*/
void append_query_object(std::string &out, int sql_command,
                         std::string_view query, unsigned query_log_limit,
                         int error_code = 0);

/*
  Full lines (each terminated by '\n').
*/
void format_connection_line(std::string &out, time_t ts,
                            std::string_view serverhost, std::string_view user,
                            std::string_view host, std::string_view ip,
                            unsigned long connection_id,
                            std::string_view operation, std::string_view db,
                            int status);

void format_query_line(std::string &out, time_t ts,
                       std::string_view serverhost, std::string_view user,
                       std::string_view host, std::string_view ip,
                       unsigned long connection_id,
                       unsigned long long query_id, std::string_view db,
                       int sql_command, std::string_view query,
                       unsigned query_log_limit, int error_code);

}  // namespace server_audit

#endif  // SERVER_AUDIT_AUDIT_FORMAT_H

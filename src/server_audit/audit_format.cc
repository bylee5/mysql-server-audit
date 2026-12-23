/* Copyright (c) 2026, server_audit for MySQL Community 8.4 authors.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   Escaping and password masking are ports of the MariaDB server_audit
   plugin (plugin/server_audit/server_audit.c, GPLv2). */

#include "audit_format.h"

#include <strings.h>

#include <cstdio>
#include <cstring>

#include "my_sqlcommand.h"

namespace server_audit {

/* ------------------------------------------------------------------ */
/* Statement classification                                            */
/* ------------------------------------------------------------------ */

/*
  Same groups as MariaDB sql_command_to_cmdtype(), mapped to the MySQL
  SQLCOM_* names. Differences (documented in docs/COMPATIBILITY.md):
   - EVENT DDL is classified as QUERY_DDL.
   - QUERY_DML_SELECT (not in MariaDB) selects SELECT statements only.
   - QUERY_SYNTAX_ERROR (not in MariaDB) is not a statement group: it is
     checked on the error code (syntax_error_selected() in the header).
   - ALTER USER, SET PASSWORD and SET DEFAULT ROLE are classified as
     QUERY_DCL.
   - Commands that only exist in newer servers (MySQL 9.x), detected at
     build time from my_sqlcommand.h (see CMakeLists.txt):
     CREATE/ALTER/DROP LIBRARY -> QUERY_DDL,
     CREATE/DROP MASKING POLICY -> QUERY_DCL.
*/
unsigned long long sql_command_to_cmdtype(int sql_command) {
  switch (sql_command) {
    case SQLCOM_ALTER_DB:
    case SQLCOM_ALTER_FUNCTION:
    case SQLCOM_ALTER_PROCEDURE:
    case SQLCOM_ALTER_TABLE:
    case SQLCOM_ALTER_EVENT:
    case SQLCOM_CREATE_DB:
    case SQLCOM_CREATE_INDEX:
    case SQLCOM_CREATE_PROCEDURE:
    case SQLCOM_CREATE_SPFUNCTION:
    case SQLCOM_CREATE_TABLE:
    case SQLCOM_CREATE_TRIGGER:
    case SQLCOM_CREATE_VIEW:
    case SQLCOM_CREATE_EVENT:
    case SQLCOM_DROP_DB:
    case SQLCOM_DROP_FUNCTION:
    case SQLCOM_DROP_INDEX:
    case SQLCOM_DROP_PROCEDURE:
    case SQLCOM_DROP_TABLE:
    case SQLCOM_DROP_TRIGGER:
    case SQLCOM_DROP_VIEW:
    case SQLCOM_DROP_EVENT:
    case SQLCOM_RENAME_TABLE:
    case SQLCOM_TRUNCATE:
#ifdef SERVER_AUDIT_HAVE_SQLCOM_LIBRARY
    case SQLCOM_CREATE_LIBRARY:
    case SQLCOM_ALTER_LIBRARY:
    case SQLCOM_DROP_LIBRARY:
#endif
      return EV_QUERY_DDL;

    case SQLCOM_DO:
    case SQLCOM_CALL:
    case SQLCOM_LOAD:
    case SQLCOM_DELETE:
    case SQLCOM_DELETE_MULTI:
    case SQLCOM_INSERT:
    case SQLCOM_INSERT_SELECT:
    case SQLCOM_UPDATE:
    case SQLCOM_UPDATE_MULTI:
    case SQLCOM_HA_OPEN:
    case SQLCOM_HA_READ:
    case SQLCOM_HA_CLOSE:
    case SQLCOM_REPLACE:
    case SQLCOM_REPLACE_SELECT:
      return EV_QUERY_DML | EV_QUERY_DML_NO_SELECT;

    case SQLCOM_SELECT:
      return EV_QUERY_DML | EV_QUERY_DML_SELECT;

    case SQLCOM_CREATE_USER:
    case SQLCOM_CREATE_ROLE:
    case SQLCOM_DROP_ROLE:
    case SQLCOM_DROP_USER:
    case SQLCOM_RENAME_USER:
    case SQLCOM_GRANT:
    case SQLCOM_GRANT_ROLE:
    case SQLCOM_REVOKE:
    case SQLCOM_REVOKE_ROLE:
    case SQLCOM_REVOKE_ALL:
    case SQLCOM_ALTER_USER:
    case SQLCOM_SET_PASSWORD:
    case SQLCOM_ALTER_USER_DEFAULT_ROLE:
#ifdef SERVER_AUDIT_HAVE_SQLCOM_MASKING_POLICY
    case SQLCOM_CREATE_MASKING_POLICY:
    case SQLCOM_DROP_MASKING_POLICY:
#endif
      return EV_QUERY_DCL;

    default:
      return EV_QUERY_ALL;
  }
}

/* Port of the filter in MariaDB log_statement_ex(). */
bool query_selected(unsigned long long events, unsigned long long cmdtype) {
  if (events == 0) return true;
  if (!(events & EV_QUERY_ANY)) return false;
  if (events & EV_QUERY_ALL) return true;
  return (events & cmdtype &
          (EV_QUERY_DDL | EV_QUERY_DML | EV_QUERY_DML_NO_SELECT |
           EV_QUERY_DCL | EV_QUERY_DML_SELECT)) != 0;
}

/* ------------------------------------------------------------------ */
/* Users                                                               */
/* ------------------------------------------------------------------ */

/* Same tokenizer as MariaDB getkey_user()/user_coll_fill(). */
void UserList::parse(std::string_view spec) {
  names_.clear();
  size_t i = 0;
  const size_t n = spec.size();
  while (i < n) {
    while (i < n && spec[i] == ' ') ++i;
    if (i >= n) break;
    size_t start = i;
    while (i < n && spec[i] != ' ' && spec[i] != ',') ++i;
    if (i > start) names_.emplace(spec.substr(start, i - start));
    while (i < n && spec[i] != ',') ++i;
    if (i < n) ++i; /* skip ',' */
  }
}

bool user_selected(const UserList &incl, const UserList &excl,
                   std::string_view user, std::string_view proxy) {
  if (!incl.empty())
    return incl.contains(user) || (!proxy.empty() && incl.contains(proxy));
  if (!excl.empty())
    return !excl.contains(user) && (proxy.empty() || !excl.contains(proxy));
  return true;
}

std::string_view user_from_general_user(std::string_view general_user) {
  size_t open = general_user.find('[');
  if (open == std::string_view::npos) return {};
  size_t close = general_user.find(']', open + 1);
  if (close == std::string_view::npos) return {};
  return general_user.substr(open + 1, close - open - 1);
}

/* ------------------------------------------------------------------ */
/* Header                                                              */
/* ------------------------------------------------------------------ */

void append_timestamp(std::string &out, time_t ts) {
  thread_local time_t cached_ts = static_cast<time_t>(-1);
  thread_local char cached[32];
  thread_local size_t cached_len = 0;

  if (ts != cached_ts) {
    struct tm tm_time;
#ifdef _WIN32
    localtime_s(&tm_time, &ts);
#else
    localtime_r(&ts, &tm_time);
#endif
    int n = snprintf(cached, sizeof(cached), "%04d%02d%02d %02d:%02d:%02d",
                     tm_time.tm_year + 1900, tm_time.tm_mon + 1,
                     tm_time.tm_mday, tm_time.tm_hour, tm_time.tm_min,
                     tm_time.tm_sec);
    cached_len = n > 0 ? static_cast<size_t>(n) : 0;
    cached_ts = ts;
  }
  out.append(cached, cached_len);
}

static void append_num(std::string &out, unsigned long long v) {
  char buf[24];
  int n = snprintf(buf, sizeof(buf), "%llu", v);
  out.append(buf, n > 0 ? static_cast<size_t>(n) : 0);
}

static void append_int(std::string &out, long long v) {
  char buf[24];
  int n = snprintf(buf, sizeof(buf), "%lld", v);
  out.append(buf, n > 0 ? static_cast<size_t>(n) : 0);
}

void append_header(std::string &out, time_t ts, std::string_view serverhost,
                   std::string_view user, std::string_view host,
                   std::string_view ip, unsigned long connection_id,
                   unsigned long long query_id, std::string_view operation) {
  if (host.empty() && !ip.empty()) host = ip;
  /* MariaDB guard (MENT-1438). */
  if (user.size() > 1024) user = "unknown_user";

  append_timestamp(out, ts);
  out.push_back(',');
  out.append(serverhost);
  out.push_back(',');
  out.append(user);
  out.push_back(',');
  out.append(host);
  out.push_back(',');
  append_num(out, connection_id);
  out.push_back(',');
  append_num(out, query_id);
  out.push_back(',');
  out.append(operation);
}

/* ------------------------------------------------------------------ */
/* Escaping                                                            */
/* ------------------------------------------------------------------ */

static inline bool is_space(char c) {
  return c == ' ' || c == '\r' || c == '\n' || c == '\t';
}

static inline char escaped_char(char c) {
  switch (c) {
    case '\b': return 'b';
    case '\t': return 't';
    case '\n': return 'n';
    case '\f': return 'f';
    case '\r': return 'r';
    case '\'': return '\'';
    case '\\': return '\\';
    default:   return 0;
  }
}

/*
  Append one input character with escaping.
  Returns false when the output limit is reached.
*/
static inline bool put_escaped(std::string &out, char c, size_t base,
                               size_t out_limit) {
  size_t used = out.size() - base;
  if (out_limit && used >= out_limit) return false;
  char esc = escaped_char(c);
  if (esc) {
    if (out_limit && used + 1 >= out_limit) return false;
    out.push_back('\\');
    out.push_back(esc);
  } else if (is_space(c)) {
    out.push_back(' ');
  } else {
    out.push_back(c);
  }
  return true;
}

void append_escaped(std::string &out, std::string_view str, size_t out_limit) {
  const size_t base = out.size();
  out.reserve(base + str.size() + 16);
  for (char c : str)
    if (!put_escaped(out, c, base, out_limit)) break;
}

/*
  Keyword based credential masking for statements the server did not rewrite:
  statements that failed to parse, stored program bodies, failed account
  statements. Every quoted literal that follows one of these is replaced by
  "*****" (quotes included):

    <word ending in PASSWORD> [=|(] 'x'     PASSWORD, SOURCE_PASSWORD, ...
    <word ending in PASSWORD> FOR <user> = 'x'
    IDENTIFIED [WITH <plugin>] BY|AS 'x'
    REPLACE 'x'

  Keywords inside quoted literals or quoted identifiers are ignored. Doubled
  quotes ('it''s') and backslash escapes inside a literal are honoured, so no
  part of a masked literal is written.
*/
namespace {

inline bool is_quote(char c) { return c == '\'' || c == '"' || c == '`'; }
inline bool is_string_quote(char c) { return c == '\'' || c == '"'; }

inline bool is_word_char(char c) {
  const unsigned char u = static_cast<unsigned char>(c);
  return (u >= '0' && u <= '9') || (u >= 'a' && u <= 'z') ||
         (u >= 'A' && u <= 'Z') || u == '_' || u == '$' || u >= 0x80;
}

size_t skip_spaces(std::string_view s, size_t p) {
  while (p < s.size() && is_space(s[p])) ++p;
  return p;
}

size_t word_end(std::string_view s, size_t p) {
  while (p < s.size() && is_word_char(s[p])) ++p;
  return p;
}

/* p is at the opening quote; returns the position after the closing one. */
size_t literal_end(std::string_view s, size_t p) {
  const char q = s[p++];
  while (p < s.size()) {
    if (s[p] == '\\' && q != '`' && p + 1 < s.size()) {
      p += 2;
      continue;
    }
    if (s[p] == q) {
      if (p + 1 < s.size() && s[p + 1] == q) {
        p += 2;
        continue;
      }
      return p + 1;
    }
    ++p;
  }
  return s.size();
}

bool word_is(std::string_view s, size_t b, size_t e, std::string_view w) {
  return e - b == w.size() && strncasecmp(s.data() + b, w.data(), w.size()) == 0;
}

/* Start of the literal to mask after the keyword [b, e), or npos. */
size_t credential_literal(std::string_view s, size_t b, size_t e) {
  constexpr size_t npos = std::string_view::npos;
  constexpr std::string_view kPassword = "PASSWORD";
  const size_t n = s.size();

  if (e - b >= kPassword.size() &&
      strncasecmp(s.data() + e - kPassword.size(), kPassword.data(),
                  kPassword.size()) == 0) {
    size_t p = skip_spaces(s, e);
    if (p < n && (s[p] == '=' || s[p] == '(')) p = skip_spaces(s, p + 1);
    if (p < n && is_string_quote(s[p])) return p;
    /* SET PASSWORD FOR <user> = 'x' */
    const size_t we = word_end(s, p);
    if (!word_is(s, p, we, "FOR")) return npos;
    for (p = we; p < n && s[p] != '=' && s[p] != ';';)
      p = is_quote(s[p]) ? literal_end(s, p) : p + 1;
    if (p >= n || s[p] != '=') return npos;
    p = skip_spaces(s, p + 1);
    return (p < n && is_string_quote(s[p])) ? p : npos;
  }

  if (word_is(s, b, e, "IDENTIFIED")) {
    size_t p = skip_spaces(s, e);
    size_t we = word_end(s, p);
    if (word_is(s, p, we, "WITH")) { /* skip the plugin name */
      p = skip_spaces(s, we);
      if (p >= n) return npos;
      p = is_quote(s[p]) ? literal_end(s, p) : word_end(s, p);
      p = skip_spaces(s, p);
      we = word_end(s, p);
    }
    if (!word_is(s, p, we, "BY") && !word_is(s, p, we, "AS")) return npos;
    p = skip_spaces(s, we);
    return (p < n && is_string_quote(s[p])) ? p : npos;
  }

  if (word_is(s, b, e, "REPLACE")) {
    const size_t p = skip_spaces(s, e);
    return (p < n && is_string_quote(s[p])) ? p : npos;
  }
  return npos;
}

/* Escapes [b, e) into out; false when the output limit is reached. */
bool put_range(std::string &out, std::string_view s, size_t b, size_t e,
               size_t base, size_t out_limit) {
  for (; b < e; ++b)
    if (!put_escaped(out, s[b], base, out_limit)) return false;
  return true;
}

}  // namespace

void append_escaped_mask_credentials(std::string &out, std::string_view str,
                                     size_t out_limit) {
  const size_t base = out.size();
  const size_t n = str.size();
  out.reserve(base + n + 16);
  size_t pos = 0;
  while (pos < n) {
    const char c = str[pos];
    if (is_quote(c)) {
      const size_t e = literal_end(str, pos);
      if (!put_range(out, str, pos, e, base, out_limit)) return;
      pos = e;
      continue;
    }
    if (is_word_char(c)) {
      const size_t e = word_end(str, pos);
      const size_t lit = credential_literal(str, pos, e);
      if (lit == std::string_view::npos) {
        if (!put_range(out, str, pos, e, base, out_limit)) return;
        pos = e;
        continue;
      }
      if (!put_range(out, str, pos, lit, base, out_limit)) return;
      if (out_limit && (out.size() - base) + 5 > out_limit) return;
      out.append("*****");
      pos = literal_end(str, lit);
      continue;
    }
    if (!put_escaped(out, c, base, out_limit)) return;
    ++pos;
  }
}

/* Escape and replace the server generated "<secret>" token by "*****". */
static void append_escaped_replace_secret(std::string &out,
                                          std::string_view str,
                                          size_t out_limit) {
  static constexpr std::string_view kSecret = "<secret>";
  const size_t base = out.size();
  size_t pos = 0;
  while (pos < str.size()) {
    if (str.compare(pos, kSecret.size(), kSecret) == 0) {
      if (out_limit && (out.size() - base) + 5 > out_limit) break;
      out.append("*****");
      pos += kSecret.size();
      continue;
    }
    if (!put_escaped(out, str[pos], base, out_limit)) break;
    ++pos;
  }
}

void append_query_object(std::string &out, int sql_command,
                         std::string_view query, unsigned query_log_limit,
                         int error_code) {
  if (query_log_limit > 0 && query.size() > query_log_limit)
    query = query.substr(0, query_log_limit);
  const size_t out_limit = query_log_limit;

  switch (sql_command) {
    /* Statements the server rewrites (sql_rewrite.cc). */
    case SQLCOM_GRANT:
    case SQLCOM_CREATE_USER:
    case SQLCOM_ALTER_USER:
    case SQLCOM_SET_PASSWORD:
    case SQLCOM_SET_OPTION:
    case SQLCOM_CHANGE_REPLICATION_SOURCE:
    case SQLCOM_REPLICA_START:
    case SQLCOM_CREATE_SERVER:
    case SQLCOM_ALTER_SERVER:
      /* Rewritten by the server: just normalise the token. */
      if (query.find("<secret>") != std::string_view::npos)
        append_escaped_replace_secret(out, query, out_limit);
      else
        append_escaped_mask_credentials(out, query, out_limit);
      return;

    /* The server never rewrites stored program bodies. */
    case SQLCOM_CREATE_PROCEDURE:
    case SQLCOM_CREATE_SPFUNCTION:
    case SQLCOM_CREATE_TRIGGER:
    case SQLCOM_CREATE_EVENT:
    case SQLCOM_ALTER_EVENT:
      append_escaped_mask_credentials(out, query, out_limit);
      return;

    default:
      /* A statement that failed (to parse) was possibly not rewritten. */
      if (error_code != 0)
        append_escaped_mask_credentials(out, query, out_limit);
      else
        append_escaped(out, query, out_limit);
      return;
  }
}

/* ------------------------------------------------------------------ */
/* Lines                                                               */
/* ------------------------------------------------------------------ */

void format_connection_line(std::string &out, time_t ts,
                            std::string_view serverhost, std::string_view user,
                            std::string_view host, std::string_view ip,
                            unsigned long connection_id,
                            std::string_view operation, std::string_view db,
                            int status) {
  append_header(out, ts, serverhost, user, host, ip, connection_id, 0,
                operation);
  out.push_back(',');
  out.append(db);
  out.append(",,");
  append_int(out, status);
  out.push_back('\n');
}

void format_query_line(std::string &out, time_t ts,
                       std::string_view serverhost, std::string_view user,
                       std::string_view host, std::string_view ip,
                       unsigned long connection_id,
                       unsigned long long query_id, std::string_view db,
                       int sql_command, std::string_view query,
                       unsigned query_log_limit, int error_code) {
  append_header(out, ts, serverhost, user, host, ip, connection_id, query_id,
                "QUERY");
  out.push_back(',');
  out.append(db);
  out.append(",'");
  append_query_object(out, sql_command, query, query_log_limit, error_code);
  out.append("',");
  append_int(out, error_code);
  out.push_back('\n');
}

}  // namespace server_audit

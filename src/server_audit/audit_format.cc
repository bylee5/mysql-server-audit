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
      return EV_QUERY_DML;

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
           EV_QUERY_DCL)) != 0;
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

static bool starts_with_ci(std::string_view s, size_t pos,
                           std::string_view word) {
  if (word.empty() || pos + word.size() > s.size()) return false;
  return strncasecmp(s.data() + pos, word.data(), word.size()) == 0;
}

void append_escaped_hide_passwords(std::string &out, std::string_view str,
                                   size_t out_limit, std::string_view word1,
                                   std::string_view word2,
                                   std::string_view word0, char chr0) {
  const size_t base = out.size();
  const size_t n = str.size();
  size_t pos = 0;

  while (pos < n) {
    const size_t len = n - pos;
    bool word1_found = !word1.empty() && len > word1.size() + 1 &&
                       starts_with_ci(str, pos, word1);
    bool word0_found = !word0.empty() && len > word0.size() + 1 &&
                       starts_with_ci(str, pos, word0);
    if (word1_found || word0_found) {
      size_t next = pos;
      bool matched = true;

      if (word0_found) {
        next = pos + word0.size();
        if (chr0) {
          while (next < n && is_space(str[next])) ++next;
          if (next >= n || str[next] != chr0)
            matched = false;
          else
            ++next;
        }
      } else {
        next = pos + word1.size();
        if (!word2.empty()) {
          while (next < n && is_space(str[next])) ++next;
          if (!starts_with_ci(str, next, word2))
            matched = false;
          else
            next += word2.size();
        }
      }

      if (matched) {
        while (next < n && str[next] != '\'' && str[next] != '"') ++next;

        const size_t d_len = next - pos;
        if (out_limit && (out.size() - base) + d_len + 5 > out_limit) break;

        for (size_t c = pos; c < next; ++c)
          out.push_back(is_space(str[c]) ? ' ' : str[c]);

        if (next < n) {
          const char b_char = str[next++];
          out.append("*****");
          while (next < n) {
            if (str[next] == b_char) {
              ++next;
              break;
            }
            if (str[next] == '\\' && next + 1 < n) ++next;
            ++next;
          }
        }
        pos = next;
        continue;
      }
    }

    if (!put_escaped(out, str[pos], base, out_limit)) break;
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
                         std::string_view query, unsigned query_log_limit) {
  if (query_log_limit > 0 && query.size() > query_log_limit)
    query = query.substr(0, query_log_limit);
  const size_t out_limit = query_log_limit;

  switch (sql_command) {
    case SQLCOM_GRANT:
    case SQLCOM_CREATE_USER:
    case SQLCOM_ALTER_USER:
    case SQLCOM_SET_PASSWORD:
    case SQLCOM_SET_OPTION:
    case SQLCOM_CHANGE_REPLICATION_SOURCE:
    case SQLCOM_CREATE_SERVER:
    case SQLCOM_ALTER_SERVER:
      break;
    default:
      append_escaped(out, query, out_limit);
      return;
  }

  /* Rewritten by the server (sql_rewrite.cc): just normalise the token. */
  if (query.find("<secret>") != std::string_view::npos) {
    append_escaped_replace_secret(out, query, out_limit);
    return;
  }

  /* Fallback: MariaDB keyword based masking. */
  switch (sql_command) {
    case SQLCOM_GRANT:
    case SQLCOM_CREATE_USER:
    case SQLCOM_ALTER_USER:
      append_escaped_hide_passwords(out, query, out_limit, "IDENTIFIED", "BY",
                                    "PASSWORD", '(');
      break;
    case SQLCOM_CHANGE_REPLICATION_SOURCE:
      append_escaped_hide_passwords(out, query, out_limit, "SOURCE_PASSWORD",
                                    "=", "MASTER_PASSWORD", '=');
      break;
    case SQLCOM_CREATE_SERVER:
    case SQLCOM_ALTER_SERVER:
      append_escaped_hide_passwords(out, query, out_limit, "PASSWORD", "", "",
                                    0);
      break;
    case SQLCOM_SET_PASSWORD:
    case SQLCOM_SET_OPTION:
      append_escaped_hide_passwords(out, query, out_limit, "PASSWORD", "=",
                                    "PASSWORD", '(');
      break;
    default:
      append_escaped(out, query, out_limit);
      break;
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
  append_query_object(out, sql_command, query, query_log_limit);
  out.append("',");
  append_int(out, error_code);
  out.push_back('\n');
}

}  // namespace server_audit

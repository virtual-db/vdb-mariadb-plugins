/* query.cc: MYSQL_AUDIT_GENERAL_LOG, which mariadbd raises for a query packet
   after it has copied the text and before it parses it (sql_parse.cc,
   COM_QUERY). MariaDB has no rewrite API, so this is where VDB
     - takes the ENGINE clauses out of CREATE statements (D-54): Go names the
       byte ranges, and they are overwritten with spaces;
     - hands the text to an intercept handler attached in vdb-mariadb;
     - refuses XA and events, and any DDL while vdb-mariadb is unreachable, by
       putting a SIGNAL in the packet's place (an audit plug-in's result is
       ignored in MariaDB, so there is no other way to refuse).
   The same event comes for each statement of a stored program and for each
   execution of a prepared statement, already parsed: there the text is only
   read, and what the parser made of an ENGINE clause is caught by the
   enforced storage engine (enforce below), which refuses it. */
#include <cstring>
#include <string>
#include <string_view>

#include "common/session.h"
#include "statements/scan.h"
#include "statements/statements.h"

#include "handler.h"
#include "sql_class.h"
#include "sql_parse.h"
#include "sql_plugin.h"
#include "table.h"

namespace {

bool is(const Vdb_statement &s, size_t i, const char *word) {
  return i < s.words.size() && strcasecmp(s.words[i].c_str(), word) == 0;
}

/* CREATE [OR REPLACE] TEMPORARY. */
bool creates_temporary(const Vdb_statement &s) {
  return is(s, 0, "CREATE") && (is(s, 1, "TEMPORARY") || (is(s, 1, "OR") && is(s, 3, "TEMPORARY")));
}

/* Whether an ALTER TABLE, CREATE INDEX or DROP INDEX is of a temporary table. */
bool alters_temporary(THD *thd, const Vdb_statement &s) {
  if (!thd->has_temporary_tables()) return false;
  size_t i = 1;
  if (is(s, 0, "ALTER")) {
    while (i < s.words.size() && !is(s, i, "TABLE")) i++;
  } else if (is(s, 0, "CREATE") || is(s, 0, "DROP")) {
    while (i < s.words.size() && !is(s, i, "ON")) i++;
  } else {
    return false;
  }
  i++;
  if (is(s, i, "IF")) i += 2;  // IF EXISTS
  if (i >= s.words.size()) return false;
  std::string db = thd->db.str ? thd->db.str : "", name = s.words[i];
  if (is(s, i + 1, ".") && i + 2 < s.words.size()) {
    db = name;
    name = s.words[i + 2];
  }
  const LEX_CSTRING d = {db.c_str(), db.size()}, n = {name.c_str(), name.size()};
  TABLE_LIST tl;
  tl.init_one_table(&d, &n, nullptr, TL_READ);
  return thd->find_temporary_table(&tl) != nullptr;
}

/* Every table that is not temporary is VDB's. The server's own
   enforce_storage_engine would refuse temporary tables too, so it is set per
   statement, and only when it changes. A client may have set
   default_storage_engine to InnoDB; mariadbd would then refuse the statement
   rather than use the enforced engine, so the default is set back. */
void enforce(THD *thd, bool on) {
  if (plugin_ref &def = thd->variables.table_plugin; on && (def == nullptr || plugin_hton(def) != vdb_hton)) {
    if (def != nullptr) plugin_unlock(nullptr, def);
    def = ha_lock_engine(nullptr, vdb_hton);
  }
  plugin_ref &p = thd->variables.enforced_table_plugin;
  if ((p != nullptr) == on) return;
  if (on) {
    p = ha_lock_engine(nullptr, vdb_hton);
  } else {
    plugin_unlock(nullptr, p);
    p = nullptr;
  }
}

/* Put a statement that fails with msg in the packet's place. */
void refuse(THD *thd, const std::string &msg) {
  std::string q = "SIGNAL SQLSTATE 'HY000' SET MYSQL_ERRNO=1105, MESSAGE_TEXT='";
  for (const char c : msg.substr(0, 400)) {
    if (c == '\'') q.push_back('\'');
    q.push_back(c == '\\' ? '/' : c);
  }
  q.push_back('\'');
  alloc_query(thd, q.data(), q.size());
}

/* Take the ENGINE clauses out of one CREATE statement. Returns false when
   vdb-mariadb cannot be reached. */
bool remove_engine(THD *thd, char *text, size_t len) {
  vdb::daemon::Rewrite m;
  m.set_conn_id(thd_get_thread_id(thd));
  m.set_statement(text, len);
  vdb::daemon::RewriteReply r;
  vdb::Error e;
  const int rc = vdb_event_call(vdb_proto::OP_REWRITE, m, &r, &e, nullptr);
  if (rc < 0) return false;
  if (rc > 0 || r.unchanged()) return true;
  for (const auto &g : r.remove())
    if (g.start() <= g.end() && g.end() <= len) memset(text + g.start(), ' ', g.end() - g.start());
  vdb_bump(vdb_st_rewrites);
  return true;
}

/* Give one statement to the intercept handler and apply its answer. Returns
   false with *why set when the packet must be refused. */
bool intercept(THD *thd, const Vdb_statement &s, bool only, std::string *why) {
  char *text = thd->query() + s.start;
  const size_t len = s.end - s.start;
  vdb::daemon::QueryReceived m;
  m.set_conn_id(thd_get_thread_id(thd));
  m.set_statement(text, len);
  if (thd->db.str) m.set_database(thd->db.str, thd->db.length);
  vdb::daemon::QueryReceivedReply r;
  vdb::Error e;
  const int rc = vdb_event_call(vdb_proto::OP_QUERY_RECEIVED, m, &r, &e, nullptr);
  if (rc > 0) *why = "VDB: " + e.message();
  if (rc != 0) return rc < 0;
  const std::string &n = r.statement();
  if (n == std::string_view(text, len)) return true;
  if (n.size() <= len) {
    memcpy(text, n.data(), n.size());
    memset(text + n.size(), ' ', len - n.size());
    vdb_bump(vdb_st_rewrites);
    return true;
  }
  /* mariadbd has already noted where the packet ends, and uses it to find a
     second statement: a longer text can only replace a packet of one. */
  if (!only || ((thd->client_capabilities & CLIENT_MULTI_STATEMENTS) && n.find(';') != std::string::npos)) {
    *why = "VDB: the intercepted statement grew, which is only possible for a single statement";
    return false;
  }
  alloc_query(thd, n.data(), n.size());
  vdb_bump(vdb_st_rewrites);
  return true;
}

/* Views, routines and triggers must be recorded when they succeed, and tables
   are in the catalog of record, so their DDL needs vdb-mariadb. */
bool needs_vdb(const Vdb_statement &s) {
  return (is(s, 0, "CREATE") || is(s, 0, "ALTER") || is(s, 0, "DROP") || is(s, 0, "RENAME")) && !creates_temporary(s);
}

const char *not_supported(const Vdb_statement &s) {
  if (is(s, 0, "XA")) return "VDB: XA transactions are not supported";
  if (is(s, 0, "CREATE") || is(s, 0, "ALTER"))
    for (size_t i = 1; i < s.words.size(); i++) {
      for (const char *w : {"TABLE", "VIEW", "PROCEDURE", "FUNCTION", "TRIGGER", "INDEX", "DATABASE", "SCHEMA", "USER",
                            "ROLE", "PACKAGE", "SEQUENCE", "SERVER"})
        if (is(s, i, w)) return nullptr;
      if (is(s, i, "EVENT")) return "VDB: events are not supported; the event scheduler is off";
    }
  return nullptr;
}

}  // namespace

void vdb_on_query(MYSQL_THD thd, const mysql_event_general *ev) {
  if (vdb_statements_skip(thd) || ev->general_query == nullptr || ev->general_query_length == 0) return;
  /* A connection's first event names the account, not a statement. */
  const std::string_view cmd(ev->general_command, ev->general_command_length);
  if (cmd != "Query" && cmd != "Execute") return;
  const bool backslash = !(thd->variables.sql_mode & MODE_NO_BACKSLASH_ESCAPES);
  const auto list = vdb_scan({ev->general_query, ev->general_query_length}, backslash);

  bool temporary = false, permanent = false;
  for (const auto &s : list) {
    if (creates_temporary(s) || alters_temporary(thd, s))
      temporary = true;
    else if (needs_vdb(s))
      permanent = true;
  }
  enforce(thd, permanent || !temporary);

  /* Only a packet that is still to be parsed can be changed. */
  if (cmd != "Query" || thd->spcont != nullptr || ev->general_query != thd->query()) return;
  for (const auto &s : list) {
    if (const char *why = not_supported(s)) return refuse(thd, why);
    if (!needs_vdb(s)) continue;
    bool up;
    if (is(s, 0, "CREATE")) {
      up = remove_engine(thd, thd->query() + s.start, s.end - s.start);
    } else {
      const vdb::daemon::Empty ping;
      up = vdb_event_call(vdb_proto::OP_PING, ping, nullptr, nullptr, nullptr) == 0;
    }
    if (!up) return refuse(thd, "VDB is unavailable");
  }
  if (!vdb_event_query_intercept()) return;
  std::string why;
  for (const auto &s : list)
    if (!intercept(thd, s, list.size() == 1, &why)) return refuse(thd, why);
}

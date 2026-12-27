/* session.cc: per-THD state, the data connection, and StmtBegin with the
   session's identity, isolation and evaluation context (product doc 03 §2.8,
   implementation plan doc 08 §3.2, §3.3). */
#include "common/session.h"

#include <algorithm>
#include <memory>

#include <my_global.h>
#include "sql_class.h"
#include "handler.h"
#include "mysqld.h"
#include "set_var.h"
#include "sql_plugin.h"
#include "sql_priv.h"
#include "sql_select.h"
#include "sys_vars_shared.h"
#include "transaction.h"
#include "tztime.h"
#include "common/errors.h"

handlerton *vdb_hton = nullptr;

/* mariadbd's per-session slot holds a plain pointer: the session is handed to
   it on creation and taken back (and freed) by vdb_free_session. */
Vdb_session *vdb_get_session(THD *thd) {
  auto *s = static_cast<Vdb_session *>(thd_get_ha_data(thd, vdb_hton));
  if (s == nullptr) {
    auto owned = std::make_unique<Vdb_session>();
    s = owned.get();
    thd_set_ha_data(thd, vdb_hton, owned.release());
  }
  return s;
}

void vdb_free_session(THD *thd) {
  const std::unique_ptr<Vdb_session> s(static_cast<Vdb_session *>(thd_get_ha_data(thd, vdb_hton)));
  if (s == nullptr) return;
  if (s->conn.is_open()) {
    const vdb::daemon::Empty req;
    s->conn.call(vdb_proto::OP_SESSION_END, req, nullptr, nullptr);
  }
  thd_set_ha_data(thd, vdb_hton, nullptr);
}

Vdb_conn *vdb_data_conn(THD *thd, std::string *err) {
  Vdb_session *s = vdb_get_session(thd);
  if (!s->conn.is_open()) {
    s->stmt_open = false;
    if (!s->conn.connect(vdb::daemon::CONN_DATA, thd_get_thread_id(thd), err)) return nullptr;
  }
  return &s->conn;
}

bool vdb_is_control(THD *thd) {
  const Security_context *sc = thd->security_ctx;
  return sc != nullptr && strcmp(sc->priv_user, "vdb_admin") == 0 && strcmp(sc->priv_host, "localhost") == 0;
}

std::string vdb_account_of(THD *thd) {
  const Security_context *sc = thd->security_ctx;
  return std::string("'") + sc->priv_user + "'@'" + sc->priv_host + "'";
}

static vdb::Isolation isolation_of(THD *thd) {
  switch (thd_tx_isolation(thd)) {
    case ISO_READ_UNCOMMITTED:
      return vdb::READ_UNCOMMITTED;
    case ISO_READ_COMMITTED:
      return vdb::READ_COMMITTED;
    case ISO_SERIALIZABLE:
      return vdb::SERIALIZABLE;
    default:
      return vdb::REPEATABLE_READ;
  }
}

/* The session's innodb_lock_wait_timeout in milliseconds, the value InnoDB
   would wait for a row lock in this statement; 0 (the engine's default of 50
   seconds) when the variable does not exist. InnoDB is never unloaded while
   the server runs, so the variable is looked up once. */
static uint32_t lock_wait_ms(THD *thd) {
  static sys_var *const var = [] {
    static const char name[] = "innodb_lock_wait_timeout";
    mysql_prlock_rdlock(&LOCK_system_variables_hash);
    sys_var *v = intern_find_sys_var(name, sizeof(name) - 1);
    mysql_prlock_unlock(&LOCK_system_variables_hash);
    return v;
  }();
  if (var == nullptr) return 0;
  const auto *p = reinterpret_cast<const uint *>(var->value_ptr(thd, OPT_SESSION, &null_clex_str));
  if (p == nullptr) return 0;
  constexpr uint kMaxSecs = UINT32_MAX / 1000;
  return static_cast<uint32_t>(std::min(*p, kMaxSecs) * 1000);
}

/* The session's innodb_snapshot_isolation, or false when the server has no
   such variable. Looked up once, as above. */
static bool snapshot_isolation(THD *thd) {
  static sys_var *const var = [] {
    static const char name[] = "innodb_snapshot_isolation";
    mysql_prlock_rdlock(&LOCK_system_variables_hash);
    sys_var *v = intern_find_sys_var(name, sizeof(name) - 1);
    mysql_prlock_unlock(&LOCK_system_variables_hash);
    return v;
  }();
  if (var == nullptr) return false;
  const auto *p = var->value_ptr(thd, OPT_SESSION, &null_clex_str);
  return p != nullptr && *reinterpret_cast<const my_bool *>(p) != 0;
}

static void add_setting(vdb::StmtBegin *m, const char *name, const char *value, size_t len) {
  vdb::Setting *s = m->add_eval();
  s->set_name(name);
  s->set_value(value, len);
}

int vdb_begin_statement(THD *thd, std::string *msg) {
  Vdb_session *s = vdb_get_session(thd);
  Vdb_conn *c = vdb_data_conn(thd, msg);
  if (c == nullptr) return HA_ERR_VDB;
  /* The statements plug-in refuses XA by its text; this catches a statement
     it did not see, such as one inside a stored procedure. */
  if (thd->transaction->xid_state.is_explicit_XA()) {
    *msg = "VDB: XA transactions are not supported";
    return HA_ERR_VDB;
  }
  const bool multi = thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN);
  if (!s->stmt_open || s->stmt_query_id != static_cast<uint64_t>(thd->query_id)) {
    vdb::StmtBegin m;
    m.set_account(vdb_account_of(thd));
    if (thd->db.str) m.set_database(thd->db.str, thd->db.length);
    m.set_control(vdb_is_control(thd));
    m.set_isolation(isolation_of(thd));
    m.set_autocommit(!multi);
    m.set_foreign_key_checks(!(thd->variables.option_bits & OPTION_NO_FOREIGN_KEY_CHECKS));
    m.set_lock_wait_ms(lock_wait_ms(thd));
    m.set_bka(optimizer_flag(thd, OPTIMIZER_SWITCH_JOIN_CACHE_BKA));
    m.set_read_only(thd->tx_read_only);
    const String *tz = thd->variables.time_zone->get_name();
    add_setting(&m, "time_zone", tz->ptr(), tz->length());
    LEX_CSTRING mode;
    if (!sql_mode_string_representation(thd, thd->variables.sql_mode, &mode))
      add_setting(&m, "sql_mode", mode.str, mode.length);
    std::string dpi = std::to_string(thd->variables.div_precincrement);
    add_setting(&m, "div_precision_increment", dpi.data(), dpi.size());
    add_setting(&m, "innodb_snapshot_isolation", snapshot_isolation(thd) ? "1" : "0", 1);
    const CHARSET_INFO *cc = thd->variables.collation_connection;
    add_setting(&m, "collation_connection", cc->coll_name.str, cc->coll_name.length);
    add_setting(&m, "character_set_connection", cc->cs_name.str, cc->cs_name.length);
    vdb::StmtBeginReply r;
    vdb::Error e;
    s->keep_unmatched_locks = false;
    const int rc = c->call(vdb_proto::OP_STMT_BEGIN, m, &r, &e);
    if (rc < 0) return vdb_unavailable(msg);
    if (rc > 0) return vdb_ha_error(e, msg, nullptr);
    s->keep_unmatched_locks = r.keep_unmatched_locks();
    s->stmt_open = true;
    s->stmt_query_id = static_cast<uint64_t>(thd->query_id);
  }
  trans_register_ha(thd, false, vdb_hton, 0);
  if (multi) {
    trans_register_ha(thd, true, vdb_hton, 0);
    s->in_trx = true;
  }
  return 0;
}

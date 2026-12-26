/* hton.cc: the handlerton callbacks (product doc 03 §2.3): statement and
   transaction commit and rollback, savepoints, consistent snapshots, the end
   of a connection, kill, and DROP TABLE. Two-phase commit is not
   implemented (product doc 07 §5). */
#include <memory>

#include "common/errors.h"
#include "common/session.h"
#include "storage/ha_vdb.h"

#include "sql_class.h"
#include "mysqld_error.h"

namespace {

/* Send a message with an empty or named body on the session's connection.
   A transport failure means vdb-mariadb is gone: the transaction is lost. */
int send_simple(THD *thd, vdb_proto::Op op, const google::protobuf::MessageLite &req) {
  auto *s = static_cast<Vdb_session *>(thd_get_ha_data(thd, vdb_hton));
  if (s == nullptr || !s->conn.is_open()) return 0;
  vdb::Error e;
  const int rc = s->conn.call(op, req, nullptr, &e);
  if (rc < 0) {
    my_error(ER_GET_ERRMSG, MYF(0), HA_ERR_VDB, "VDB is unavailable", "vdb_mariadb_storage");
    return HA_ERR_VDB;
  }
  if (rc > 0) {
    std::string msg;
    unsigned key = 0;
    const int err = vdb_ha_error(e, &msg, &key);
    if (err == HA_ERR_LOCK_DEADLOCK || err == HA_ERR_LOCK_WAIT_TIMEOUT) return err;
    my_error(ER_GET_ERRMSG, MYF(0), err, msg.c_str(), "vdb_mariadb_storage");
    return err;
  }
  return 0;
}

/* commit(all=false) ends a statement; in autocommit it ends the transaction. */
int vdb_commit(THD *thd, bool all) {
  auto *s = static_cast<Vdb_session *>(thd_get_ha_data(thd, vdb_hton));
  if (s == nullptr) return 0;
  const bool multi = thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN);
  const vdb::daemon::Empty req;
  int rc = 0;
  if (all || !multi) {
    rc = send_simple(thd, vdb_proto::OP_COMMIT, req);
    s->in_trx = false;
  } else {
    rc = send_simple(thd, vdb_proto::OP_STMT_END, req);
  }
  s->stmt_open = false;
  s->keep_unmatched_locks = false;  // back to sending every Unlock until the next StmtBegin
  return rc;
}

}  // namespace

/* MariaDB's DDL is not one transaction: a later step of the statement opens
   the new table (CREATE TABLE ... SELECT), and a table already dropped stays
   dropped when the next one fails. So each catalog change is committed at
   once; the statement committed the client's transaction before it. */
int vdb_commit_ddl(THD *thd) {
  auto *s = vdb_get_session(thd);
  const vdb::daemon::Empty req;
  s->stmt_open = false;
  s->keep_unmatched_locks = false;
  return send_simple(thd, vdb_proto::OP_COMMIT, req);
}

namespace {

int vdb_rollback(THD *thd, bool all) {
  auto *s = static_cast<Vdb_session *>(thd_get_ha_data(thd, vdb_hton));
  if (s == nullptr) return 0;
  const bool multi = thd_test_options(thd, OPTION_NOT_AUTOCOMMIT | OPTION_BEGIN);
  const vdb::daemon::Empty req;
  int rc = 0;
  if (all || !multi) {
    rc = send_simple(thd, vdb_proto::OP_ROLLBACK, req);
    s->in_trx = false;
  } else {
    rc = send_simple(thd, vdb_proto::OP_STMT_ROLLBACK, req);
  }
  s->stmt_open = false;
  s->keep_unmatched_locks = false;  // back to sending every Unlock until the next StmtBegin
  return rc;
}

/* Savepoints are identified by the address mariadbd gives them. */
std::string sv_name(void *sv) { return std::to_string(reinterpret_cast<uintptr_t>(sv)); }

int vdb_savepoint_set(THD *thd, void *sv) {
  vdb::Savepoint m;
  m.set_name(sv_name(sv));
  return send_simple(thd, vdb_proto::OP_SAVEPOINT, m);
}

int vdb_savepoint_rollback(THD *thd, void *sv) {
  vdb::Savepoint m;
  m.set_name(sv_name(sv));
  return send_simple(thd, vdb_proto::OP_ROLLBACK_TO, m);
}

int vdb_savepoint_release(THD *thd, void *sv) {
  vdb::Savepoint m;
  m.set_name(sv_name(sv));
  return send_simple(thd, vdb_proto::OP_RELEASE, m);
}

bool vdb_savepoint_rollback_can_release_mdl(THD *) { return true; }

/* START TRANSACTION WITH CONSISTENT SNAPSHOT: take the snapshot pair now. */
int vdb_start_consistent_snapshot(THD *thd) {
  std::string msg;
  if (const int e = vdb_begin_statement(thd, &msg)) {
    my_error(ER_GET_ERRMSG, MYF(0), e, msg.c_str(), "vdb_mariadb_storage");
    return 1;
  }
  const vdb::daemon::Empty req;
  return send_simple(thd, vdb_proto::OP_SNAPSHOT, req) ? 1 : 0;
}

/* The end of a connection: roll back and release everything. */
int vdb_close_connection(THD *thd) {
  vdb_free_session(thd);
  return 0;
}

/* KILL: sent on the shared kill connection, because the session's own may
   be waiting on a lock. */
std::unique_ptr<Vdb_conn> kill_conn;
mysql_mutex_t kill_mutex;
bool kill_mutex_ready = false;

void vdb_kill_query(handlerton *, THD *thd, thd_kill_levels) {
  if (!kill_mutex_ready) return;
  mysql_mutex_lock(&kill_mutex);
  std::string err;
  if (kill_conn == nullptr) kill_conn = std::make_unique<Vdb_conn>();
  if (kill_conn->is_open() || kill_conn->connect(vdb::daemon::CONN_KILL, 0, &err)) {
    vdb::Kill k;
    k.set_conn_id(thd_get_thread_id(thd));
    kill_conn->call(vdb_proto::OP_KILL, k, nullptr, nullptr);
  }
  mysql_mutex_unlock(&kill_mutex);
}

}  // namespace

int vdb_drop_table(handlerton *, const char *path);  // ddl.cc

/* Build the handlerton (doc 08 §2). */
int vdb_storage_init(void *p) {
  vdb_hton = static_cast<handlerton *>(p);
  mysql_mutex_init(PSI_NOT_INSTRUMENTED, &kill_mutex, MY_MUTEX_INIT_FAST);
  kill_mutex_ready = true;
  vdb_hton->create = vdb_create_handler;
  vdb_hton->commit = vdb_commit;
  vdb_hton->rollback = vdb_rollback;
  vdb_hton->savepoint_offset = 0;
  vdb_hton->savepoint_set = vdb_savepoint_set;
  vdb_hton->savepoint_rollback = vdb_savepoint_rollback;
  vdb_hton->savepoint_release = vdb_savepoint_release;
  vdb_hton->savepoint_rollback_can_release_mdl = vdb_savepoint_rollback_can_release_mdl;
  vdb_hton->start_consistent_snapshot = vdb_start_consistent_snapshot;
  vdb_hton->close_connection = vdb_close_connection;
  vdb_hton->kill_query = vdb_kill_query;
  vdb_hton->drop_table = vdb_drop_table;
  /* No partitioned tables, as VDB for MySQL. */
  vdb_hton->flags = HTON_SUPPORTS_FOREIGN_KEYS | HTON_NO_PARTITION | HTON_TEMPORARY_NOT_SUPPORTED;
  return 0;
}

int vdb_storage_deinit(void *) {
  if (kill_mutex_ready) {
    mysql_mutex_lock(&kill_mutex);
    kill_conn.reset();
    mysql_mutex_unlock(&kill_mutex);
    mysql_mutex_destroy(&kill_mutex);
    kill_mutex_ready = false;
  }
  return 0;
}

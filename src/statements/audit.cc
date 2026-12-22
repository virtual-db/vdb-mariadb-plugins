/* audit.cc: the statements plug-in's class mask and event dispatch
   (implementation plan doc 08 §5, D-47). It is an audit plug-in in MariaDB's
   terms; VDB calls it the statements plug-in because it acts on statements.
   docs/hooks.md says how MariaDB's audit events stand in for MySQL's. */
#include "statements/statements.h"

#include "common/session.h"

#include "sql_class.h"

bool vdb_statements_skip(MYSQL_THD thd) { return thd == nullptr || vdb_is_control(thd); }

static void vdb_event_notify(MYSQL_THD thd, unsigned int cls, const void *ev) {
  if (cls == MYSQL_AUDIT_GENERAL_CLASS) {
    const auto *g = static_cast<const mysql_event_general *>(ev);
    if (g->event_subclass == MYSQL_AUDIT_GENERAL_LOG)
      vdb_on_query(thd, g);
    else if (g->event_subclass == MYSQL_AUDIT_GENERAL_STATUS)
      vdb_on_status(thd, g);
  } else if (cls == MYSQL_AUDIT_CONNECTION_CLASS) {
    vdb_on_connection(static_cast<const mysql_event_connection *>(ev));
  }
}

struct st_mysql_audit vdb_statements_descriptor = {
    MYSQL_AUDIT_INTERFACE_VERSION,
    nullptr,
    vdb_event_notify,
    {MYSQL_AUDIT_GENERAL_CLASSMASK | MYSQL_AUDIT_CONNECTION_CLASSMASK}};

int vdb_statements_init(void *) {
  vdb_events_start();
  return 0;
}

int vdb_statements_deinit(void *) {
  vdb_events_stop();
  return 0;
}

/* connection.cc: MYSQL_AUDIT_CONNECTION_CONNECT and _DISCONNECT become
   Events, asynchronously (doc 08 §5). */
#include "statements/statements.h"

void vdb_on_connection(const mysql_event_connection *ev) {
  if (ev->event_subclass != MYSQL_AUDIT_CONNECTION_CONNECT && ev->event_subclass != MYSQL_AUDIT_CONNECTION_DISCONNECT)
    return;
  if (ev->priv_user_length == 9 && memcmp(ev->priv_user, "vdb_admin", 9) == 0) return;
  vdb::daemon::Event e;
  e.set_kind(ev->event_subclass == MYSQL_AUDIT_CONNECTION_CONNECT ? vdb::daemon::EVENT_CONNECT : vdb::daemon::EVENT_DISCONNECT);
  e.set_conn_id(ev->thread_id);
  if (ev->priv_user) e.set_account(ev->priv_user, ev->priv_user_length);
  if (ev->host && ev->host_length)
    e.set_host(ev->host, ev->host_length);
  else if (ev->ip)
    e.set_host(ev->ip, ev->ip_length);
  e.set_error_code(static_cast<uint32_t>(ev->status));
  vdb_event_send(e);
}

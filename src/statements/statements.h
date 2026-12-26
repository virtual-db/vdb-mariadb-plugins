/* statements.h: the statements plug-in's shared declarations (doc 08 §5). */
#ifndef VDB_STATEMENTS_H
#define VDB_STATEMENTS_H

#include "common/conn.h"
#include "common/counters.h"

#include <my_global.h>
#include "mysql/plugin.h"
#include "mysql/plugin_audit.h"

/* Event connections (eventpool.cc). A synchronous call borrows one of four
   connections; an asynchronous Event goes to a bounded queue and is dropped
   and counted when the queue is full (product doc 04 §2.3). */
int vdb_event_call(vdb_proto::Op op, const google::protobuf::MessageLite &req, google::protobuf::MessageLite *reply,
                   vdb::Error *err, bool *query_intercept);
/* Whether vdb-mariadb has an intercept handler attached (the event
   connection's Hello flag); false when vdb-mariadb is unreachable. */
bool vdb_event_query_intercept();
void vdb_event_send(const vdb::daemon::Event &e);
void vdb_events_start();
void vdb_events_stop();
extern unsigned long long vdb_st_events_dropped, vdb_st_rewrites;

/* The handlers of the audit events VDB uses. */
void vdb_on_query(MYSQL_THD thd, const mysql_event_general *ev);
void vdb_on_status(MYSQL_THD thd, const mysql_event_general *ev);
void vdb_on_connection(const mysql_event_connection *ev);

/* Whether thd is a control session, which the plug-in skips. */
bool vdb_statements_skip(MYSQL_THD thd);

#endif

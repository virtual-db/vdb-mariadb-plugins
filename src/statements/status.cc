/* status.cc: MYSQL_AUDIT_GENERAL_STATUS, raised when a statement has ended.
   Successful view, routine and trigger DDL is recorded in the catalog of
   record (DdlCaptured, synchronous), and every statement becomes an Event,
   asynchronously. MariaDB raises the event after the client's OK packet, so a
   recording that fails cannot fail the statement: it goes to the error log
   (docs/hooks.md). */
#include <string>
#include <string_view>

#include "common/session.h"
#include "statements/statements.h"

#include "log.h"
#include "set_var.h"
#include "sp_head.h"
#include "sql_class.h"
#include "sql_lex.h"
#include "table.h"

namespace {
bool is_object_ddl(enum_sql_command c) {
  switch (c) {
    case SQLCOM_CREATE_VIEW:
    case SQLCOM_DROP_VIEW:
    case SQLCOM_CREATE_PROCEDURE:
    case SQLCOM_ALTER_PROCEDURE:
    case SQLCOM_DROP_PROCEDURE:
    case SQLCOM_CREATE_SPFUNCTION:
    case SQLCOM_ALTER_FUNCTION:
    case SQLCOM_DROP_FUNCTION:
    case SQLCOM_CREATE_TRIGGER:
    case SQLCOM_DROP_TRIGGER:
      return true;
    default:
      return false;
  }
}

std::string object_name(THD *thd) {
  const LEX *lex = thd->lex;
  if (lex->spname != nullptr)
    return std::string(lex->spname->m_db.str, lex->spname->m_db.length) + "." +
           std::string(lex->spname->m_name.str, lex->spname->m_name.length);
  if (lex->query_tables != nullptr && lex->query_tables->db.str != nullptr &&
      lex->query_tables->table_name.str != nullptr)
    return std::string(lex->query_tables->db.str) + "." + std::string(lex->query_tables->table_name.str);
  return "";
}
}  // namespace

void vdb_on_status(MYSQL_THD thd, const mysql_event_general *ev) {
  if (vdb_statements_skip(thd) || thd->spcont != nullptr || ev->general_query == nullptr) return;
  const std::string_view cmd(ev->general_command, ev->general_command_length);
  if (cmd != "Query" && cmd != "Execute") return;
  if (ev->general_error_code == 0 && is_object_ddl(thd->lex->sql_command)) {
    vdb::daemon::DdlCaptured m;
    m.set_conn_id(ev->general_thread_id);
    m.set_statement(ev->general_query, ev->general_query_length);
    if (thd->db.str) m.set_database(thd->db.str, thd->db.length);
    LEX_CSTRING mode;
    if (!sql_mode_string_representation(thd, thd->variables.sql_mode, &mode)) m.set_sql_mode(mode.str, mode.length);
    m.set_definer(vdb_account_of(thd));
    m.set_kind(static_cast<uint32_t>(thd->lex->sql_command));
    m.set_object_name(object_name(thd));
    vdb::Error e;
    if (vdb_event_call(vdb_proto::OP_DDL_CAPTURED, m, nullptr, &e, nullptr) != 0)
      sql_print_error("VDB: %s ran but could not be recorded, and is lost when vdb-mariadb rebuilds: %s",
                      m.object_name().c_str(), e.message().c_str());
  }
  vdb::daemon::Event e;
  e.set_kind(vdb::daemon::EVENT_STATEMENT);
  e.set_conn_id(ev->general_thread_id);
  e.set_account(vdb_account_of(thd));
  e.set_query(ev->general_query, ev->general_query_length);
  if (thd->db.str) e.set_database(thd->db.str, thd->db.length);
  const ulonglong now = microsecond_interval_timer();
  if (now > thd->start_utime) e.set_duration_us(now - thd->start_utime);
  const longlong rows = thd->get_row_count_func();
  e.set_rows(rows > 0 ? static_cast<uint64_t>(rows) : 0);
  e.set_rows_sent(thd->get_sent_row_count());
  e.set_error_code(static_cast<uint32_t>(ev->general_error_code));
  vdb_event_send(e);
}

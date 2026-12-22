/* stats.cc: statistics (product doc 03 §2.5, §2.6). Every statistic the
   optimizer reads comes from vdb-mariadb (doc 04 §5); records() answers
   COUNT(*) with vdb-core's exact count, or counts rows when it declines. In
   the debug build each statistic is poisoned before info fills it, and an
   assertion fails if one is left. */
#include <algorithm>
#include <cassert>

#include "common/errors.h"
#include "storage/ha_vdb.h"

#include "item.h"
#include "key.h"
#include "sql_class.h"
#include "sql_lex.h"
#include "sql_select.h"
#include "table.h"

namespace {
#ifndef NDEBUG
constexpr ha_rows kPoison = 0xDEADBEEF;
#endif
}  // namespace

/* Whether mariadbd is running a single-table DELETE of every row: no WHERE (or a
   constant true one) and no LIMIT. This is MariaDB's own parse state, read with
   MariaDB's own functions; vdb.so only reports it in Stats.whole_table_delete.
   mariadbd then takes stats.records right before delete_all_rows as the
   statement's affected rows (Sql_cmd_delete::delete_from_single_table), and
   vdb-mysql-engine decides whether to answer it exactly. */
static bool whole_table_delete(THD *thd) {
  if (thd_sql_command(thd) != SQLCOM_DELETE) return false;
  LEX *lex = thd->lex;
  const JOIN *join = lex->first_select_lex()->join;
  if (join == nullptr || lex->unit.lim.get_select_limit() != HA_POS_ERROR) return false;
  return join->conds == nullptr || (join->conds->const_item() && join->conds->val_bool());
}

int ha_vdb_mariadb_storage::info(uint flag) {
  /* get_dup_key() resets errkey before asking, so set it from the reply. */
  if (flag & HA_STATUS_ERRKEY) {
    errkey = dup_key;
    return 0;
  }
  if (!(flag & (HA_STATUS_VARIABLE | HA_STATUS_CONST))) return 0;
  if (tid == 0) {
    if (const int e = table_open()) return e;
  }
  int err = 0;
  Vdb_conn *c = conn(&err);
  if (c == nullptr) return err;
#ifndef NDEBUG
  stats.records = kPoison;
  stats.mean_rec_length = static_cast<ulong>(kPoison);
  stats.mrr_length_per_rec = static_cast<uint>(kPoison);
#endif
  vdb::Stats m;
  m.set_table(tid);
  m.set_whole_table_delete((flag & HA_STATUS_NO_LOCK) && whole_table_delete(ha_thd()));
  vdb::StatsReply r;
  vdb::Error e;
  const int rc = c->call(vdb_proto::OP_STATS, m, &r, &e);
  vdb_bump(vdb_st_requests);
  if (rc != 0) return fail(rc, e);
  /* An estimate is never below 2, so the optimizer never treats the table as a
     const table; an exact count is passed as it is. */
  stats.records = r.estimated() && r.records() < 2 ? 2 : r.records();
  stats.mean_rec_length = static_cast<ulong>(r.mean_rec_length());
  stats.mrr_length_per_rec = static_cast<uint>(r.mrr_length_per_rec() + sizeof(void *));
  stats.data_file_length = r.data_file_length() ? r.data_file_length() : stats.records * stats.mean_rec_length;
  stats.deleted = 0;
  batch_cost = r.batch_cost() > 0 ? r.batch_cost() : 1.0;
  for (const auto &ix : r.indexes()) {
    if (ix.index() >= table->s->keys) continue;
    KEY *key = &table->key_info[ix.index()];
    for (int j = 0; j < ix.rec_per_key_size() && j < static_cast<int>(key->user_defined_key_parts); j++) {
      const double rpk = std::max(ix.rec_per_key(j), 1.0);
      key->rec_per_key[j] = static_cast<ulong>(rpk);
    }
  }
#ifndef NDEBUG
  assert(stats.records != kPoison);
  assert(stats.mean_rec_length != static_cast<ulong>(kPoison));
  assert(stats.mrr_length_per_rec != static_cast<uint>(kPoison));
#endif
  return 0;
}

/* The exact number of rows for COUNT(*) without a WHERE. When vdb-mariadb
   declines, the rows are counted through a scan, which locks them if the read
   locks. HA_POS_ERROR tells mariadbd the count failed. */
ha_rows ha_vdb_mariadb_storage::records() {
  const auto failed = [this](int e) {
    print_error(e, MYF(0));
    return HA_POS_ERROR;
  };
  if (const int e = begin(ha_thd())) return failed(e);
  int err = 0;
  Vdb_conn *c = conn(&err);
  if (c == nullptr) return failed(err);
  vdb::Count m;
  m.set_table(tid);
  *m.mutable_facts() = lock_facts;
  vdb::CountReply r;
  vdb::Error e;
  const int rc = c->call(vdb_proto::OP_COUNT, m, &r, &e);
  vdb_bump(vdb_st_requests);
  if (rc != 0) return failed(fail(rc, e));
  if (!r.declined()) return r.count();
  ha_rows n = 0;
  int rs = ha_rnd_init(true);
  if (rs != 0) return failed(rs);
  while ((rs = ha_rnd_next(table->record[0])) == 0) n++;
  ha_rnd_end();
  return rs == HA_ERR_END_OF_FILE ? n : failed(rs);
}

ha_rows ha_vdb_mariadb_storage::records_in_range(uint inx, const key_range *min_key, const key_range *max_key,
                                                 page_range *) {
  int err = 0;
  Vdb_conn *c = conn(&err);
  if (c == nullptr || tid == 0) return 10;
  vdb::Stats m;
  m.set_table(tid);
  m.set_index(inx);
  vdb::Range *r = m.mutable_range();
  const uint saved = active_index;
  active_index = inx;
  if (min_key) {
    uint len = 0;
    const uint parts = parts_of(inx, min_key->keypart_map, min_key->key, &len);
    make_range_key(inx, min_key->key, len, parts, r->mutable_low());
    r->set_low_incl(min_key->flag != HA_READ_AFTER_KEY);
    r->set_low_parts(parts);
  }
  if (max_key) {
    uint len = 0;
    const uint parts = parts_of(inx, max_key->keypart_map, max_key->key, &len);
    make_range_key(inx, max_key->key, len, parts, r->mutable_high());
    r->set_high_incl(max_key->flag == HA_READ_AFTER_KEY);
    r->set_high_parts(parts);
  }
  active_index = saved;
  vdb::StatsReply rep;
  vdb::Error e;
  if (c->call(vdb_proto::OP_STATS, m, &rep, &e) != 0) return 10;
  return rep.records_in_range() ? rep.records_in_range() : 1;
}

/* Costs. MariaDB's optimizer counts in milliseconds, and so does batch_cost,
   the measured round trip of a batch. A scan is one round trip for every 4096
   rows; an index read is one for every range, and it returns whole rows, so
   reading a row by its position afterwards adds almost nothing. */
IO_AND_CPU_COST ha_vdb_mariadb_storage::scan_time() {
  return {0, (static_cast<double>(stats.records) / 4096.0 + 1) * batch_cost};
}

IO_AND_CPU_COST ha_vdb_mariadb_storage::keyread_time(uint, ulong ranges, ha_rows rows, ulonglong) {
  return {0, (static_cast<double>(ranges) + static_cast<double>(rows) / 4096.0) * batch_cost};
}

IO_AND_CPU_COST ha_vdb_mariadb_storage::rnd_pos_time(ha_rows rows) { return {0, static_cast<double>(rows) * 0.0001}; }

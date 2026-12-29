/* ddl.cc: DDL on VDB tables (implementation plan doc 09 §3, §5.1).
   create, delete_table and rename_table forward to the catalog of record;
   truncate detaches the table; ALTERs that change only metadata are instant;
   ALTERs that change columns or keys convert the Delta rows in place with
   MariaDB's own Field::store, through AlterRows and AlterPut; ALTERs that need
   a table copy are refused (D-45). Whether a change is allowed is decided in
   Go (vdb-mysql-engine/internal/engine); the definition text is mariadbd's own. */
#include <algorithm>
#include <cstring>

#include "common/errors.h"
#include "common/session.h"
#include "storage/ha_vdb.h"
#include "storage/vdb_util.h"

#include "field.h"
#include "mysqld_error.h"
#include "sql_alter.h"
#include "sql_class.h"
#include "sql_lex.h"
#include "sql_show.h"
#include "sql_table.h"
#include "table.h"

namespace {

/* The intermediate table of a copying ALTER. */
bool is_tmp_name(const std::string &t) { return t.compare(0, 4, "#sql") == 0; }

/* Split "./db/table" into database and table names. A temporary name stays as
   it is: filename_to_tablename would write "#mysql50#" in front of it. */
void split_path(const char *path, std::string *db, std::string *table) {
  const std::string p(path);
  const size_t slash = p.rfind('/');
  const std::string tname = slash == std::string::npos ? p : p.substr(slash + 1);
  const std::string rest = slash == std::string::npos ? "" : p.substr(0, slash);
  const size_t s2 = rest.rfind('/');
  const std::string dname = s2 == std::string::npos ? rest : rest.substr(s2 + 1);
  char buf[NAME_LEN + 1];
  filename_to_tablename(dname.c_str(), buf, sizeof(buf));
  *db = buf;
  if (is_tmp_name(tname)) {
    *table = tname;
    return;
  }
  filename_to_tablename(tname.c_str(), buf, sizeof(buf));
  *table = buf;
}

/* What VDB does not support in a definition, or "". */
std::string unsupported(TABLE *t) {
  if (t->versioned()) return "VDB: system-versioned tables are not supported";
  if (t->s->period.name.length > 0) return "VDB: tables with a PERIOD are not supported";
  for (uint k = 0; k < t->s->total_keys; k++)
    if (t->s->key_info[k].algorithm == HA_KEY_ALG_VECTOR) return "VDB: vector indexes are not supported";
  return "";
}

int send_catalog(THD *thd, const vdb::Catalog &m, std::string *err_msg, uint32_t *table = nullptr) {
  if (const int e = vdb_begin_statement(thd, err_msg)) return e;
  Vdb_conn *c = vdb_data_conn(thd, err_msg);
  if (c == nullptr) return HA_ERR_VDB;
  vdb::CatalogReply r;
  vdb::Error e;
  const int rc = c->call(vdb_proto::OP_CATALOG, m, &r, &e);
  if (rc < 0) return vdb_unavailable(err_msg);
  if (rc > 0) return vdb_ha_error(e, err_msg, nullptr);
  if (table != nullptr) *table = r.table();
  return vdb_commit_ddl(thd);
}

}  // namespace

namespace {

/* The structured definition of t, with mariadbd's own CREATE TABLE text. t is
   the private TABLE of a CREATE or ALTER: its share may carry an intermediate
   name (#sql-alter-...), so the text is written under the table's own. */
void table_definition(THD *thd, TABLE *t, const LEX_CSTRING &db, const LEX_CSTRING &name,
                      const std::vector<vdb::ForeignKeyDef> &fks, vdb::TableDefinition *out) {
  TABLE_SHARE *s = t->s;
  out->set_database(db.str, db.length);
  out->set_name(name.str, name.length);
  const auto saved_name = s->table_name;
  s->table_name = Lex_ident_table(name);
  TABLE_LIST tl;
  tl.init_one_table(&db, &name, nullptr, TL_READ);
  tl.table = t;
  String text;
  if (!show_create_table(thd, &tl, &text, nullptr, WITHOUT_DB_NAME) && text.length() > 0)
    out->set_definition(text.ptr(), text.length());
  s->table_name = saved_name;
  MY_BITMAP *old = dbug_tmp_use_all_columns(t, &t->read_set);
  const ptrdiff_t defoff = s->default_values - t->record[0];
  for (uint i = 0; i < s->fields; i++) {
    Field *f = t->field[i];
    vdb::ColumnDef *c = out->add_columns();
    c->set_name(f->field_name.str, f->field_name.length);
    char tbuf[MAX_FIELD_WIDTH];
    String type(tbuf, sizeof(tbuf), system_charset_info);
    type.length(0);
    f->sql_type(type);
    if (type.length() > 0) c->set_type(type.ptr(), type.length());
    if (f->has_charset()) {
      c->set_charset(f->charset()->cs_name.str);
      c->set_collation(f->charset()->coll_name.str);
    } else if (f->charset() == &my_charset_bin && f->result_type() == STRING_RESULT) {
      c->set_charset("binary");
    }
    c->set_nullable(f->real_maybe_null());
    c->set_virtual_gen(!f->stored_in_db());
    c->set_timestamp(f->type() == MYSQL_TYPE_TIMESTAMP);
    c->set_float_(f->type() == MYSQL_TYPE_FLOAT || f->type() == MYSQL_TYPE_DOUBLE);
    c->set_auto_increment(f->flags & AUTO_INCREMENT_FLAG);
    if (!(f->flags & NO_DEFAULT_VALUE_FLAG) && f->default_value == nullptr && f->stored_in_db()) {
      c->set_has_default(true);
      f->move_field_offset(defoff);
      vdb_value_of(f, c->mutable_default_value());
      f->move_field_offset(-defoff);
    }
  }
  for (uint k = 0; k < s->keys; k++) {
    KEY *key = &t->key_info[k];
    vdb::IndexDef *ix = out->add_indexes();
    ix->set_name(key->name.str, key->name.length);
    ix->set_primary(k == s->primary_key);
    /* Hashes can be equal by chance: mariadbd compares the values itself. */
    const bool hashed = key->algorithm == HA_KEY_ALG_LONG_HASH;
    ix->set_unique((key->flags & HA_NOSAME) && !hashed);
    /* The declared columns behind the hidden hash column, for vdb-mariadb's
       engine: an IndexDef with only columns, in the bytes the libraries pass
       on unread. */
    if (hashed) {
      vdb::IndexDef real;
      for (const Field *f : vdb_hashed_fields(key)) real.add_columns(f->field_index);
      ix->set_engine(real.SerializeAsString());
    }
    ix->set_fulltext_or_spatial(key->algorithm == HA_KEY_ALG_FULLTEXT || key->algorithm == HA_KEY_ALG_RTREE);
    for (uint j = 0; j < key->user_defined_key_parts; j++) {
      ix->add_columns(key->key_part[j].fieldnr - 1);
      ix->add_part_lens(static_cast<uint32_t>(vdb_part_len(&key->key_part[j])));
      ix->add_collations(key->key_part[j].field->has_charset() ? key->key_part[j].field->charset()->coll_name.str : "");
    }
  }
  dbug_tmp_restore_column_map(&t->read_set, old);
  for (const auto &f : fks) *out->add_foreign_keys() = f;
}

/* Report an error the handler has no other way to show. */
void report(int code, const std::string &msg) { my_error(ER_GET_ERRMSG, MYF(0), code, msg.c_str(), "vdb_mariadb_storage"); }

}  // namespace

/* CREATE TABLE: refused for the intermediate table of a copying ALTER (D-45);
   otherwise the definition goes to the catalog of record. */
int ha_vdb_mariadb_storage::create(const char *name, TABLE *form, HA_CREATE_INFO *info) {
  const int e = create_in_catalog(name, form, info);
  /* mariadbd's own message has only the error number. */
  if (e == HA_ERR_VDB) report(e, err_msg);
  return e;
}

int ha_vdb_mariadb_storage::create_in_catalog(const char *name, TABLE *form, HA_CREATE_INFO *info) {
  THD *thd = ha_thd();
  std::string db, tname;
  split_path(name, &db, &tname);
  if (is_tmp_name(tname)) {
    err_msg =
        "VDB: this ALTER TABLE needs a table copy, which would move the whole Source table into the Delta; "
        "VDB refuses it (D-45)";
    return HA_ERR_VDB;
  }
  if (info->sequence || form->s->sequence) {
    err_msg = "VDB: sequences are not supported";
    return HA_ERR_VDB;
  }
  err_msg = unsupported(form);
  if (!err_msg.empty()) return HA_ERR_VDB;
  /* This handler was never opened, so it has no table yet; printing the
     definition asks it for the foreign keys. */
  change_table_ptr(form, form->s);
  if (!vdb_foreign_keys(form, {}, nullptr, info->alter_info, &fks, nullptr, &err_msg)) return HA_ERR_VDB;
  fks_known = true;
  vdb::Catalog m;
  m.set_kind(vdb::CATALOG_CREATE);
  table_definition(thd, form, {db.c_str(), db.size()}, {tname.c_str(), tname.size()}, fks, m.mutable_table());
  return send_catalog(thd, m, &err_msg);
}

/* DROP TABLE, through the handlerton: mariadbd does not open the table first.
   It also asks every engine about a table whose .frm file is missing, so a
   table the catalog does not know is ENOENT, not an error. */
int vdb_drop_table(handlerton *, const char *path) {
  std::string db, tname, msg;
  split_path(path, &db, &tname);
  if (is_tmp_name(tname)) return ENOENT;
  vdb::Catalog m;
  m.set_kind(vdb::CATALOG_DROP);
  m.mutable_table()->set_database(db);
  m.mutable_table()->set_name(tname);
  m.set_whole_database(thd_sql_command(current_thd) == SQLCOM_DROP_DB);
  uint32_t table = 0;
  const int e = send_catalog(current_thd, m, &msg, &table);
  if (e != 0) {
    /* mariadbd has its own message for a parent table. */
    if (e != HA_ERR_ROW_IS_REFERENCED) report(e, msg);
    return e;
  }
  return table == 0 ? ENOENT : 0;
}

int ha_vdb_mariadb_storage::delete_table(const char *name) { return vdb_drop_table(vdb_hton, name); }

int ha_vdb_mariadb_storage::rename_table(const char *from, const char *to) {
  std::string db, tname, ndb, nname;
  split_path(from, &db, &tname);
  split_path(to, &ndb, &nname);
  if (is_tmp_name(tname) || is_tmp_name(nname)) return 0;
  vdb::Catalog m;
  m.set_kind(vdb::CATALOG_RENAME);
  m.mutable_table()->set_database(db);
  m.mutable_table()->set_name(tname);
  m.set_new_database(ndb);
  m.set_new_name(nname);
  const int e = send_catalog(ha_thd(), m, &err_msg);
  if (e == HA_ERR_VDB) report(e, err_msg);  // as in create()
  return e;
}

/* TRUNCATE and DELETE without WHERE both detach the table from the Source
   (product doc 05 §1; Source scaling plan 07, B1), with the same call. The
   engine keeps them apart only where MySQL does: a DELETE rolls back with
   its transaction and keeps AUTO_INCREMENT. */
int ha_vdb_mariadb_storage::detach(vdb_proto::Op op, const google::protobuf::MessageLite &m,
                                 google::protobuf::MessageLite *reply) {
  if (const int e = begin(ha_thd())) return e;
  int err = 0;
  Vdb_conn *c = conn(&err);
  if (c == nullptr) return err;
  vdb::Error e;
  const int rc = c->call(op, m, reply, &e);
  vdb_bump(vdb_st_requests);
  return rc == 0 ? 0 : fail(rc, e);
}

int ha_vdb_mariadb_storage::truncate() {
  vdb::Truncate m;
  m.set_table(tid);
  const int e = detach(vdb_proto::OP_TRUNCATE, m, nullptr);
  if (e == HA_ERR_ROW_IS_REFERENCED) my_error(ER_TRUNCATE_ILLEGAL_FK, MYF(0), err_msg.c_str());
  return e;
}

/* mariadbd calls this only for a DELETE of every row; it reports the row count
   it read from info() just before as the affected rows. When the engine
   declines (foreign-key children to check or cascade), mariadbd deletes row by
   row. */
int ha_vdb_mariadb_storage::delete_all_rows() {
  vdb::DeleteAll m;
  m.set_table(tid);
  vdb::DeleteAllReply r;
  if (const int e = detach(vdb_proto::OP_DELETE_ALL, m, &r)) return e;
  return r.declined() ? HA_ERR_WRONG_COMMAND : 0;
}

namespace {
using Flags = alter_table_operations;
constexpr Flags kInstant = ALTER_COLUMN_DEFAULT | ALTER_ADD_FOREIGN_KEY | ALTER_DROP_FOREIGN_KEY | ALTER_RENAME_INDEX |
                           ALTER_CHANGE_INDEX_COMMENT | ALTER_CHANGE_CREATE_OPTION | ALTER_ADD_CHECK_CONSTRAINT |
                           ALTER_DROP_CHECK_CONSTRAINT | ALTER_INDEX_IGNORABILITY | ALTER_RENAME;
/* Changes that keep the Source's columns but reshape the Delta's rows. */
constexpr Flags kReshape = ALTER_ADD_NON_UNIQUE_NON_PRIM_INDEX | ALTER_DROP_NON_UNIQUE_NON_PRIM_INDEX |
                           ALTER_ADD_UNIQUE_INDEX | ALTER_DROP_UNIQUE_INDEX | ALTER_ADD_COLUMN | ALTER_DROP_COLUMN |
                           ALTER_VIRTUAL_COLUMN_ORDER | ALTER_STORED_COLUMN_ORDER | ALTER_VIRTUAL_GCOL_EXPR |
                           ALTER_COLUMN_VCOL | ALTER_INDEX_ORDER | ALTER_COLUMN_TYPE_CHANGE_BY_ENGINE;
/* Changes a client may not make on a table read from the Source (D-45). */
constexpr Flags kSourceOnly = ALTER_COLUMN_NAME | ALTER_STORED_COLUMN_TYPE | ALTER_VIRTUAL_COLUMN_TYPE |
                              ALTER_ADD_PK_INDEX | ALTER_DROP_PK_INDEX | ALTER_COLUMN_NULLABLE |
                              ALTER_COLUMN_NOT_NULLABLE | ALTER_COLUMN_INDEX_LENGTH | ALTER_STORED_GCOL_EXPR |
                              ALTER_COLUMN_OPTION | ALTER_COLUMN_COLUMN_FORMAT;

void kinds(Flags f, vdb::Alter *m) {
  using namespace vdb_proto::alter;
  if (f & ALTER_ADD_COLUMN) m->add_kinds(kAddColumn);
  if (f & ALTER_DROP_COLUMN) m->add_kinds(kDropColumn);
  if (f & (ALTER_ADD_NON_UNIQUE_NON_PRIM_INDEX | ALTER_ADD_UNIQUE_INDEX)) m->add_kinds(kAddIndex);
  if (f & (ALTER_DROP_NON_UNIQUE_NON_PRIM_INDEX | ALTER_DROP_UNIQUE_INDEX)) m->add_kinds(kDropIndex);
  if (f & ALTER_COLUMN_DEFAULT) m->add_kinds(kChangeDefault);
  if (f & ALTER_ADD_FOREIGN_KEY) m->add_kinds(kAddForeignKey);
  if (f & ALTER_DROP_FOREIGN_KEY) m->add_kinds(kDropForeignKey);
  if (f & ALTER_COLUMN_NAME) m->add_kinds(kRenameColumn);
  if (f & (ALTER_STORED_COLUMN_TYPE | ALTER_VIRTUAL_COLUMN_TYPE | ALTER_COLUMN_NULLABLE | ALTER_COLUMN_NOT_NULLABLE |
           ALTER_COLUMN_TYPE_CHANGE_BY_ENGINE))
    m->add_kinds(kChangeType);
  if (f & (ALTER_ADD_PK_INDEX | ALTER_DROP_PK_INDEX)) m->add_kinds(kChangeKey);
  if (f & ALTER_CHANGE_CREATE_OPTION) m->add_kinds(kOptions);
}

/* For each column of the new table: the old field it comes from, or null. */
std::vector<Field *> sources(TABLE *altered, Alter_inplace_info *ai) {
  std::vector<Field *> from(altered->s->fields, nullptr);
  List_iterator_fast<Create_field> it(ai->alter_info->create_list);
  for (size_t i = 0; const Create_field *cf = it++; i++)
    if (i < from.size()) from[i] = cf->field;
  return from;
}

/* The object an ALTER names: the first column or index added or dropped. */
std::string object_of(TABLE *old, TABLE *altered) {
  auto has_field = [](TABLE *t, const char *n) {
    for (uint i = 0; i < t->s->fields; i++)
      if (vdb_same_name(t->field[i]->field_name.str, n)) return true;
    return false;
  };
  auto has_key = [](TABLE *t, const char *n) {
    for (uint i = 0; i < t->s->keys; i++)
      if (vdb_same_name(t->key_info[i].name.str, n)) return true;
    return false;
  };
  for (uint i = 0; i < altered->s->fields; i++)
    if (!has_field(old, altered->field[i]->field_name.str)) return altered->field[i]->field_name.str;
  for (uint i = 0; i < old->s->fields; i++)
    if (!has_field(altered, old->field[i]->field_name.str)) return old->field[i]->field_name.str;
  for (uint i = 0; i < altered->s->keys; i++)
    if (!has_key(old, altered->key_info[i].name.str)) return altered->key_info[i].name.str;
  for (uint i = 0; i < old->s->keys; i++)
    if (!has_key(altered, old->key_info[i].name.str)) return old->key_info[i].name.str;
  return "";
}
}  // namespace

enum_alter_inplace_result ha_vdb_mariadb_storage::check_if_supported_inplace_alter(TABLE *altered,
                                                                                    Alter_inplace_info *ai) {
  const Flags f = ai->handler_flags;
  err_msg = unsupported(altered);
  if (!err_msg.empty()) {
    report(HA_ERR_VDB, err_msg);
    return HA_ALTER_ERROR;
  }
  if (f & ~(kInstant | kReshape | kSourceOnly)) return HA_ALTER_INPLACE_NOT_SUPPORTED;
  /* A new column whose default is an expression needs a value for every row. */
  const std::vector<Field *> from = sources(altered, ai);
  for (size_t i = 0; i < from.size(); i++)
    if (from[i] == nullptr && altered->field[i]->stored_in_db() && altered->field[i]->default_value != nullptr)
      return HA_ALTER_INPLACE_NOT_SUPPORTED;
  if (tid == 0 && begin(ha_thd()) != 0) return HA_ALTER_ERROR;
  if ((f & kSourceOnly) && mirrored && !vdb_is_control(ha_thd())) {
    err_msg =
        "VDB: renaming a column, changing its type or changing the primary key of a table read from the "
        "Source needs a table copy, which VDB refuses (D-45)";
    report(HA_ERR_VDB, err_msg);
    return HA_ALTER_ERROR;
  }
  convert = (f & (kReshape | kSourceOnly)) != 0;
  return convert ? HA_ALTER_INPLACE_NO_LOCK : HA_ALTER_INPLACE_INSTANT;
}

/* The catalog change first, so the conversion's images use the new layout. */
bool ha_vdb_mariadb_storage::prepare_inplace_alter_table(TABLE *altered, Alter_inplace_info *ai) {
  THD *thd = ha_thd();
  if (begin(thd) != 0) {
    report(HA_ERR_VDB, err_msg);
    return true;
  }
  int err = 0;
  Vdb_conn *c = conn(&err);
  if (c == nullptr) {
    report(err, err_msg);
    return true;
  }
  vdb::Alter m;
  m.set_table(tid);
  kinds(ai->handler_flags, &m);
  /* altered has a handler of its own, which SHOW CREATE TABLE's code asks for
     the foreign keys when it writes the new definition's text. */
  auto *next = static_cast<ha_vdb_mariadb_storage *>(altered->file);
  next->change_table_ptr(altered, altered->s);  // it was never opened, so it has no table yet
  std::string added;
  if (!vdb_foreign_keys(altered, fks, table, ai->alter_info, &next->fks, &added, &err_msg)) {
    report(HA_ERR_VDB, err_msg);
    return true;
  }
  next->fks_known = true;
  m.set_object(m.kinds_size() > 0 && m.kinds(0) == vdb_proto::alter::kAddForeignKey ? added
                                                                                   : object_of(table, altered));
  if (m.kinds_size() > 0 && m.kinds(0) == vdb_proto::alter::kDropForeignKey) {
    List_iterator_fast<Alter_drop> di(ai->alter_info->drop_list);
    while (const Alter_drop *d = di++)
      if (d->type == Alter_drop::FOREIGN_KEY) m.set_object(d->name.str, d->name.length);
  }
  table_definition(thd, altered, table_share->db, table_share->table_name, next->fks, m.mutable_table_def());
  m.set_statement(thd->query(), thd->query_length());
  vdb::AlterReply r;
  vdb::Error e;
  const int rc = c->call(vdb_proto::OP_ALTER, m, &r, &e);
  if (rc != 0) {
    const int code = fail(rc, e);
    report(code, err_msg);
    return true;
  }
  if (r.verdict() == vdb_proto::alter::kNeedsCopy) {
    report(HA_ERR_VDB, "VDB: " + r.message());
    return true;
  }
  return false;
}

/* Convert every Delta row from the old layout to the new one with MariaDB's
   own conversion rules (product doc 09 §5.1), and recompute its images. */
bool ha_vdb_mariadb_storage::inplace_alter_table(TABLE *altered, Alter_inplace_info *ai) {
  if (!convert) return false;
  int err = 0;
  Vdb_conn *c = conn(&err);
  if (c == nullptr) return true;
  vdb::AlterRows q;
  q.set_table(tid);
  vdb::ScanNextReply rows;
  vdb::Error e;
  if (c->call(vdb_proto::OP_ALTER_ROWS, q, &rows, &e) != 0) {
    report(HA_ERR_VDB, "VDB: " + e.message());
    return true;
  }
  const std::vector<uint32_t> saved = cols;
  cols.clear();
  for (uint i = 0; i < table->s->fields; i++) cols.push_back(i);
  const std::vector<Field *> from = sources(altered, ai);
  vdb::AlterPut put;
  put.set_table(tid);
  MY_BITMAP *oldw = dbug_tmp_use_all_columns(altered, &altered->write_set);
  MY_BITMAP *oldr = tmp_use_all_columns(altered, &altered->read_set);  // update_virtual_fields asks it
  const Vdb_carry_values carry(ha_thd());
  bool failed = false;
  for (const vdb::Row &row : rows.batch().rows()) {
    decode_row(row, table->record[0]);
    memcpy(altered->record[0], altered->s->default_values, altered->s->reclength);
    vdb::Row *out = put.add_rows();
    for (uint k = 0; k < altered->s->fields; k++) {
      Field *nf = altered->field[k];
      if (from[k] != nullptr) {
        vdb::Value v;
        vdb_value_of(from[k], &v);
        vdb_store_value(nf, v);
      }
    }
    /* Virtual columns, the hidden hash of a long UNIQUE key among them. */
    if (altered->vfield) altered->update_virtual_fields(altered->file, VCOL_UPDATE_FOR_WRITE);
    for (uint k = 0; k < altered->s->fields; k++) vdb_value_of(altered->field[k], out->add_values());
    vdb_images_of(altered, put.add_images());
    if (put.rows_size() >= 1000) {
      if (c->call(vdb_proto::OP_ALTER_PUT, put, nullptr, &e) != 0) {
        failed = true;  // the ALTER fails; send no more rows
        break;
      }
      put.clear_rows();
      put.clear_images();
    }
  }
  if (!failed && put.rows_size() > 0 && c->call(vdb_proto::OP_ALTER_PUT, put, nullptr, &e) != 0) failed = true;
  tmp_restore_column_map(&altered->read_set, oldr);
  dbug_tmp_restore_column_map(&altered->write_set, oldw);
  cols = saved;
  if (failed) {
    report(HA_ERR_VDB, "VDB: " + e.message());
    return true;
  }
  return false;
}

/* A failed ALTER is rolled back with its statement, through the handlerton. */
bool ha_vdb_mariadb_storage::commit_inplace_alter_table(TABLE *, Alter_inplace_info *, bool commit) {
  convert = false;
  return commit && vdb_commit_ddl(ha_thd()) != 0;
}

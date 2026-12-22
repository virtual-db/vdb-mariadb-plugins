/* fk.cc: foreign keys. MariaDB keeps no foreign keys itself: it asks the
   storage engine for them (SHOW CREATE TABLE, information_schema, and the
   checks of ALTER TABLE) and leaves the ones a CREATE or ALTER names in the
   statement's key list. vdb-mariadb holds them in the catalog of record; this
   file only carries them between the two, in the forms InnoDB uses
   (create_table_info_t::create_foreign_keys, dict_print_info_on_foreign_keys).
   Checks and cascades are vdb-mysql-engine's (internal/fk). */
#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "storage/ha_vdb.h"
#include "storage/vdb_util.h"

#include "field.h"
#include "mysql/service_thd_alloc.h"
#include "sql_alter.h"
#include "sql_class.h"
#include "sql_show.h"
#include "table.h"

namespace {

/* ForeignKeyDef's rules: 0 restrict, 1 no action, 2 cascade, 3 set null. */
uint32_t rule_of(enum_fk_option o) {
  switch (o) {
    case FK_OPTION_NO_ACTION:
      return 1;
    case FK_OPTION_CASCADE:
      return 2;
    case FK_OPTION_SET_NULL:
      return 3;
    default:
      return 0;
  }
}

enum_fk_option option_of(uint32_t r) {
  switch (r) {
    case 1:
      return FK_OPTION_NO_ACTION;
    case 2:
      return FK_OPTION_CASCADE;
    case 3:
      return FK_OPTION_SET_NULL;
    default:
      return FK_OPTION_RESTRICT;
  }
}

const char *rule_text(uint32_t r) {
  switch (r) {
    case 1:
      return "NO ACTION";
    case 2:
      return "CASCADE";
    case 3:
      return "SET NULL";
    default:
      return nullptr;
  }
}

int column_of(TABLE *t, const char *name) {
  for (uint i = 0; i < t->s->fields; i++)
    if (vdb_same_name(t->field[i]->field_name.str, name)) return static_cast<int>(i);
  return -1;
}

/* The child's supporting index: the first whose leading columns are these. */
void set_child_index(TABLE *t, vdb::ForeignKeyDef *f) {
  for (uint k = 0; k < t->s->keys; k++) {
    const KEY *key = &t->key_info[k];
    if (static_cast<int>(key->user_defined_key_parts) < f->columns_size()) continue;
    bool ok = true;
    for (int j = 0; j < f->columns_size(); j++)
      if (static_cast<uint32_t>(key->key_part[j].fieldnr) - 1 != f->columns(j)) ok = false;
    if (ok) {
      f->set_child_index(k);
      return;
    }
  }
}

/* The highest number in the names InnoDB generates: <table>_ibfk_<n>. */
unsigned long highest_number(const std::vector<vdb::ForeignKeyDef> &fks, const std::string &prefix) {
  unsigned long n = 0;
  for (const auto &f : fks)
    if (f.name().compare(0, prefix.size(), prefix) == 0)
      n = std::max(n, strtoul(f.name().c_str() + prefix.size(), nullptr, 10));
  return n;
}

}  // namespace

bool vdb_foreign_keys(TABLE *t, const std::vector<vdb::ForeignKeyDef> &old_fks, TABLE *old_table, Alter_info *ai,
                      std::vector<vdb::ForeignKeyDef> *out, std::string *added, std::string *err) {
  out->clear();
  if (ai == nullptr) return true;
  const std::string table_name(old_table ? old_table->s->table_name.str : t->s->table_name.str);
  for (const auto &f : old_fks) {
    bool dropped = false;
    List_iterator_fast<Alter_drop> di(ai->drop_list);
    while (const Alter_drop *d = di++)
      if (d->type == Alter_drop::FOREIGN_KEY && vdb_same_name(d->name.str, f.name().c_str())) dropped = true;
    if (dropped) continue;
    /* The columns may have moved or been renamed: find each by the
       statement's column list, which points at the old field. */
    vdb::ForeignKeyDef k = f;
    k.clear_columns();
    for (const uint32_t c : f.columns()) {
      int at = -1;
      List_iterator_fast<Create_field> ci(ai->create_list);
      for (int i = 0; const Create_field *cf = ci++; i++)
        if (cf->field != nullptr && old_table != nullptr && cf->field == old_table->field[c]) at = i;
      if (at < 0) {
        *err = "VDB: foreign key " + f.name() + " uses a column this ALTER TABLE removes";
        return false;
      }
      k.add_columns(static_cast<uint32_t>(at));
    }
    set_child_index(t, &k);
    out->push_back(k);
  }
  unsigned long number = highest_number(old_fks, table_name + "_ibfk_");
  List_iterator_fast<Key> ki(ai->key_list);
  while (Key *key = ki++) {
    if (key->type != Key::FOREIGN_KEY || key->old) continue;
    auto *fk = static_cast<Foreign_key *>(key);
    vdb::ForeignKeyDef f;
    if (fk->constraint_name.str != nullptr)
      f.set_name(fk->constraint_name.str, fk->constraint_name.length);
    else
      f.set_name(table_name + "_ibfk_" + std::to_string(++number));
    List_iterator_fast<Key_part_spec> cols(fk->columns);
    while (const Key_part_spec *c = cols++) {
      const int i = column_of(t, c->field_name.str);
      if (i < 0) {
        *err = "VDB: foreign key " + f.name() + " names a column that does not exist";
        return false;
      }
      f.add_columns(static_cast<uint32_t>(i));
    }
    const LEX_CSTRING db = fk->ref_db.str != nullptr ? fk->ref_db : LEX_CSTRING(old_table ? old_table->s->db : t->s->db);
    f.set_parent_db(db.str, db.length);
    f.set_parent_table(fk->ref_table.str, fk->ref_table.length);
    List_iterator_fast<Key_part_spec> refs(fk->ref_columns);
    while (const Key_part_spec *c = refs++) f.add_parent_columns(c->field_name.str, c->field_name.length);
    f.set_on_delete(rule_of(fk->delete_opt));
    f.set_on_update(rule_of(fk->update_opt));
    set_child_index(t, &f);
    if (added != nullptr && added->empty()) *added = f.name();
    out->push_back(f);
  }
  return true;
}

/* The clauses SHOW CREATE TABLE appends, as InnoDB writes them. */
char *ha_vdb_mariadb_storage::get_foreign_key_create_info() {
  if (!fks_known && begin(ha_thd()) != 0) return nullptr;
  if (fks.empty()) return nullptr;
  THD *thd = ha_thd();
  String s;
  s.set_charset(system_charset_info);
  const auto id = [&](const std::string &n) { append_identifier(thd, &s, n.c_str(), n.size()); };
  for (const auto &f : fks) {
    s.append(STRING_WITH_LEN(",\n  CONSTRAINT "));
    id(f.name());
    s.append(STRING_WITH_LEN(" FOREIGN KEY ("));
    for (int i = 0; i < f.columns_size(); i++) {
      if (i) s.append(STRING_WITH_LEN(", "));
      id(table->field[f.columns(i)]->field_name.str);
    }
    s.append(STRING_WITH_LEN(") REFERENCES "));
    if (!vdb_same_name(f.parent_db().c_str(), table_share->db.str)) {
      id(f.parent_db());
      s.append('.');
    }
    id(f.parent_table());
    s.append(STRING_WITH_LEN(" ("));
    for (int i = 0; i < f.parent_columns_size(); i++) {
      if (i) s.append(STRING_WITH_LEN(", "));
      id(f.parent_columns(i));
    }
    s.append(')');
    if (const char *r = rule_text(f.on_delete())) {
      s.append(STRING_WITH_LEN(" ON DELETE "));
      s.append(r, strlen(r));
    }
    if (const char *r = rule_text(f.on_update())) {
      s.append(STRING_WITH_LEN(" ON UPDATE "));
      s.append(r, strlen(r));
    }
  }
  return my_strndup(PSI_NOT_INSTRUMENTED, s.ptr(), s.length(), MYF(MY_WME));
}

void ha_vdb_mariadb_storage::free_foreign_key_create_info(char *str) { my_free(str); }

/* The keys as mariadbd's own structures, in the statement's memory. */
int ha_vdb_mariadb_storage::get_foreign_key_list(THD *thd, List<FOREIGN_KEY_INFO> *list) {
  if (!fks_known) {
    if (const int e = begin(thd)) return e;
  }
  const auto str = [thd](const std::string &n) {
    return thd_make_lex_string(thd, nullptr, n.c_str(), n.size(), 1);
  };
  for (const auto &f : fks) {
    /* FOREIGN_KEY_INFO has no operator new for a MEM_ROOT: allocate, then build it there. */
    void *mem = thd_alloc(thd, sizeof(FOREIGN_KEY_INFO));
    if (mem == nullptr) return HA_ERR_OUT_OF_MEM;
    auto *k = new (mem) FOREIGN_KEY_INFO();
    k->foreign_id = str(f.name());
    k->foreign_db = str(table_share->db.str);
    k->foreign_table = str(table_share->table_name.str);
    k->referenced_db = str(f.parent_db());
    k->referenced_table = str(f.parent_table());
    k->referenced_key_name = nullptr;
    k->update_method = option_of(f.on_update());
    k->delete_method = option_of(f.on_delete());
    for (int i = 0; i < f.columns_size(); i++) {
      k->foreign_fields.push_back(str(table->field[f.columns(i)]->field_name.str), thd->mem_root);
      if (table->field[f.columns(i)]->real_maybe_null()) k->set_nullable(thd, false, i, f.columns_size());
    }
    for (const auto &c : f.parent_columns()) k->referenced_fields.push_back(str(c), thd->mem_root);
    list->push_back(k, thd->mem_root);
  }
  return 0;
}

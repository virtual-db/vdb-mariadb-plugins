/* vdb_util.h: free helpers shared by the storage engine's files. */
#ifndef VDB_STORAGE_UTIL_H
#define VDB_STORAGE_UTIL_H

#include <string>
#include <vector>

#include "common/proto.h"

#include <my_global.h>
#include "sql_class.h"

#include "table.h"

class Alter_info;

/* While it lives, Field::store keeps values as they are (rows.cc). */
class Vdb_carry_values {
 public:
  explicit Vdb_carry_values(THD *t);
  ~Vdb_carry_values();
  Vdb_carry_values(const Vdb_carry_values &) = delete;
  Vdb_carry_values &operator=(const Vdb_carry_values &) = delete;

 private:
  THD *thd;
  sql_mode_t mode;
  enum_check_fields check;
  bool abort;
};

/* Whether two identifiers are the same to MariaDB (case does not count). */
inline bool vdb_same_name(const char *a, const char *b) {
  return system_charset_info->streq({a, strlen(a)}, {b, strlen(b)});
}

void vdb_store_value(Field *f, const vdb::Value &v);
void vdb_value_of(Field *f, vdb::Value *v);
void vdb_images_of(TABLE *t, vdb::Images *out);
size_t vdb_part_len(const KEY_PART_INFO *kp);
std::vector<Field *> vdb_hashed_fields(const KEY *k);

/* hton.cc: commits a catalog change at once. */
int vdb_commit_ddl(THD *thd);

/* fk.cc: the foreign keys a CREATE or ALTER leaves on table t: old_fks without
   the dropped ones, then the new ones, numbered as InnoDB numbers them. A new
   key's name goes to *added when it is not null. Returns false, with *err set,
   when a named column does not exist. */
bool vdb_foreign_keys(TABLE *t, const std::vector<vdb::ForeignKeyDef> &old_fks, TABLE *old_table, Alter_info *ai,
                      std::vector<vdb::ForeignKeyDef> *out, std::string *added, std::string *err);

#endif

/* images.cc: the image callback of D-86. When a foreign-key cascade writes
   child rows that mariadbd never sees, vdb-mariadb asks for their sort images:
   the child table is opened from its share into a private TABLE (never one
   the executor is using), each row is stored with Field::store and its
   images are built with MariaDB's own Field::sort_string. */
#include "storage/vdb_util.h"

#include "field.h"
#include "sql_base.h"
#include "table.h"
#include "table_cache.h"

void vdb_compute_images(THD *thd, const vdb::ImagesNeeded &q, vdb::ImagesReply *r) {
  const std::string &db = q.database(), &name = q.name();
  const LEX_CSTRING ldb = {db.c_str(), db.size()}, lname = {name.c_str(), name.size()};
  const auto refuse = [&] { r->mutable_error()->set_message("VDB could not open " + db + "." + name + " for a cascade"); };
  TABLE_LIST tl;
  tl.init_one_table(&ldb, &lname, nullptr, TL_READ);
  TABLE_SHARE *share = tdc_acquire_share(thd, &tl, GTS_TABLE);
  if (share == nullptr) {
    refuse();
    return;
  }
  TABLE tbl;
  if (open_table_from_share(thd, share, &lname, 0, EXTRA_RECORD, 0, &tbl, false) != OPEN_FRM_OK) {
    tdc_release_share(share);
    refuse();
    return;
  }
  {
    const Vdb_carry_values carry(thd);
    MY_BITMAP *old = dbug_tmp_use_all_columns(&tbl, &tbl.write_set);
    for (const vdb::Row &row : q.rows()) {
      memcpy(tbl.record[0], share->default_values, share->reclength);
      for (int i = 0; i < row.values_size() && i < static_cast<int>(share->fields); i++)
        vdb_store_value(tbl.field[i], row.values(i));
      vdb_images_of(&tbl, r->add_rows());
    }
    dbug_tmp_restore_column_map(&tbl.write_set, old);
  }
  closefrm(&tbl);
  tdc_release_share(share);
}

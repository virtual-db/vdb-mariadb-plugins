/* keys.cc: keys and sort images (product doc 06, D-38). An image is built
   with MariaDB's own Field::sort_string, padded as filesort pads it, with a
   NULL marker byte for nullable parts; every part has a fixed width, so the
   image of a key prefix is a prefix of the image of the full key. The raw
   form sent to vdb-mariadb for Source SQL is each part's text value. */
#include <algorithm>
#include <cstring>

#include "storage/ha_vdb.h"
#include "storage/vdb_util.h"

#include "field.h"
#include "key.h"
#include "table.h"

namespace {

/* The width of one key part's image, without the NULL marker: what filesort
   gives the field, except that a BLOB or TEXT gets a fixed 1024 bytes. */
size_t part_width(const Field *f) {
  if (f->flags & BLOB_FLAG) return 1024;
  const CHARSET_INFO *cs = f->sort_charset();
  const size_t n = f->sort_length();
  return use_strnxfrm(cs) ? cs->strnxfrmlen(n) : n;
}

void append_part(std::string *out, Field *f) {
  const size_t w = part_width(f);
  if (f->real_maybe_null()) {
    if (f->is_real_null()) {
      out->push_back('\0');
      out->append(w, '\0');
      return;
    }
    out->push_back('\1');
  }
  const size_t at = out->size();
  out->resize(at + w, '\0');
  f->sort_string(reinterpret_cast<uchar *>(out->data() + at), w);
}

}  // namespace

/* Width of each key part's image, for the catalog (part_lens). */
size_t vdb_part_len(const KEY_PART_INFO *kp) { return (kp->field->real_maybe_null() ? 1 : 0) + part_width(kp->field); }

std::string ha_vdb_mariadb_storage::key_image(uint idx, const uchar *rec, uint parts) {
  std::string out;
  KEY *k = &table->key_info[idx];
  const ptrdiff_t off = rec - table->record[0];
  MY_BITMAP *old = dbug_tmp_use_all_columns(table, &table->read_set);
  for (uint i = 0; i < parts && i < k->user_defined_key_parts; i++) {
    Field *f = k->key_part[i].field;
    f->move_field_offset(off);
    append_part(&out, f);
    f->move_field_offset(-off);
  }
  dbug_tmp_restore_column_map(&table->read_set, old);
  return out;
}

/* The image of every index of a row, by index number. */
void ha_vdb_mariadb_storage::row_images(const uchar *rec, vdb::Images *out) {
  for (uint k = 0; k < table->s->keys; k++)
    out->add_images(key_image(k, rec, table->key_info[k].user_defined_key_parts));
}

/* The raw form of a key: each part's text value. */
std::string ha_vdb_mariadb_storage::key_raw(uint idx, const uchar *rec, uint parts) {
  KEY *k = &table->key_info[idx];
  std::vector<Field *> fs;
  for (uint i = 0; i < parts && i < k->user_defined_key_parts; i++) fs.push_back(k->key_part[i].field);
  return raw_of(rec, fs);
}

/* The declared columns of a UNIQUE key on a long column. mariadbd keeps their
   key parts in front of the hidden hash column's. */
std::vector<Field *> vdb_hashed_fields(const KEY *k) {
  const uint n = fields_in_hash_keyinfo(const_cast<KEY *>(k));
  std::vector<Field *> fs;
  for (const KEY_PART_INFO *p = k->key_part - n; p < k->key_part; p++) fs.push_back(p->field);
  return fs;
}

std::string ha_vdb_mariadb_storage::raw_of(const uchar *rec, const std::vector<Field *> &fs) {
  vdb::Row r;
  encode_fields(rec, fs, &r);
  std::string out;
  for (const auto &v : r.values()) {
    if (v.null())
      vdb_proto::put_null(&out);
    else
      vdb_proto::put_value(&out, v.b());
  }
  return out;
}

/* How many key parts a key_part_map uses, and the key's length. */
uint ha_vdb_mariadb_storage::parts_of(uint idx, key_part_map kpm, const uchar *, uint *key_len) {
  *key_len = calculate_key_len(table, idx, nullptr, kpm);
  KEY *k = &table->key_info[idx];
  uint used = 0, n = 0;
  for (uint i = 0; i < k->user_defined_key_parts && used < *key_len; i++, n++) used += k->key_part[i].store_length;
  return n;
}

/* A key from MySQL's key buffer: restored into the scratch record, then its
   raw values and image. */
void ha_vdb_mariadb_storage::make_range_key(uint idx, const uchar *key, uint key_len, uint parts, vdb::Key *out) {
  // A LIKE range's bounds are padded past the column's length: restoring one
  // must not warn the client.
  const Vdb_carry_values carry(ha_thd());
  key_restore(scratch.get(), key, &table->key_info[idx], key_len);
  out->set_raw(key_raw(idx, scratch.get(), parts));
  out->set_image(key_image(idx, scratch.get(), parts));
}

/* Whether a Source row is hidden by a collation-equal Delta key (doc 03 §2.4). */
bool ha_vdb_mariadb_storage::shadowed(const uchar *rec) {
  if (shadows.empty() || identity == MAX_KEY) return false;
  const std::string img = key_image(identity, rec, table->key_info[identity].user_defined_key_parts);
  return std::binary_search(shadows.begin(), shadows.end(), img);
}

/* The images of every index of the row in t->record[0]. */
void vdb_images_of(TABLE *t, vdb::Images *out) {
  MY_BITMAP *old = dbug_tmp_use_all_columns(t, &t->read_set);
  for (uint k = 0; k < t->s->keys; k++) {
    std::string img;
    KEY *key = &t->key_info[k];
    for (uint i = 0; i < key->user_defined_key_parts; i++) append_part(&img, key->key_part[i].field);
    out->add_images(img);
  }
  dbug_tmp_restore_column_map(&t->read_set, old);
}

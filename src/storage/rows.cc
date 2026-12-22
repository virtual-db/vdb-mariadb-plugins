/* rows.cc: value conversion (product doc 04 §3). Values travel in MySQL's
   text form and are converted with MariaDB's own Field::val_str and
   Field::store; TIMESTAMP values travel as Unix time with fractions, so the
   session's time zone never makes them ambiguous. */
#include <cstdlib>
#include <cstring>

#include "storage/ha_vdb.h"
#include "storage/vdb_util.h"

#include "field.h"
#include "table.h"
#include "sql_string.h"

namespace {

/* A TIMESTAMP on the wire: "1700000000.123456". */
struct Unix_time {
  my_time_t sec = 0;
  ulong usec = 0;
};

Unix_time parse_unix(const std::string &s) {
  Unix_time tv;
  const char *p = s.c_str();
  char *end = nullptr;
  tv.sec = strtoll(p, &end, 10);
  if (end && *end == '.') {
    ulong us = 0;
    int digits = 0;
    for (const char *q = end + 1; *q >= '0' && *q <= '9' && digits < 6; q++, digits++) us = us * 10 + (*q - '0');
    for (; digits < 6; digits++) us *= 10;
    tv.usec = us;
  }
  return tv;
}

void put_timestamp(const Field *f, vdb::Value *v) {
  ulong usec = 0;
  const my_time_t sec = f->get_timestamp(&usec);
  char b[48];
  const int n = snprintf(b, sizeof(b), "%lld.%06lu", static_cast<long long>(sec), usec);
  v->set_b(b, n);
}

}  // namespace

/* Field::store applies the session's sql_mode: under NO_ZERO_IN_DATE it would
   turn a stored 2020-00-01 into a zero date, and in strict mode raise an error
   for a value the Source holds. A value that is only being carried is stored as
   it is, without warnings. */
Vdb_carry_values::Vdb_carry_values(THD *t)
    : thd(t), mode(t->variables.sql_mode), check(t->count_cuted_fields), abort(t->abort_on_warning) {
  thd->variables.sql_mode = MODE_INVALID_DATES;
  thd->count_cuted_fields = CHECK_FIELD_IGNORE;
  thd->abort_on_warning = false;
}
Vdb_carry_values::~Vdb_carry_values() {
  thd->variables.sql_mode = mode;
  thd->count_cuted_fields = check;
  thd->abort_on_warning = abort;
}

/* Store one batch row into buf: the values are in the order of cols. */
int ha_vdb_mariadb_storage::decode_row(const vdb::Row &row, uchar *buf) {
  const Vdb_carry_values carry(ha_thd());
  memcpy(buf, table->s->default_values, table->s->null_bytes);
  const ptrdiff_t off = buf - table->record[0];
  MY_BITMAP *old = dbug_tmp_use_all_columns(table, &table->write_set);
  for (int i = 0; i < row.values_size() && i < static_cast<int>(cols.size()); i++) {
    Field *f = table->field[cols[i]];
    const vdb::Value &v = row.values(i);
    f->move_field_offset(off);
    if (v.null()) {
      f->set_null();
    } else {
      f->set_notnull();
      if (f->type() == MYSQL_TYPE_TIMESTAMP) {
        const Unix_time tv = parse_unix(v.b());
        f->store_timestamp(tv.sec, tv.usec);
      } else {
        if (f->flags & BLOB_FLAG)
          store_blob(static_cast<Field_blob *>(f), v.b(), buf, cols[i]);
        else
          f->store(v.b().data(), v.b().size(), f->charset());
      }
    }
    f->move_field_offset(-off);
  }
  dbug_tmp_restore_column_map(&table->write_set, old);
  vdb_bump(vdb_st_rows_received);
  return 0;
}

/* A record holds only a pointer to a BLOB, TEXT or JSON value. The values
   of decoded rows live here, one per record buffer and field, until the next
   row is decoded into the same buffer. The buffer the Field object owns is
   never used: it can hold the value of a row mariadbd is about to write
   (REPLACE reads the conflicting row while record[0] holds the new one). The
   duplicate check of a UNIQUE key on a long column reads into record[0]
   itself, and mariadbd then puts the new row's pointers back, so its rows
   have storage of their own. */
std::string &ha_vdb_mariadb_storage::blob_slot(const uchar *buf, uint32_t field) {
  const bool check = active_index < table->s->keys && table->key_info[active_index].algorithm == HA_KEY_ALG_LONG_HASH;
  std::vector<std::string> &slots = check ? check_blobs : blob_store[buf];
  if (slots.size() <= field) slots.resize(table->s->fields);
  return slots[field];
}

void ha_vdb_mariadb_storage::store_blob(Field_blob *b, const std::string &v, const uchar *buf, uint32_t field) {
  if (b->compression_method() != nullptr) {
    /* The record holds the compressed form, which only store() makes. */
    b->swap_value_and_read_value();
    b->store(v.data(), v.size(), b->charset());
    keep_blob(b, buf, field);
    b->swap_value_and_read_value();
    return;
  }
  std::string &slot = blob_slot(buf, field);
  slot = v;
  b->set_ptr(static_cast<uint32>(slot.size()), reinterpret_cast<uchar *>(slot.data()));
}

/* Give the record in buf its own copy of the value it points to. */
void ha_vdb_mariadb_storage::keep_blob(Field_blob *b, const uchar *buf, uint32_t field) {
  const uint32 len = b->get_length();
  std::string copy(reinterpret_cast<const char *>(b->get_ptr()), len);
  std::string &slot = blob_slot(buf, field);
  slot = std::move(copy);
  b->set_ptr(len, reinterpret_cast<uchar *>(slot.data()));
}

/* Copy a row decode_row stored in another buffer into buf: the null bytes
   and the requested columns, the same bytes decode_row would have written.
   A NULL column's bytes are left as they are, as decode_row leaves them:
   the head buffer's bytes there were never written. A BLOB,
   TEXT or JSON value gets buf's own copy, so it lives as long as one
   decoded into buf directly (keep_blob). */
void ha_vdb_mariadb_storage::copy_row(const uchar *from, uchar *buf) {
  memcpy(buf, from, table->s->null_bytes);
  const ptrdiff_t off = buf - table->record[0];
  for (const uint32_t c : cols) {
    Field *f = table->field[c];
    if (f->is_real_null(off)) continue;
    const size_t at = f->offset(table->record[0]);
    memcpy(buf + at, from + at, f->pack_length());
    if ((f->flags & BLOB_FLAG)) {
      f->move_field_offset(off);
      keep_blob(static_cast<Field_blob *>(f), buf, c);
      f->move_field_offset(-off);
    }
  }
}

/* Encode fields of a record as text values. */
void ha_vdb_mariadb_storage::encode_fields(const uchar *rec, const std::vector<Field *> &fs, vdb::Row *out) {
  const ptrdiff_t off = rec - table->record[0];
  MY_BITMAP *old = dbug_tmp_use_all_columns(table, &table->read_set);
  char tmp[MAX_FIELD_WIDTH];
  for (Field *f : fs) {
    vdb::Value *v = out->add_values();
    f->move_field_offset(off);
    if (f->is_real_null()) {
      v->set_null(true);
    } else if (f->type() == MYSQL_TYPE_TIMESTAMP) {
      put_timestamp(f, v);
    } else {
      String s(tmp, sizeof(tmp), f->charset());
      String *r = f->val_str(&s);
      v->set_b(r->ptr(), r->length());
    }
    f->move_field_offset(-off);
  }
  dbug_tmp_restore_column_map(&table->read_set, old);
}

/* Every column of a record, in definition order (the Delta holds whole rows). */
void ha_vdb_mariadb_storage::encode_row(const uchar *rec, vdb::Row *out) {
  const std::vector<Field *> all(table->field, table->field + table->s->fields);
  encode_fields(rec, all, out);
  vdb_bump(vdb_st_rows_sent);
}

/* Free forms for tables other than the handler's own (ALTER conversion,
   cascade images): they work on the fields where they point. */
void vdb_store_value(Field *f, const vdb::Value &v) {
  if (v.null()) {
    f->set_null();
    return;
  }
  f->set_notnull();
  if (f->type() == MYSQL_TYPE_TIMESTAMP) {
    const Unix_time tv = parse_unix(v.b());
    f->store_timestamp(tv.sec, tv.usec);
  } else {
    f->store(v.b().data(), v.b().size(), f->charset());
  }
}

void vdb_value_of(Field *f, vdb::Value *v) {
  if (f->is_real_null()) {
    v->set_null(true);
    return;
  }
  if (f->type() == MYSQL_TYPE_TIMESTAMP) {
    put_timestamp(f, v);
    return;
  }
  char tmp[MAX_FIELD_WIDTH];
  String s(tmp, sizeof(tmp), f->charset());
  String *r = f->val_str(&s);
  v->set_b(r->ptr(), r->length());
}

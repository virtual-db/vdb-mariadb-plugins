/* mrr.cc: VDB's own multi-range read for Batched Key Access (doc 03 §2.2):
   one Lookup per join buffer of keys, each row tagged with the key it
   answers. Range scans keep MariaDB's default implementation. */
#include "storage/ha_vdb.h"

#include "table.h"

ha_rows ha_vdb_mariadb_storage::multi_range_read_info(uint keyno, uint n_ranges, uint keys, uint key_parts, uint *bufsz,
                                                      uint *flags, Cost_estimate *cost) {
  const ha_rows r = handler::multi_range_read_info(keyno, n_ranges, keys, key_parts, bufsz, flags, cost);
  *flags &= ~(HA_MRR_USE_DEFAULT_IMPL | HA_MRR_SORTED);
  return r;
}

int ha_vdb_mariadb_storage::multi_range_read_init(RANGE_SEQ_IF *seq, void *seq_init_param, uint n_ranges, uint mode,
                                                  HANDLER_BUFFER *buf) {
  if (mode & (HA_MRR_USE_DEFAULT_IMPL | HA_MRR_SORTED)) {
    mrr_own = false;
    return handler::multi_range_read_init(seq, seq_init_param, n_ranges, mode, buf);
  }
  mrr_own = true;
  mrr_ptrs.clear();
  std::vector<vdb::Key> keys;
  range_seq_t it = seq->init(seq_init_param, n_ranges, mode);
  KEY_MULTI_RANGE range{};
  while (!seq->next(it, &range)) {
    uint len = 0;
    const uint parts = parts_of(active_index, range.start_key.keypart_map, range.start_key.key, &len);
    vdb::Key k;
    make_range_key(active_index, range.start_key.key, len, parts, &k);
    keys.push_back(k);
    mrr_ptrs.push_back(range.ptr);
  }
  if (keys.empty()) {
    scan_close();
    merged.clear();
    return 0;
  }
  return lookup(active_index, keys, nullptr);
}

int ha_vdb_mariadb_storage::multi_range_read_next(range_id_t *range_info) {
  if (!mrr_own) return handler::multi_range_read_next(range_info);
  const int e = next_unordered(table->record[0]);
  if (e == 0 && range_info && last_keyidx < mrr_ptrs.size()) *range_info = mrr_ptrs[last_keyidx];
  return e;
}

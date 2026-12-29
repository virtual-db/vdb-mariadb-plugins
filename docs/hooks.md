# Hooks

Which file implements each MariaDB hook.

| File | Hooks |
|---|---|
| `storage/ha_vdb.cc` | `open`, `close`, `table_flags`, `index_flags`, `extra`, `reset`, `external_lock`, `start_stmt`, `store_lock`, `get_error_message` |
| `storage/hton.cc` | `commit`, `rollback`, savepoints, `start_consistent_snapshot`, `close_connection`, `kill_query` |
| `storage/scan.cc`, `storage/interleave.cc` | Table and index reads; the ordered merge of the Source and Delta cursors |
| `storage/mrr.cc` | Multi-range read |
| `storage/rows.cc`, `storage/keys.cc`, `storage/images.cc` | Value conversion, key formats and sort images, sort images for cascaded rows |
| `storage/cond.cc` | Condition pushdown, with its own renderer |
| `storage/write.cc` | Row writes, bulk inserts, updates and deletes, `get_auto_increment` |
| `storage/ddl.cc` | `create`, the handlerton's `drop_table`, `rename_table`, `truncate`, `delete_all_rows`, in-place `ALTER TABLE` |
| `storage/fk.cc` | Foreign keys: from a statement to the catalog, and back for `SHOW CREATE TABLE` and `information_schema` |
| `storage/stats.cc` | `info`, `records_in_range`, costs |
| `auth/relay.cc`, `auth/rsa.cc` | Both login plug-ins; the RSA key pair for a full authentication without TLS |
| `statements/query.cc`, `statements/scan.cc` | `MYSQL_AUDIT_GENERAL_LOG`: before the statement is parsed |
| `statements/status.cc` | `MYSQL_AUDIT_GENERAL_STATUS`: after it ended |

## Where MariaDB differs from MySQL

- **No parse hook.** The audit event `GENERAL_LOG` comes before parsing with the packet's text, so the statements
  plug-in finds the statements itself (`scan.cc`), blanks `ENGINE` clauses in place, and puts a `SIGNAL` in the place of
  a refused statement. `enforce_storage_engine` is set per statement, because it would also refuse temporary tables.
- **Statements inside stored programs and prepared statements** do not pass that event with their own text. An `ENGINE`
  clause there is refused by `mariadbd`; DDL inside a stored program is not recorded.
- **Foreign keys belong to the storage engine.** `mariadbd` neither stores nor checks them. The catalog of record holds
  them, and the engine refuses DDL that would break one (`CheckParents` in `vdb-mysql-engine/internal/engine`).
- **DDL is not one transaction.** Each catalog change is committed at once (`vdb_commit_ddl`): `CREATE TABLE ... SELECT`
  opens the table it has just created, and a table already dropped stays dropped when the next one fails.
- **`end_bulk_insert`'s error** is reported from `my_errno`, not from the return value.
- **A handler `mariadbd` made only to create or alter a table was never opened** and has no `table` until
  `change_table_ptr`.
- **View, routine and trigger DDL** is recorded after the client has its OK, so another session may see it a moment
  later.
- **A `UNIQUE` key on a long column is an index on a hidden hash column** (`DB_ROW_HASH_n`). `mariadbd` checks such a key
  itself, by reading the index into `record[0]` while that holds the row to write. The Delta is asked by the hash and the
  Source by the row's own values (`source_columns` in the protocol), and the rows read have BLOB storage of their own.

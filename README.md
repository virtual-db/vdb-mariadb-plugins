# vdb-mariadb-plugins

The C++ half of VDB for MariaDB: `vdb.so`, four plug-ins loaded into an unmodified `mariadbd` 11.8, and the scripts
that build `mariadbd` from source so the plug-ins match it exactly. In development: nothing is released.

| Plug-in | Type | Does |
|---|---|---|
| `vdb_mariadb_storage` | Storage engine | Every table: reads, writes, transactions, DDL forwarded to `vdb-mariadb` |
| `vdb_mariadb_auth` | Authentication | Log in with Source credentials, `caching_sha2_password` clients |
| `vdb_mariadb_auth_native` | Authentication | The same for `mysql_native_password` clients |
| `vdb_mariadb_statements` | Audit | Takes `ENGINE=` out of `CREATE TABLE`, refuses what VDB does not support, records view, routine and trigger DDL, emits statement events |

Every decision lives in Go (`vdb-mysql-engine`, `vdb-core`): the C++ calls MariaDB's own functions, moves bytes over the
plug-in protocol, and applies the answers. `docs/hooks.md` says which file implements which hook, and where MariaDB
differs from MySQL.

## Build

```sh
build/dev.sh server   # once: fetch, configure and build mariadbd (resumable)
build/dev.sh plugin   # after a change in src/: rebuild vdb.so only
build/dev.sh dist     # wrap the installed prefix as the image vdb-mariadb-plugins:dev (used by vdb-mariadb)
```

See `docs/building.md`.

## Licence

GPLv2 (`COPYING`), because `vdb.so` is built against MariaDB's server headers. The source offer for a shipped
`mariadbd` is in `docs/source-offer.md`. Counsel's review of the whole structure is a condition of a first release
(`vdb-mariadb/docs/product-plan.md`, Q-08). MariaDB is a trademark of MariaDB plc.

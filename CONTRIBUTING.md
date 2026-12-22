# Contributing to vdb-mariadb-plugins

> [!IMPORTANT]
> ### Public Contributions Are Not Yet Open
>
> VirtualDB is not currently accepting public pull requests. Please open an issue instead.

## What belongs here

Only the C++ plug-ins (`src/`) and the scripts that build `mariadbd` with them (`build/`, `Dockerfile`). Logic that
decides anything belongs in `vdb-mysql-engine` or `vdb-core`; the C++ calls MariaDB's functions and forwards results.

## Rules

- One file per concern, with a header comment saying what it does and which plan section it implements.
- `.clang-format` (Google); no exceptions; errors are `HA_ERR_*` and `CR_*` codes.
- Include this repository's headers by their path in `src/` (`#include "common/conn.h"`).
- No C++ unit tests: behaviour is tested against a real Source by `vdb-mariadb/trial/run.sh`.
- `src/common/vdb.proto` is a copy of `vdb-mysql-engine/protocol/vdb.proto`; change it there and copy it here.
- Many of MariaDB's server types have no `operator new` for a `MEM_ROOT`: `new (thd->mem_root) T` then builds the
  object on top of the memory root itself. Check, and otherwise use `thd_alloc` and placement `new`.

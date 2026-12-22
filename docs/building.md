# Building

`build/build.sh` is the one build script, used by the `Dockerfile` and by `build/dev.sh`:

| Step | Does |
|---|---|
| `fetch [release]` | Downloads the release's source tarball named in `mariadb-releases.txt` (the first line when none is given) and verifies its SHA-256 |
| `configure` | `cmake` with `build/cmake.options` |
| `server` | Builds `mariadbd`, the client tools and the server plug-ins |
| `plugin` | Copies `src/` to `storage/vdb`, re-runs `cmake`, builds `vdb.so` only |
| `install` | Installs into `/usr/local/mariadb`, without tests, headers and debug information |

`build/toolchain.sh` installs the compilers and build dependencies. MariaDB bundles no protobuf, so `protoc` and
`libprotobuf-lite` come from the distribution; the runtime image needs `libprotobuf-lite` and `pcre2`.

`build/dev.sh` keeps the source tree and build directory in the Docker volume `vdb-mariadb-work`, so a build that stops
resumes. `JOBS` sets the parallelism. After a change to `build/toolchain.sh` or `build/cmake.options`, remove the
volume and run `build/dev.sh server` again.

On an Apple silicon Mac with `JOBS=5` the first server build took 8 minutes, and `plugin` takes well under one.

## A new release

`vdb.so` loads only into the release it was built with. Before another release becomes the first line of
`mariadb-releases.txt`:

1. Prove its collations and add the result to `vdb-mysql-engine/internal/collations/proven-mariadb.yaml`. The image
   build of `vdb-mariadb` fails for a release without an entry.
2. Run `vdb-mariadb/trial/run.sh`.

There is no CI yet.

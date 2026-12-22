#!/usr/bin/env bash
# build.sh: builds MariaDB Server from source with vdb.so.
#
# Usage: build.sh <step> [release]
#   fetch     download the release's source tarball, verify its SHA-256, extract to $SRC
#   configure run cmake with build/cmake.options (plus a Debug build when VARIANT=debug)
#   server    build mariadbd, the client tools and the server plug-ins (everything but vdb.so)
#   plugin    copy src/ to storage/vdb, re-run cmake, build vdb.so only
#   install   install into /usr/local/mariadb and remove what VDB does not ship
#
# Environment: SRC (source tree, default /work/mariadb), BLD (build dir, default /work/build),
# VDB_SRC (this repository's src/, default /vdb/src), VARIANT (release or debug), JOBS.
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="${SRC:-/work/mariadb}"
BLD="${BLD:-/work/build}"
VDB_SRC="${VDB_SRC:-/vdb/src}"
VARIANT="${VARIANT:-release}"
JOBS="${JOBS:-$(nproc)}"
CACHE="${CACHE:-/cache}"

release_line() {
  local want="${1:-}"
  grep -v '^#' "$HERE/mariadb-releases.txt" | awk -v v="$want" 'NF==3 && (v=="" || $1==v) {print; exit}'
}

step="${1:?step required}"
release="${2:-}"

case "$step" in
fetch)
  read -r ver url sha < <(release_line "$release")
  [ -n "${ver:-}" ] || { echo "build.sh: release ${release:-default} not in mariadb-releases.txt" >&2; exit 1; }
  mkdir -p "$CACHE" "$SRC"
  tarball="$CACHE/mariadb-$ver.tar.gz"
  if [ ! -f "$tarball" ] || ! echo "$sha  $tarball" | sha256sum -c --quiet -; then
    curl -fsSL -o "$tarball.part" "$url"
    mv "$tarball.part" "$tarball"
  fi
  echo "$sha  $tarball" | sha256sum -c -
  tar xzf "$tarball" -C "$SRC" --strip-components=1
  echo "$ver" > "$SRC/.vdb-release"
  ;;
configure)
  mkdir -p "$BLD"
  mapfile -t opts < <(grep -v '^#' "$HERE/cmake.options" | sed '/^$/d')
  [ "$VARIANT" = debug ] && opts+=("-DCMAKE_BUILD_TYPE=Debug")
  cmake -S "$SRC" -B "$BLD" "${opts[@]}"
  ;;
server)
  # A parallel compile can run out of memory on small build machines; the
  # retry continues the same build directory one file at a time.
  cmake --build "$BLD" -j "$JOBS" || cmake --build "$BLD" -j 1
  ;;
plugin)
  rm -rf "$SRC/storage/vdb"
  cp -a "$VDB_SRC" "$SRC/storage/vdb"
  cmake "$BLD" -DVDB_WERROR="${VDB_WERROR:-OFF}" >/dev/null
  cmake --build "$BLD" -j "$JOBS" --target vdb -- -k
  ;;
install)
  DESTDIR="${DESTDIR:-}" cmake --install "$BLD"
  prefix="${DESTDIR:-}/usr/local/mariadb"
  rm -rf "$prefix/mariadb-test" "$prefix/mysql-test" "$prefix/include" "$prefix/man" "$prefix/docs" \
         "$prefix/sql-bench" "$prefix/share/aclocal" "$prefix/lib/pkgconfig"
  find "$prefix/lib" -name '*.a' -delete
  # Test programs, table repair tools and wrappers: VDB runs none of them.
  rm -f "$prefix"/bin/*test* "$prefix"/bin/*slap "$prefix"/bin/myisam* "$prefix"/bin/aria_* \
        "$prefix"/bin/*d_multi "$prefix"/bin/*d*_safe* "$prefix"/bin/*dumpslow "$prefix"/bin/*_config
  ( cd "$prefix/lib/plugin" && rm -f ./*test* ./*example* ./*_mock* ./qa_auth_* ./adt_null.so \
      ./mypluglib.so ./debug_key_management.so ./type_mysql_timestamp.so )
  find "$prefix/bin" "$prefix/lib" -type f | while read -r f; do
    if [ "$(head -c 4 "$f" | od -An -c | tr -d ' ')" = "177ELF" ]; then strip --strip-debug "$f"; fi
  done
  mkdir -p "$prefix/share/vdb"
  cat "$SRC/.vdb-release" > "$prefix/share/vdb/release"
  ;;
*)
  echo "build.sh: unknown step $step" >&2; exit 1 ;;
esac

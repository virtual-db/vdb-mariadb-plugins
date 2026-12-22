#!/usr/bin/env bash
# dev.sh: local development builds in a persistent container. The source tree
# and build directory live in a Docker volume, so a build that runs out of
# memory resumes where it stopped instead of starting over.
#
#   build/dev.sh server   fetch, configure and build mariadbd (resumable)
#   build/dev.sh plugin   rebuild vdb.so from src/ only
#   build/dev.sh dist     install and wrap in the image vdb-mariadb-plugins:dev
#   build/dev.sh shell    a shell in the build container
set -euo pipefail
cd "$(dirname "$0")/.."
VOL=vdb-mariadb-work
JOBS="${JOBS:-3}"
# The toolchain image is tagged with its recipe, so an unchanged one needs no registry.
IMAGE="vdb-mariadb-plugins:toolchain-$(cat Dockerfile build/toolchain.sh | shasum -a 256 | cut -c1-12)"
docker image inspect "$IMAGE" >/dev/null 2>&1 || docker build -q --target toolchain -t "$IMAGE" . >/dev/null
docker volume create "$VOL" >/dev/null
run() {
  docker run --rm -v "$VOL":/work -v "$HOME/.cache/vdb":/cache -v "$PWD/build":/vdb/build:ro \
    -v "$PWD/src":/vdb/src:ro -e JOBS="$JOBS" -e VDB_WERROR="${VDB_WERROR:-OFF}" "$IMAGE" bash -c "$1"
}
case "${1:-server}" in
server)
  run 'set -e
    [ -f /work/mariadb/.vdb-release ] || /vdb/build/build.sh fetch
    [ -f /work/build/Makefile ] || /vdb/build/build.sh configure
    for i in 1 2 3; do cmake --build /work/build -j "$JOBS" && exit 0; echo "build attempt $i failed; resuming"; done
    exit 1' ;;
plugin)
  run '/vdb/build/build.sh plugin' ;;
dist)
  run 'rm -rf /work/install; DESTDIR=/work/install /vdb/build/build.sh install'
  out="$HOME/.cache/vdb/dist-mariadb"
  rm -rf "$out" && mkdir -p "$out"
  cid=$(docker create -v "$VOL":/work "$IMAGE" true)
  docker cp "$cid":/work/install/usr/local/mariadb "$out/mariadb"
  docker rm "$cid" >/dev/null
  cp COPYING docs/source-offer.md "$out/mariadb/share/vdb/"
  printf 'FROM scratch\nCOPY mariadb /usr/local/mariadb\n' > "$out/Dockerfile"
  docker build -q -t vdb-mariadb-plugins:dev "$out" ;;
shell)
  docker run --rm -it -v "$VOL":/work -v "$PWD/src":/vdb/src:ro "$IMAGE" bash ;;
*)
  echo "usage: build/dev.sh server|plugin|dist|shell" >&2; exit 1 ;;
esac

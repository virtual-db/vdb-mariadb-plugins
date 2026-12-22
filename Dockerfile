# vdb-mariadb-plugins: MariaDB Server built from source with vdb.so.
#
# This repository publishes no image (D-87): vdb-mariadb builds the environment
# image from this source. These stages serve CI and local work.
#
# Stages:
#   toolchain  compilers and build dependencies
#   server     the configured source tree and build directory with mariadbd built (no vdb.so yet);
#              cached, so a plug-in change rebuilds only vdb.so
#   installed  server + vdb.so, installed into /out/usr/local/mariadb with COPYING and the source offer
# Build the debug variant with --build-arg VARIANT=debug.

ARG BASE=oraclelinux:10-slim

FROM ${BASE} AS toolchain
COPY build/toolchain.sh /tmp/toolchain.sh
RUN /tmp/toolchain.sh

FROM toolchain AS server
ARG MARIADB_RELEASE=
ARG VARIANT=release
ARG JOBS=4
ENV SRC=/work/mariadb BLD=/work/build VDB_SRC=/vdb/src VARIANT=${VARIANT} JOBS=${JOBS}
COPY build/ /vdb/build/
RUN --mount=type=cache,target=/cache /vdb/build/build.sh fetch "${MARIADB_RELEASE}"
RUN /vdb/build/build.sh configure
RUN /vdb/build/build.sh server

FROM server AS installed
# VDB_WERROR=ON (CI) fails the build on any warning in vdb.so's own sources.
ARG VDB_WERROR=OFF
ENV VDB_WERROR=${VDB_WERROR}
COPY src/ /vdb/src/
RUN /vdb/build/build.sh plugin && DESTDIR=/out /vdb/build/build.sh install
COPY COPYING docs/source-offer.md /out/usr/local/mariadb/share/vdb/

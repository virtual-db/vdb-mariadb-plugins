#!/bin/sh
# toolchain.sh: installs the compilers and MariaDB's build dependencies on the
# Oracle Linux 10 base. The one list of them: this repository's Dockerfile and
# vdb-mariadb's both run it. MariaDB bundles no Protocol Buffers, so the
# plug-in protocol's codec uses the distribution's (MySQL's build has its own).
set -e
pkgs="gcc gcc-c++ binutils make cmake bison perl tar gzip xz findutils diffutils which patch
  openssl-devel ncurses-devel libaio-devel pcre2-devel zlib-devel pkgconf-pkg-config procps-ng
  lld protobuf-compiler protobuf-lite-devel protobuf-devel unzip git"
# shellcheck disable=SC2086
microdnf install -y --enablerepo=ol10_codeready_builder --setopt=install_weak_deps=0 $pkgs
microdnf clean all

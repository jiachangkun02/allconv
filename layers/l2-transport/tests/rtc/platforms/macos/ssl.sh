#!/bin/bash
set -euo pipefail
arch=${1:?aarch64 or x86_64}
case "$arch" in
  aarch64) apple=arm64 ;;
  x86_64) apple=x86_64 ;;
  *) exit 2 ;;
esac
prefix="$X/$arch/ssl"
mkdir -p "$X/$arch/ssl-build"
cd "$X/$arch/ssl-build"
if [[ ! -f Makefile ]]; then
  CC="$arch-cc" AR="$arch-ar" RANLIB="$arch-ranlib" CFLAGS="-O2" \
    perl "$SSL_SOURCE/Configure" darwin64-"$apple" --prefix="$prefix" --libdir=lib \
      no-shared no-tests no-module no-docs
fi
make -j"${CMAKE_BUILD_PARALLEL_LEVEL:-1}" CPPFLAGS=-DOPENSSL_NO_APPLE_CRYPTO_RANDOM build_libs
make -j"${CMAKE_BUILD_PARALLEL_LEVEL:-1}" CPPFLAGS=-DOPENSSL_NO_APPLE_CRYPTO_RANDOM install_dev
file "$prefix"/lib/lib*.a

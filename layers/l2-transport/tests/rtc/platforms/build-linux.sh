#!/usr/bin/env bash
# Run at the MeiLi root on Ubuntu with g++-aarch64-linux-gnu or g++-x86-64-linux-gnu.
set -euo pipefail
if (( $# != 4 )); then
  echo "Usage: $0 x86_64|aarch64 OPENSSL_SRC LIBDATACHANNEL_CLONE NEW_BUILD_DIRECTORY" >&2
  exit 2
fi
case "$1" in
  x86_64) goarch=amd64 ;;
  aarch64) goarch=arm64 ;;
  *) echo "unsupported Linux target" >&2; exit 2 ;;
esac
export LINUX_TARGET="$1" CMAKE_BUILD_PARALLEL_LEVEL="${CMAKE_BUILD_PARALLEL_LEVEL:-3}"
triple="$1-linux-gnu"
[[ $("$triple-g++" -dumpmachine) == "$triple" ]]
ssl_src=$(realpath "$2")
upstream=$(realpath "$3")
root=$(realpath -m "$4")
here=$(cd "$(dirname "$0")" && pwd -P)
l2="$PWD/layers/l2-transport"
[[ -f "$l2/tests/rtc/rtc_test.cpp" ]] || { echo "Run from the MeiLi source tree" >&2; exit 2; }
mkdir -p "$(dirname "$root")"
mkdir "$root" "$root/ssl-build"
ssl="$root/openssl"
(
  cd "$root/ssl-build"
  perl "$ssl_src/Configure" "linux-$LINUX_TARGET" no-shared no-tests no-docs no-apps -fPIC \
    --cross-compile-prefix="$triple-" --prefix="$ssl" --libdir=lib
  make -j"$CMAKE_BUILD_PARALLEL_LEVEL" build_libs
  make install_dev
)
args=(-DCMAKE_TOOLCHAIN_FILE="$here/linux-cross.cmake" -DCMAKE_FIND_ROOT_PATH="$root" -DCMAKE_BUILD_TYPE=Release)
dc="$root/datachannel"
PKG_CONFIG_PATH= PKG_CONFIG_LIBDIR="$ssl/lib/pkgconfig" \
  bash third_party/libdatachannel/build.sh "$upstream" "$dc" "${args[@]}" \
    -DOPENSSL_USE_STATIC_LIBS=ON -DOPENSSL_ROOT_DIR="$ssl" -DOPENSSL_INCLUDE_DIR="$ssl/include" \
    -DOPENSSL_CRYPTO_LIBRARY="$ssl/lib/libcrypto.a" -DOPENSSL_SSL_LIBRARY="$ssl/lib/libssl.a"
cmake -S "$l2" -B "$root/meili" "${args[@]}" -DCMAKE_PREFIX_PATH="$dc/install" \
  -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON '-DCMAKE_INSTALL_RPATH=$ORIGIN' \
  -DMEILI_ENABLE_WEBRTC=ON -DMEILI_TEST_TURN=ON -DMEILI_TEST_PION=ON -DBUILD_TESTING=ON
cmake --build "$root/meili" --target l2_tests --parallel "$CMAKE_BUILD_PARALLEL_LEVEL"
out="$root/linux-$LINUX_TARGET"
mkdir -p "$out/notices"
cp "$root/meili/src/rtc/tests/"{rtc_tests,rtc_data_benchmark,rtc_pion_caller} "$out/"
lib="$dc/install/lib/libdatachannel.so"
soname=$(LC_ALL=C "$triple-readelf" -d "$lib" | sed -n 's/.*(SONAME).*\[\(.*\)\].*/\1/p')
[[ $soname == libdatachannel.so.* ]]
cp -L "$lib" "$out/$soname"
cp LICENSE MEILI-LICENSING.md third_party/libdatachannel/usrsctp-NOTICES "$out/notices/"
cp third_party/googletest/LICENSE "$out/notices/googletest.txt"
cp "$ssl_src/LICENSE.txt" "$out/notices/openssl.txt"
cp "$dc/src/LICENSE" "$out/notices/libdatachannel.txt"
for dep in libjuice libsrtp plog usrsctp; do
  cp "$dc/src/deps/$dep"/LICENSE* "$out/notices/$dep.txt"
done
bash "$here/build-pion.sh" linux "$goarch" "$out/pion" "$out/notices"
(
  cd "$out"
  file rtc_tests rtc_data_benchmark rtc_pion_caller pion "$soname"
  sha256sum rtc_tests rtc_data_benchmark rtc_pion_caller pion "$soname" > SHA256SUMS
)

#!/usr/bin/env bash
# Run from the MeiLi source tree on Linux. Builds x86_64 or aarch64 using LLVM-MinGW UCRT.
# Inputs are extracted LLVM-MinGW, OpenSSL sources and a recursive libdatachannel v0.24.2 clone.
set -euo pipefail
if (( $# != 5 )); then
  echo "Usage: $0 x86_64|aarch64 LLVM_MINGW OPENSSL_SRC LIBDATACHANNEL_CLONE NEW_BUILD_DIRECTORY" >&2
  exit 2
fi
case "$1" in
  x86_64) goarch=amd64; ssl_extra=() ;;
  aarch64) goarch=arm64; ssl_extra=(no-asm) ;;
  *) echo "unsupported Windows target" >&2; exit 2 ;;
esac
export WINDOWS_TARGET="$1"
LLVM_MINGW=$(realpath "$2")
export LLVM_MINGW
ssl_src=$(realpath "$3")
upstream=$(realpath "$4")
root=$(realpath -m "$5")
here=$(cd "$(dirname "$0")" && pwd -P)
repo=$(pwd -P)
l2="$repo/layers/l2-transport"
[[ -f "$l2/tests/rtc/rtc_test.cpp" ]] || { echo "Run from the MeiLi source tree" >&2; exit 2; }
mkdir -p "$(dirname "$root")"
mkdir "$root"
export PATH="$LLVM_MINGW/bin:$PATH"
export CMAKE_BUILD_PARALLEL_LEVEL="${CMAKE_BUILD_PARALLEL_LEVEL:-3}"
triple="$WINDOWS_TARGET-w64-mingw32"
ssl="$root/openssl"
mkdir "$root/ssl-build"
(
  cd "$root/ssl-build"
  perl "$ssl_src/Configure" mingw64 no-shared no-tests no-docs no-apps "${ssl_extra[@]}" \
    --cross-compile-prefix="$triple-" --prefix="$ssl" --openssldir="$ssl/ssl" --libdir=lib
  make -j"$CMAKE_BUILD_PARALLEL_LEVEL" build_libs
  make install_dev
)
args=(-DCMAKE_TOOLCHAIN_FILE="$here/llvm-mingw.cmake" -DCMAKE_FIND_ROOT_PATH="$root" -DCMAKE_BUILD_TYPE=Release)
bash "$repo/third_party/libdatachannel/build.sh" "$upstream" "$root/datachannel" "${args[@]}" \
  -DOPENSSL_USE_STATIC_LIBS=ON -DOPENSSL_ROOT_DIR="$ssl" -DOPENSSL_INCLUDE_DIR="$ssl/include"
cmake -S "$l2" -B "$root/meili" "${args[@]}" \
  -DCMAKE_PREFIX_PATH="$root/datachannel/install" -DBUILD_TESTING=ON \
  -DMEILI_ENABLE_WEBRTC=ON -DMEILI_TEST_TURN=ON -DMEILI_TEST_PION=ON
cmake --build "$root/meili" --target l2_tests --parallel "$CMAKE_BUILD_PARALLEL_LEVEL"
out="$root/windows-$WINDOWS_TARGET"
mkdir "$out"
cp "$root/meili/src/rtc/tests/"{rtc_tests,rtc_data_benchmark,rtc_pion_caller}.exe \
   "$root/datachannel/install/bin/libdatachannel.dll" \
   "$LLVM_MINGW/$triple/bin/"{libc++,libunwind,libwinpthread-1}.dll "$out/"
mkdir "$out/notices"
cp LICENSE MEILI-LICENSING.md third_party/libdatachannel/usrsctp-NOTICES "$out/notices/"
cp third_party/googletest/LICENSE "$out/notices/googletest.txt"
cp "$LLVM_MINGW/LICENSE.TXT" "$out/notices/llvm-mingw.txt"
cp "$ssl_src/LICENSE.txt" "$out/notices/openssl.txt"
cp "$root/datachannel/src/LICENSE" "$out/notices/libdatachannel.txt"
for dep in libjuice libsrtp plog usrsctp; do
  cp "$root/datachannel/src/deps/$dep"/LICENSE* "$out/notices/$dep.txt"
done
(
  cd "$l2/tests/rtc/pion"
  GOOS=windows GOARCH="$goarch" CGO_ENABLED=0 go test -c -trimpath -mod=readonly -o "$out/pion.exe" .
)
if [[ -n ${MEILI_LIVEKIT_SOURCE:-} ]]; then
  mkdir "$root/livekit"
  cp "$l2/tests/rtc/"{pion/peer_test.go,livekit/transport_test.go} "$root/livekit/"
  (
    cd "$MEILI_LIVEKIT_SOURCE"
    GOOS=windows GOARCH="$goarch" CGO_ENABLED=0 go test -c -trimpath -mod=readonly \
      -o "$out/livekit.exe" "$root/livekit/peer_test.go" "$root/livekit/transport_test.go"
  )
fi
(
  cd "$out"
  file -- *.dll *.exe
  sha256sum -- *.dll *.exe > SHA256SUMS
)

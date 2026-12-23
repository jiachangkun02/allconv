#!/usr/bin/env bash
# Cross-link real MeiLi RTC tests for macOS using Zig's bundled open-source
# Darwin headers and libSystem stubs. No Apple SDK or Apple account required.
set -euo pipefail
arch=${1:?Usage: darwin.sh aarch64 or x86_64}
case "$arch" in
  arm64) arch=aarch64 ;;
  aarch64|x86_64) ;;
  *) echo 'Supported architectures are aarch64 and x86_64' >&2;exit 2 ;;
esac
export MEILI_ZIG_ARCH="$arch"
export LC_ALL=C
pion=${MEILI_TEST_PION:-OFF}
case "$pion" in
  ON|OFF) ;;
  *) echo 'MEILI_TEST_PION must be ON or OFF' >&2; exit 2 ;;
esac
: "${MEILI_ROOT:?MeiLi checkout}" "${RTC_CLONE:?libdatachannel 4e4f4892 with its submodules}" "${SSL_SOURCE:?OpenSSL 3.5.10 source}"
MEILI_ROOT="$(cd "$MEILI_ROOT" && pwd -P)"
RTC_CLONE="$(cd "$RTC_CLONE" && pwd -P)"
SSL_SOURCE="$(cd "$SSL_SOURCE" && pwd -P)"
export MEILI_ROOT RTC_CLONE SSL_SOURCE
scripts="$(cd "$(dirname "$0")" && pwd -P)"
workspace=${MEILI_MAC_OUT:-$scripts}
mkdir -p "$workspace"
X="$(cd "$workspace" && pwd -P)"
export X
if [[ $X != "$scripts" ]]; then
  cp "$scripts"/{mac-toolchain.cmake,import-ssl.cmake,verify-artifacts.py,runzig.sh,ssl.sh} "$X"
fi
cd "$X"
export TMPDIR="$X/tmp" ZIG_GLOBAL_CACHE_DIR="$X/cache" ZIG_LOCAL_CACHE_DIR="$X/local"
export CMAKE_BUILD_PARALLEL_LEVEL="${CMAKE_BUILD_PARALLEL_LEVEL:-1}"
export PATH="$X/bin:$PATH"
export PKG_CONFIG_LIBDIR="$X/$arch/ssl/lib/pkgconfig"
unset PKG_CONFIG_PATH
mkdir -p "$X"/{logs,tmp,cache,local,bin} "$X/$arch"
for tool in cc c++ ar ranlib; do
  [[ -x "$X/bin/$arch-$tool" ]] || install -m755 "$X/runzig.sh" "$X/bin/$arch-$tool"
done
if [[ ! -x "$X/bin/llvm-install-name-tool" ]]; then
  installer="$(command -v llvm-install-name-tool || command -v llvm-objcopy)"
  ln -s "$installer" "$X/bin/llvm-install-name-tool"
fi
command -v llvm-objdump
zig version
llvm-install-name-tool --version
root="$X/$arch"
ssl="$root/ssl"
if [[ ! -s "$ssl/lib/libssl.a" || ! -s "$ssl/lib/libcrypto.a" ]]; then
    bash "$X/ssl.sh" "$arch"
fi
shared=(
    "-DCMAKE_TOOLCHAIN_FILE=$X/mac-toolchain.cmake"
    "-DOPENSSL_ROOT_DIR=$ssl"
    "-DOPENSSL_INCLUDE_DIR=$ssl/include"
    "-DOPENSSL_SSL_LIBRARY=$ssl/lib/libssl.a"
    "-DOPENSSL_CRYPTO_LIBRARY=$ssl/lib/libcrypto.a"
    -DOPENSSL_USE_STATIC_LIBS=ON
)
deps="$root/ldc"
if [[ ! -e "$deps" ]]; then
    MEILI_SCTP_MODE=parallel bash "$MEILI_ROOT/third_party/libdatachannel/build.sh" \
        "$RTC_CLONE" "$deps" "${shared[@]}" -DBUILD_SHARED_LIBS=OFF
elif [[ ! -s "$deps/install/lib/libdatachannel.a" ]]; then
    # Resume the same pinned source export after a toolchain correction.
    cmake -S "$deps/src" -B "$deps/build" "${shared[@]}" -DBUILD_SHARED_LIBS=OFF
    cmake --build "$deps/build" --config Release --target datachannel
    cmake --install "$deps/build" --config Release
    install -Dm644 "$deps/src/deps/libjuice/include/juice/juice.h" "$deps/install/include/juice/juice.h"
    install -Dm644 "$deps/build/deps/libjuice/libjuice.a" "$deps/install/lib/libjuice.a"
fi
for patch in usrsctp-atomics.patch sctp-parallel.patch configuration-algorithm.patch srtp-windows-format.patch; do
    git -C "$deps/src" apply --no-index --reverse --check \
        "$MEILI_ROOT/third_party/libdatachannel/$patch"
done
l2="$MEILI_ROOT/layers/l2-transport"
cmake -S "$l2" -B "$root/rtc" "${shared[@]}" \
    "-DCMAKE_PREFIX_PATH=$deps/install" -DCMAKE_BUILD_TYPE=Release \
    "-DCMAKE_PROJECT_meili_transport_INCLUDE=$X/import-ssl.cmake" \
    -DMEILI_ENABLE_WEBRTC=ON -DMEILI_TEST_TURN=ON -DBUILD_TESTING=ON "-DMEILI_TEST_PION=$pion"
cmake --build "$root/rtc" --config Release --target l2_tests

# Stage a fresh, self-contained archive. A Pion-off rebuild must not package
# files left by an earlier Pion-on configuration.
stage="$(mktemp -d "$root/stage.XXXXXX")"
notices="$stage/notices"
mkdir "$notices"
cp "$MEILI_ROOT"/{LICENSE,MEILI-LICENSING.md} "$notices/"
cp "$MEILI_ROOT/third_party/libdatachannel/usrsctp-NOTICES" "$notices/"
cp "$MEILI_ROOT/third_party/googletest/LICENSE" "$notices/googletest.txt"
cp "$SSL_SOURCE/LICENSE.txt" "$notices/openssl.txt"
cp "$deps/src/LICENSE" "$notices/libdatachannel.txt"
for dep in libjuice libsrtp plog usrsctp; do
    cp "$deps/src/deps/$dep"/LICENSE* "$notices/$dep.txt"
done
zig_root="$(dirname "$(realpath "$(command -v zig)")")"
cp "$zig_root/LICENSE" "$notices/zig.txt"
for dep in libcxx libcxxabi libunwind; do
    cp "$zig_root/lib/$dep/LICENSE.TXT" "$notices/$dep.txt"
done
tests="$root/rtc/src/rtc/tests"
programs=(rtc_tests rtc_data_benchmark)
cp "$tests"/{rtc_tests,rtc_data_benchmark} "$stage/"
if [[ $pion == ON ]]; then
    programs+=(rtc_pion_caller pion)
    cp "$tests/rtc_pion_caller" "$stage/"
    if [[ $arch == aarch64 ]]; then goarch=arm64; else goarch=amd64; fi
    bash "$scripts/../build-pion.sh" darwin "$goarch" "$stage/pion" "$notices"
fi
for name in "${programs[@]}"; do
    binary="$stage/$name"
    file "$binary"
    llvm-objdump --macho --dylibs-used --private-header "$binary"
    llvm-objdump --macho --private-headers "$binary" | grep -E 'cmd LC_(BUILD_VERSION|CODE_SIGNATURE)|minos |platform '
done
python3 "$X/verify-artifacts.py" "$arch" "$stage" "${programs[@]}" | tee "$root/artifacts.json"
(
    cd "$stage"
    sha256sum "${programs[@]}" > SHA256SUMS
    tar -czf "$root/meili-macos-$arch.tar.gz" "${programs[@]}" SHA256SUMS notices
)

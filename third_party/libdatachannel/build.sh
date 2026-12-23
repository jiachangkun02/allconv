#!/usr/bin/env bash
# Build from the exact tracked trees. Neither the input clone nor system libraries are modified.
set -euo pipefail
if (( $# < 2 )); then
    echo "Usage: $0 LIBDATACHANNEL_CLONE NEW_BUILD_DIRECTORY [CMake options...]" >&2
    exit 2
fi
upstream=$(cd "$1" && pwd -P)
root=$2
shift 2
here=$(cd "$(dirname "$0")" && pwd)
revision=4e4f4892dccb2a57fe3a490d0c9d958de4244e74
case ${MEILI_SCTP_MODE:-parallel} in
    parallel|serial) ;;
    *) echo "MEILI_SCTP_MODE must be parallel or serial" >&2; exit 2 ;;
esac
mkdir -p "$(dirname "$root")"
mkdir "$root"
root=$(cd "$root" && pwd -P)
mkdir "$root/src"
git -C "$upstream" archive "$revision" | tar -xf - -C "$root/src"
for module in libjuice libsrtp plog usrsctp; do
    pin=$(git -C "$upstream" rev-parse "$revision:deps/$module")
    git -C "$upstream/deps/$module" archive "$pin" | tar -xf - -C "$root/src/deps/$module"
done
(
    cd "$root/src"
    git apply --no-index "$here/ice-restart.patch"
    git apply --no-index "$here/transport-concurrency.patch"
    git apply --no-index "$here/configuration-algorithm.patch"
    git apply --no-index "$here/srtp-windows-format.patch"
    # Keep the previous SCTP implementation available for paired measurements.
    if [[ ${MEILI_SCTP_MODE:-parallel} == parallel ]]; then
        git apply --no-index "$here/usrsctp-atomics.patch"
        git apply --no-index "$here/sctp-parallel.patch"
    fi
)
cmake -S "$root/src" -B "$root/build" -DCMAKE_BUILD_TYPE=Release "$@" \
    -DCMAKE_INSTALL_PREFIX="$root/install" -DCMAKE_INSTALL_LIBDIR=lib \
    -DNO_WEBSOCKET=ON -DNO_TESTS=ON -DNO_EXAMPLES=ON -DNO_MEDIA=OFF \
    -DUSE_NICE=OFF -DUSE_SYSTEM_JUICE=OFF -DUSE_SYSTEM_USRSCTP=OFF -DNO_SERVER=OFF
cmake --build "$root/build" --config Release --target datachannel --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-3}"
cmake --install "$root/build" --config Release
# The test-only local TURN server comes from the same pinned libjuice build.
mkdir -p "$root/install/include/juice" "$root/install/lib"
install -m 644 "$root/src/deps/libjuice/include/juice/juice.h" "$root/install/include/juice/juice.h"
for archive in "$root/build/deps/libjuice/"{,Release/}{libjuice.a,juice.lib}; do
    if [[ -f $archive ]]; then
        install -m 644 "$archive" "$root/install/lib/"
        exit 0
    fi
done
echo "Missing static libjuice archive in $root/build/deps/libjuice" >&2
exit 1

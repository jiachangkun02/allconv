#!/usr/bin/env bash
# Verify a Linux or macOS archive on a native host of the target architecture.
set -euo pipefail
if (( $# != 3 )); then
  echo "Usage: $0 linux|macos x86_64|aarch64 DIRECTORY" >&2
  exit 2
fi
cd "$3"
os=$1
arch=$2
case "$os,$arch" in
  linux,x86_64) host="Linux x86_64"; cpu=x86-64 ;;
  linux,aarch64) host="Linux aarch64"; cpu=aarch64 ;;
  macos,x86_64) host="Darwin x86_64"; cpu=x86_64 ;;
  macos,aarch64) host="Darwin arm64"; cpu=arm64 ;;
  *) echo "Unsupported target $os $arch" >&2; exit 2 ;;
esac
uname -sm
[[ $(uname -sm) == "$host" ]]
if [[ "$os" == macos ]]; then
  shasum -a 256 -c SHA256SUMS
  if ! ifconfig lo0 | grep -q 'inet 127\.0\.0\.2 '; then
    echo "RTC address-switch tests need 127.0.0.2 on lo0" >&2
    exit 1
  fi
else
  sha256sum -c SHA256SUMS
  export LD_LIBRARY_PATH="$PWD"
fi
for binary in rtc_tests rtc_data_benchmark rtc_pion_caller pion; do
  [[ -x $binary ]]
  file "$binary" | grep -F "$cpu"
  grep -Fq "  $binary" SHA256SUMS
done
if [[ $os == linux ]]; then
  ldd ./rtc_tests | grep -F "$PWD/libdatachannel.so."
else
  otool -L ./rtc_tests
fi
logs=$(mktemp -d)
trap 'rm -f "$logs/rtc.log" "$logs/pion.log"; rmdir "$logs"' EXIT
./rtc_tests --gtest_color=no 2>&1 | tee "$logs/rtc.log"
grep -Fq 'rtc.sctp_retransmits_one_lost_message_during_concurrent_echo' "$logs/rtc.log"
grep -Fq 'LocalTurn.ice_restart_keeps_buffered_opus_on_the_nominated_relay' "$logs/rtc.log"
grep -Eq '\[ +PASSED +\] [1-9][0-9]* tests' "$logs/rtc.log"
if grep -Eq 'SKIPPED|DISABLED|FAILED' "$logs/rtc.log"; then exit 1; fi
./rtc_data_benchmark 4 128 128 8
./rtc_data_benchmark 8 256 128 8
./rtc_data_benchmark 16 32 2048 4
MEILI_RTC_CALLER="$PWD/rtc_pion_caller" ./pion -test.v -test.timeout=90s | tee "$logs/pion.log"
grep -q '^--- PASS: TestSwitchFromUDPToTCP ' "$logs/pion.log"
if grep -Eq -- '--- (SKIP|FAIL):' "$logs/pion.log"; then exit 1; fi

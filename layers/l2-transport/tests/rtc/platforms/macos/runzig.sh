#!/bin/bash
set -eu
cpu=$(basename "$0")
triple=${cpu%-*}
cmd=${cpu##*-}
case "$cmd" in
  ar|ranlib) exec zig "$cmd" "$@" ;;
  cc|c++) ;;
  *) echo >&2 "wrong mode $cpu";exit 2 ;;
esac
flags=()
while [[ $# -gt 0 ]];do
  case "$1" in
    -arch) shift ;;
    *) flags+=("$1") ;;
  esac
  shift
done
exec zig "$cmd" -target "$triple-macos.14.0" "${flags[@]}"

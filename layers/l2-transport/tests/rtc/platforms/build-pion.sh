#!/usr/bin/env bash
# Build the same interop peer for a target OS and collect the selected module notices.
set -euo pipefail
if (( $# != 4 )); then
  echo "Usage: $0 GOOS GOARCH TEST_BINARY NOTICES_DIRECTORY" >&2
  exit 2
fi
export GOOS="$1" GOARCH="$2" CGO_ENABLED=0
out=$(realpath -m "$3")
notices=$(realpath "$4")
cd "$(dirname "$0")/../pion"
go test -c -trimpath -mod=readonly -o "$out" .
cp "$(go env GOROOT)/LICENSE" "$notices/go.txt"
cp go.mod go.sum "$notices/"
# Use the module directories actually selected by the Go build,
# including the two LiveKit replacements in go.mod.
cache="$(go env GOMODCACHE)"
go list -test -deps -mod=readonly \
    -f '{{if .Module}}{{if not .Module.Main}}{{.Module.Dir}}{{end}}{{end}}' . |
    sort -u |
while IFS= read -r dir; do
    [[ -n $dir ]] || continue
    [[ $dir == "$cache/"* ]] || { echo "Unexpected Go module $dir" >&2; exit 1; }
    destination="$notices/go/${dir#"$cache/"}"
    mkdir -p "$destination"
    find "$dir" -maxdepth 1 -type f \
        \( -iname 'license*' -o -iname 'notice*' -o -iname 'copying*' -o -iname 'patents' \) \
        -exec cp {} "$destination/" \;
done

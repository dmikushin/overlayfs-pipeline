#!/bin/sh
# Run the snapstore oracle recorder without copying its package-engine test
# into internal/. The Go overlay replaces only the test source for this run.
set -eu

repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=${1:?usage: tests/snapstore/record.sh OUTPUT}
tmpbase=${OVERLAYFS_PIPELINE_SCRATCH:?OVERLAYFS_PIPELINE_SCRATCH is required}/snapstore-record
mkdir -p "$tmpbase"
overlay=$(mktemp "$tmpbase/overlay.XXXXXX.json")
trap 'rm -f "$overlay"' EXIT HUP INT TERM

printf '{"Replace":{"%s":"%s"}}\n' \
    "$repo/internal/engine/record_go_values_test.go" \
    "$repo/tests/snapstore/record_go_values_test.go" >"$overlay"
cd "$repo"
SNAPSTORE_GOLDEN=$out GO111MODULE=on go test -overlay "$overlay" \
    -run '^TestRecordSnapstoreGoValues$' -count=1 ./internal/engine

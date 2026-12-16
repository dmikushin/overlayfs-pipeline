#!/bin/sh
# Record Go recovery outcomes through a temporary test overlay.
set -eu
repo=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
out=${1:?usage: tests/recovery/record.sh OUTPUT}
base=${OVERLAYFS_PIPELINE_SCRATCH:?OVERLAYFS_PIPELINE_SCRATCH is required}/recovery-record
mkdir -p "$base"
overlay=$(mktemp "$base/overlay.XXXXXX.json")
trap 'rm -f "$overlay"' EXIT HUP INT TERM
printf '{"Replace":{"%s":"%s"}}\n' \
  "$repo/internal/engine/recovery_go_values_test.go" \
  "$repo/tests/recovery/record_go_values_test.go" >"$overlay"
cd "$repo"
RECOVERY_GOLDEN=$out GO111MODULE=on go test -overlay "$overlay" \
  -run '^TestRecordRecoveryGoValues$' -count=1 ./internal/engine

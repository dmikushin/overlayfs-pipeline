#!/bin/bash
set -euo pipefail

root=$(git -C "$(dirname "$0")/../../.." rev-parse --show-toplevel)
overlay="$root/cpp/tests/run/record-overlay.json"

GO111MODULE=on go test -tags recorder -overlay "$overlay" ./internal/engine -run TestRunGoRecorder -v

: "${OVERLAYFS_PIPELINE_SCRATCH:?set OVERLAYFS_PIPELINE_SCRATCH}"
work="$OVERLAYFS_PIPELINE_SCRATCH/overlayfs-pipeline/run-recorder"
rm -rf "$work"
mkdir -p "$work"
GO111MODULE=on go build -o "$work/workspaced" ./cmd/workspaced
cd "$work"
: > g
chmod 600 g
printf 'no interpreter\n' > noshebang
chmod 700 noshebang
printf 'x' | "$work/workspaced" build-exec-gate -- sh -c 'exit 7' 3<&0 2>&1 || true
for command in nosuchcmd ./g ./noshebang; do
    printf 'x' | "$work/workspaced" build-exec-gate -- "$command" 3<&0 2>&1 || true
done

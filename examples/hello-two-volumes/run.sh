#!/bin/sh
set -eu

# Select the service socket; require access before creating demo data.
export BUILD_SNAPSHOTTER_CONTROL="${BUILD_SNAPSHOTTER_CONTROL:-/run/overlayfs-pipeline/control.sock}"
if [ ! -S "$BUILD_SNAPSHOTTER_CONTROL" ] || [ ! -w "$BUILD_SNAPSHOTTER_CONTROL" ]; then
  printf 'hello-split: overlayfs-pipeline service socket is unavailable: %s\nCheck that the service is running: systemctl status overlayfs-pipeline.service\n' "$BUILD_SNAPSHOTTER_CONTROL" >&2
  exit 1
fi

# Run the same source-overlay demonstration with a prewarmed compiler cache.
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
client=${WORKSPACE_CLIENT:-build-snapshotter}
run() { python3 "$here/../../deploy/workspace.py" --client "$client" "$@"; }
mode=cache
. "$here/../multi-user-demo.sh"
demo_main

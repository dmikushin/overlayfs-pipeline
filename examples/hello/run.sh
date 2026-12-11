#!/bin/sh
set -eu

# Select the service socket; require access before creating demo data.
export BUILD_SNAPSHOTTER_CONTROL="${BUILD_SNAPSHOTTER_CONTROL:-/run/overlayfs-pipeline/control.sock}"
if [ ! -S "$BUILD_SNAPSHOTTER_CONTROL" ] || [ ! -w "$BUILD_SNAPSHOTTER_CONTROL" ]; then
  printf 'hello: overlayfs-pipeline service socket is unavailable: %s\nCheck that the service is running: systemctl status overlayfs-pipeline.service\n' "$BUILD_SNAPSHOTTER_CONTROL" >&2
  exit 1
fi

# Run the source-overlay demonstration without a compiler cache.
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
workspace=${WORKSPACE_BIN:-workspace}
run() { "$workspace" "$@"; }
mode=source
. "$here/../multi-user-demo.sh"
demo_main

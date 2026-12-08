#!/bin/sh
# render-reaper-units.sh NAME PREFIX INTERVAL_SECONDS -- print the rendered
# NAME-reap@.service, a line "# ---", then NAME-reap@.timer (used by
# provision.sh and by tests/selftest-worktree-crossuid.sh, so both install
# the same text).
set -eu
name=$1 prefix=$2 interval=$3
here=$(cd "$(dirname "$0")" && pwd)
case $interval in ''|*[!0-9]*) echo "render-reaper-units.sh: INTERVAL_SECONDS must be a number, got '$interval'" >&2; exit 2 ;; esac
sed -e "s|@NAME@|$name|g" -e "s|@PREFIX@|$prefix|g" "$here/overlayfs-pipeline-reap@.service"
echo '# ---'
sed -e "s|@NAME@|$name|g" -e "s|@INTERVAL@|${interval}s|g" "$here/overlayfs-pipeline-reap@.timer"

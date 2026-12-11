#!/bin/sh
set -eu

# Select the service socket; require access before creating demo data.
export BUILD_SNAPSHOTTER_CONTROL="${BUILD_SNAPSHOTTER_CONTROL:-/run/overlayfs-pipeline/control.sock}"
if [ ! -S "$BUILD_SNAPSHOTTER_CONTROL" ] || [ ! -w "$BUILD_SNAPSHOTTER_CONTROL" ]; then
  printf 'hello-overlay: overlayfs-pipeline service socket is unavailable: %s\nCheck that the service is running: systemctl status overlayfs-pipeline.service\n' "$BUILD_SNAPSHOTTER_CONTROL" >&2
  exit 1
fi

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
workspace=${WORKSPACE_BIN:-workspace}
bwrap_bin=${WORKSPACE_BWRAP:-$(command -v bwrap)}
base=hello-overlay-base
tmp=$(mktemp -d "${TMPDIR:-/tmp}/hello-overlay.XXXXXX")
trap 'rm -rf "$tmp"' EXIT INT TERM
run() { "$workspace" "$@"; }

# The base is a copy: a container's writes go to its own upper, never here.
mkdir -p "$tmp/base"
cp "$here/data/notes.txt" "$tmp/base/notes.txt"

run overlay create "$base" "$tmp/base"
run overlay ls

# One container per writer; each reads notes.txt and writes /data/who (its own upper).
doc() {
  cat > "$tmp/$1.yml" <<YML
overlays:
  - {name: $base, target: /data}
options:
  - {ro-bind: [/usr, /usr]}
  - {ro-bind: [/lib, /lib]}
  - {ro-bind: [/lib64, /lib64]}
  - {symlink: [usr/bin, /bin]}
  - {proc: [/proc]}
  - {dev: [/dev]}
command: [/bin/sh, -c, 'cat /data/notes.txt && echo $1 > /data/who && exec sleep infinity']
YML
}
start() {
  doc "$1"
  run up -f "$tmp/$1.yml" --name "$1" --bwrap "$bwrap_bin"
}
start alice
start bob

# Both containers read the same base; neither sees the other's who.
cat "$tmp/base/notes.txt"
printf 'base has who: %s (unchanged; the writes stay in each container)\n' "$(test -e "$tmp/base/who" && echo yes || echo no)"

# An overlay folder's changes cannot be proven clean (no shadow, #116), so its
# container is removed with --discard; the base goes once nothing attaches it.
run down alice
run down bob
run rm --discard alice
run rm --discard bob
run overlay rm "$base"
printf 'hello-overlay: ok\n'

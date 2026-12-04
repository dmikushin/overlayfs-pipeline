#!/usr/bin/env bash
# build-fuse-overlayfs.sh PREFIX
#
# Builds the fuse-overlayfs of the submodule third_party/fuse-overlayfs and
# installs it as PREFIX/fuse-overlayfs-<commit> plus a PREFIX/fuse-overlayfs
# symlink.
#
# Why the fork (github.com/dmikushin/fuse-overlayfs, branch fix-root-whiteout):
# upstream 2.0.0 (9afb0e4 and main 7371a34) writes no whiteout for a
# lower-backed file unlinked at the mount root, and none after a rename over a
# lower file; the lower file reappears and the next O_CREAT|O_EXCL fails with
# EEXIST (git checkout -- f, git reset --hard after write-then-rename saves).
# tests/fuse_overlayfs_regress.py: 12/24 on upstream, 24/24 on the fork.
set -euo pipefail
PREFIX=${1:?usage: build-fuse-overlayfs.sh PREFIX}
SRC=$(cd "$(dirname "$0")/.." && pwd)/third_party/fuse-overlayfs
[[ -e $SRC/.git ]] || { printf 'build-fuse-overlayfs: %s is not checked out; run git submodule update --init third_party/fuse-overlayfs\n' "$SRC" >&2; exit 2; }
mkdir -p "$PREFIX"
FULL=$(git -C "$SRC" rev-parse --short=12 HEAD)
# A private CARGO_HOME: a foreign cargo holding the shared package-cache lock
# must not block this build.
export CARGO_HOME=${CARGO_HOME_OVERRIDE:-$PREFIX/cargo-home}
export CARGO_TARGET_DIR=$PREFIX/target
(cd "$SRC" && cargo build --release --locked)
install -m 755 "$CARGO_TARGET_DIR/release/fuse-overlayfs" "$PREFIX/fuse-overlayfs-$FULL"
ln -sfn "fuse-overlayfs-$FULL" "$PREFIX/fuse-overlayfs"
"$PREFIX/fuse-overlayfs" --version | head -1
printf 'installed %s/fuse-overlayfs -> fuse-overlayfs-%s\n' "$PREFIX" "$FULL"

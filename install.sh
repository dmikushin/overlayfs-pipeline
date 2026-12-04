#!/usr/bin/env bash
# install.sh [--activate] PREFIX -- install the committed state of this
# repository as an immutable release PREFIX/releases/<commit12>/
# {build-snapshotter,overlay-land.sh,nmcensus.sh,nmcensus.py}; --activate
# then points PREFIX/current at it (atomic rename of a symlink).
#
# A service must run a release, never this working tree: an edit here would
# otherwise reach live landings before it is tested or committed. The release
# is built from `git archive HEAD`, so uncommitted changes cannot leak into it,
# and an existing release directory is never overwritten. The unit execs
# PREFIX/current/build-snapshotter. The build runs as the caller (in
# ~/.cache); when PREFIX is not writable by the caller (/opt/overlayfs-pipeline)
# the copy, ownership (root:root, 0555 files) and the link are done with sudo.
# Prints the entry paths.
set -euo pipefail

say() { printf 'install: %s\n' "$*" >&2; }
activate=""
[[ ${1:-} == --activate ]] && { activate=1; shift; }
(( $# == 1 )) && [[ $1 == /* ]] || { say "usage: install.sh [--activate] PREFIX (absolute)"; exit 2; }
prefix=$1
src=$(cd "$(dirname "$0")" && git rev-parse --show-toplevel)
commit=$(git -C "$src" rev-parse --short=12 HEAD)
release=$prefix/releases/$commit
[[ -z $(git -C "$src" status --porcelain --untracked-files=no) ]] ||
    say "working tree has uncommitted changes; installing HEAD $commit without them"

sudo=""
if ! mkdir -p "$prefix/releases" 2>/dev/null || [[ ! -w $prefix/releases ]]; then
    sudo="sudo -n"
    $sudo install -d -m 0755 -o root -g root "$prefix" "$prefix/releases"
fi
if [[ -e $release ]]; then
    say "$release already exists; a release is immutable"
    [[ -n $activate ]] || exit 1
else
    cache=${XDG_CACHE_HOME:-$HOME/.cache}/overlayfs-pipeline-install
    mkdir -p "$cache"
    stage=$(mktemp -d "$cache/stage-$commit.XXXXXX")
    trap 'rm -rf "$stage"' EXIT
    git -C "$src" archive HEAD | tar -x -C "$stage"
    ( cd "$stage" && GO111MODULE=on go build -trimpath -o build-snapshotter . )
    mkdir "$stage/release"
    for file in build-snapshotter overlay-land.sh nmcensus.sh nmcensus.py; do
        install -m 0555 "$stage/$file" "$stage/release/$file"
    done
    tmp=$prefix/releases/.stage-$commit.$$
    $sudo cp -a "$stage/release" "$tmp"
    [[ -z $sudo ]] || $sudo chown -R root:root "$tmp"
    $sudo chmod 0755 "$tmp"
    $sudo mv -T "$tmp" "$release"
    say "installed $commit"
fi
if [[ -n $activate ]]; then
    $sudo ln -sfn "releases/$commit" "$prefix/.current.$$"
    $sudo mv -T "$prefix/.current.$$" "$prefix/current"
    say "activated $commit: $prefix/current -> releases/$commit"
fi
printf '%s\n' "$release/build-snapshotter" "$release/overlay-land.sh" "$release/nmcensus.sh"

#!/usr/bin/env bash
# install.sh [--activate] PREFIX -- install the committed state of this
# repository as an immutable release PREFIX/releases/<commit12>/
# {build-snapshotter,overlay-land.sh,nmcensus.sh,nmcensus.py,worktree.py,SHA256SUMS};
# --activate then verifies the release against its SHA256SUMS and points
# PREFIX/current at it (atomic rename of a symlink).
#
# A service must run a release, never this working tree: an edit here would
# otherwise reach live landings before it is tested or committed. The release
# is built from `git archive HEAD`, so uncommitted changes cannot leak into it,
# and an existing release directory is never overwritten. The unit execs
# PREFIX/current/build-snapshotter.
#
# When PREFIX is not writable by the caller (/opt/overlayfs-pipeline), every
# step after `git archive` runs as root (sudo): the sources are unpacked,
# built and staged in a root-owned 0700 directory inside PREFIX/releases, so
# no process of the caller can change a release between build and install.
# The root build runs with an empty environment and PATH=/usr/bin:/bin, its
# own module cache PREFIX/.gomodcache (downloaded and verified against go.sum
# and the checksum database; needs network) and its own build cache
# PREFIX/.gocache. The sources are trusted as committed. SHA256SUMS is written
# by the same step that builds, so it detects changes made after the install,
# nothing earlier. Prints the entry paths.
set -euo pipefail

say() { printf 'install: %s\n' "$*" >&2; }
activate=""
[[ ${1:-} == --activate ]] && { activate=1; shift; }
(( $# == 1 )) && [[ $1 == /* ]] || { say "usage: install.sh [--activate] PREFIX (absolute)"; exit 2; }
prefix=$1
src=$(cd "$(dirname "$0")" && git rev-parse --show-toplevel)
commit=$(git -C "$src" rev-parse --short=12 HEAD)
release=$prefix/releases/$commit
files=(build-snapshotter overlay-land.sh nmcensus.sh nmcensus.py worktree.py)
[[ -z $(git -C "$src" status --porcelain --untracked-files=no) ]] ||
    say "working tree has uncommitted changes; installing HEAD $commit without them"

sudo=() owner=()
if ! mkdir -p "$prefix/releases" 2>/dev/null || [[ ! -w $prefix/releases ]]; then
    # Root with an empty environment and the system's PATH only: sudo here
    # keeps the caller's PATH, so a relative tool name would resolve through
    # directories the caller can write.
    sudo=(/usr/bin/sudo -n /usr/bin/env -i PATH=/usr/bin:/bin HOME=/root)
    owner=(-o root -g root)
fi
"${sudo[@]}" install -d -m 0755 "${owner[@]}" "$prefix" "$prefix/releases"

verify() {
    "${sudo[@]}" sh -c 'cd "$1" && sha256sum --quiet --strict -c SHA256SUMS' verify "$release" >&2 ||
        { say "$release does not match its SHA256SUMS (files listed above); refusing it"; exit 1; }
}

if [[ -e $release ]]; then
    say "$release already exists; a release is immutable"
    [[ -n $activate ]] || exit 1
else
    stage=$prefix/releases/.stage-$commit.$$
    "${sudo[@]}" install -d -m 0700 "${owner[@]}" "$stage"
    trap '"${sudo[@]}" rm -rf "$stage"' EXIT
    git -C "$src" archive HEAD | "${sudo[@]}" tar -x -C "$stage"
    if (( ${#sudo[@]} )); then
        # Nothing of the caller's environment: a fixed PATH (no caller-
        # writable directory before the system's), root's own module cache
        # filled from the module proxy and verified against go.sum and the
        # checksum database, root's own build cache.
        "${sudo[@]}" GO111MODULE=on GOTOOLCHAIN=local GOFLAGS=-mod=readonly \
            GOMODCACHE="$prefix/.gomodcache" GOCACHE="$prefix/.gocache" \
            sh -c 'cd "$1" && go mod download && go build -trimpath -o build-snapshotter .' build "$stage"
    else
        ( cd "$stage" && GO111MODULE=on go build -trimpath -o build-snapshotter . )
    fi
    "${sudo[@]}" install -d -m 0755 "${owner[@]}" "$stage/release"
    for file in "${files[@]}"; do
        "${sudo[@]}" install -m 0555 "${owner[@]}" "$stage/$file" "$stage/release/$file"
    done
    "${sudo[@]}" sh -c 'cd "$1" && shift && sha256sum -- "$@" > SHA256SUMS && chmod 0444 SHA256SUMS' manifest "$stage/release" "${files[@]}"
    "${sudo[@]}" mv -T "$stage/release" "$release"
    say "installed $commit"
fi
if [[ -n $activate ]]; then
    verify
    "${sudo[@]}" ln -sfn "releases/$commit" "$prefix/.current.$$"
    "${sudo[@]}" mv -T "$prefix/.current.$$" "$prefix/current"
    say "activated $commit: $prefix/current -> releases/$commit"
fi
printf '%s\n' "$release/build-snapshotter" "$release/overlay-land.sh" "$release/nmcensus.sh"

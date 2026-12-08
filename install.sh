#!/usr/bin/env bash
# install.sh [--activate] [--tool NAME]... PREFIX -- install the committed
# state of this repository as an immutable release PREFIX/releases/<commit12>/
# {build-snapshotter,overlay-land.sh,worktree.py,SHA256SUMS}, plus each
# optional tool named (`--tool nmcensus`: nmcensus.sh and nmcensus.py, a
# link census of a project's build tree; not part of the engine);
# --activate then verifies the release against its SHA256SUMS and points
# PREFIX/current at it (atomic rename of a symlink) and hands the sockets of
# every daemon running PREFIX/current/build-snapshotter over to it
# (`build-snapshotter handover PREFIX`: requests in flight finish on the old
# daemon, new ones go to the new; nothing is cut).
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
activate="" tools=()
while (( $# > 1 )); do
    case $1 in
        --activate) activate=1; shift ;;
        --tool)
            case ${2:-} in
                nmcensus) tools+=(nmcensus.sh nmcensus.py) ;;
                *) say "unknown tool '${2:-}' (known: nmcensus)"; exit 2 ;;
            esac
            shift 2 ;;
        *) break ;;
    esac
done
(( $# == 1 )) && [[ $1 == /* ]] || { say "usage: install.sh [--activate] [--tool NAME]... PREFIX (absolute)"; exit 2; }
prefix=$1
src=$(cd "$(dirname "$0")" && git rev-parse --show-toplevel)
commit=$(git -C "$src" rev-parse --short=12 HEAD)
release=$prefix/releases/$commit
files=(build-snapshotter overlay-land.sh worktree.py "${tools[@]}")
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
    # The release's identity (build-snapshotter -version, status release=);
    # a release build has no test hooks (no -tags testhooks).
    ldflags="-X main.releaseCommit=$commit -X main.releaseDate=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    if (( ${#sudo[@]} )); then
        # Nothing of the caller's environment: a fixed PATH (no caller-
        # writable directory before the system's), root's own module cache
        # filled from the module proxy and verified against go.sum and the
        # checksum database, root's own build cache.
        "${sudo[@]}" GO111MODULE=on GOTOOLCHAIN=local GOFLAGS=-mod=readonly \
            GOMODCACHE="$prefix/.gomodcache" GOCACHE="$prefix/.gocache" \
            sh -c 'cd "$1" && go mod download && go build -trimpath -ldflags "$2" -o build-snapshotter .' build "$stage" "$ldflags"
    else
        ( cd "$stage" && GO111MODULE=on go build -trimpath -ldflags "$ldflags" -o build-snapshotter . )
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
    # Running daemons of this PREFIX hand their sockets over to the new
    # release: they finish their requests in flight and exit; nothing is cut.
    # `handover` prints what happened per daemon; a daemon from before
    # socket handover is named and left running (only a restart moves it).
    "${sudo[@]}" "$release/build-snapshotter" handover "$prefix" ||
        { say "the handover of a running daemon failed (above); $prefix/current names $commit already"; exit 1; }
fi
printf '%s\n' "$release/build-snapshotter" "$release/overlay-land.sh"
[[ ! -e $release/nmcensus.sh ]] || printf '%s\n' "$release/nmcensus.sh"

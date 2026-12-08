#!/usr/bin/env bash
# install.sh [--activate] [--tool NAME]... PREFIX -- install the committed
# state of this repository as an immutable release PREFIX/releases/<commit12>/
# {build-snapshotter,overlay-land.sh,worktree.py,SHA256SUMS}, plus each
# optional tool named (`--tool nmcensus`: nmcensus.sh and nmcensus.py, a
# link census of a project's build tree; not part of the engine);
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
# nothing earlier. Prints the entry paths. Every activation records the
# release it replaces as PREFIX/previous.
#
# install.sh --rollback [RELEASE] [--config FILE] [--unit NAME|none] PREFIX
# re-points PREFIX/current to RELEASE (a <commit12> under PREFIX/releases;
# default: PREFIX/previous) without any source tree. Refused: an unknown
# release, one that fails its SHA256SUMS, and one whose `build-snapshotter
# check-state -config FILE` (default /var/lib/overlayfs-pipeline/config.json)
# does not accept the state on disk. Then PREFIX/previous names the release
# rolled back from, and the unit (default overlayfs-pipeline) is restarted:
# there is no socket handover, so requests in flight are cut. `--unit none`
# leaves the restart to the operator.
set -euo pipefail

say() { printf 'install: %s\n' "$*" >&2; }
activate="" tools=() rollback="" target="" config=/var/lib/overlayfs-pipeline/config.json unit=overlayfs-pipeline
while (( $# > 1 )); do
    case $1 in
        --activate) activate=1; shift ;;
        --rollback)
            rollback=1; shift
            if (( $# > 1 )) && [[ $1 != --* ]]; then target=$1; shift; fi ;;
        --config) config=${2:-}; shift 2 ;;
        --unit) unit=${2:-}; shift 2 ;;
        --tool)
            case ${2:-} in
                nmcensus) tools+=(nmcensus.sh nmcensus.py) ;;
                *) say "unknown tool '${2:-}' (known: nmcensus)"; exit 2 ;;
            esac
            shift 2 ;;
        *) break ;;
    esac
done
(( $# == 1 )) && [[ $1 == /* ]] || { say "usage: install.sh [--activate] [--tool NAME]... PREFIX | --rollback [RELEASE] [--config FILE] [--unit NAME|none] PREFIX (PREFIX absolute)"; exit 2; }
prefix=$1

# Root for a PREFIX the caller cannot write (see above).
sudo=() owner=()
root_if_needed() {
    if ! mkdir -p "$prefix/releases" 2>/dev/null || [[ ! -w $prefix/releases ]]; then
        # Root with an empty environment and the system's PATH only: sudo here
        # keeps the caller's PATH, so a relative tool name would resolve through
        # directories the caller can write.
        sudo=(/usr/bin/sudo -n /usr/bin/env -i PATH=/usr/bin:/bin HOME=/root)
        owner=(-o root -g root)
    fi
}

verify() {
    "${sudo[@]}" sh -c 'cd "$1" && sha256sum --quiet --strict -c SHA256SUMS' verify "$release" >&2 ||
        { say "$release does not match its SHA256SUMS (files listed above); refusing it"; exit 1; }
}

# Point PREFIX/current at releases/$1 (atomic rename), recording the release
# it replaces as PREFIX/previous.
point_current() {
    local old
    old=$(readlink "$prefix/current" 2>/dev/null || true)
    if [[ -n $old && $old != "releases/$1" ]]; then
        "${sudo[@]}" ln -sfn "$old" "$prefix/.previous.$$"
        "${sudo[@]}" mv -T "$prefix/.previous.$$" "$prefix/previous"
    fi
    "${sudo[@]}" ln -sfn "releases/$1" "$prefix/.current.$$"
    "${sudo[@]}" mv -T "$prefix/.current.$$" "$prefix/current"
}

if [[ -n $rollback ]]; then
    [[ -z $activate && ${#tools[@]} == 0 ]] || { say "--rollback takes no --activate or --tool"; exit 2; }
    root_if_needed
    from=$(readlink "$prefix/current" 2>/dev/null || true) from=${from#releases/}
    if [[ -z $target ]]; then
        target=$(readlink "$prefix/previous" 2>/dev/null || true) target=${target#releases/}
        [[ -n $target ]] || { say "rollback: $prefix/previous does not exist (no activation recorded one); name the release: --rollback RELEASE (known: $(ls "$prefix/releases" | tr '\n' ' '))"; exit 1; }
    fi
    [[ $target =~ ^[0-9a-f]{12}$ && -d $prefix/releases/$target ]] ||
        { say "rollback: unknown release '$target' (known: $(ls "$prefix/releases" | tr '\n' ' ')); refusing it"; exit 1; }
    [[ $target != "$from" ]] || { say "rollback: $target is already current; nothing changed"; exit 1; }
    release=$prefix/releases/$target
    verify
    # The target release must read the state the current one left on disk.
    check=$("${sudo[@]}" "$release/build-snapshotter" check-state -config "$config" 2>&1) ||
        { printf '%s\n' "$check" >&2; say "rollback: release $target does not accept the state of $config (above); current stays ${from:-unset}"; exit 1; }
    say "$check"
    point_current "$target"
    say "rolled back: $prefix/current ${from:-unset} -> $target; $prefix/previous -> ${from:-unchanged}"
    if [[ $unit == none ]]; then
        say "next: restart the service (systemctl restart <unit>) to run $target; it cuts requests in flight (no socket handover); undo with --rollback ${from:-RELEASE}"
    else
        say "restarting $unit: requests in flight are cut (no socket handover)"
        /usr/bin/sudo -n /usr/bin/systemctl restart "$unit" ||
            { say "restart of $unit failed: current already points at $target; fix and run systemctl restart $unit"; exit 1; }
        say "next: check the service (systemctl status $unit; build-snapshotter status); undo with --rollback ${from:-RELEASE}"
    fi
    exit 0
fi
[[ $config == /var/lib/overlayfs-pipeline/config.json && $unit == overlayfs-pipeline ]] ||
    { say "--config and --unit belong to --rollback"; exit 2; }

src=$(cd "$(dirname "$0")" && git rev-parse --show-toplevel)
commit=$(git -C "$src" rev-parse --short=12 HEAD)
release=$prefix/releases/$commit
files=(build-snapshotter overlay-land.sh worktree.py "${tools[@]}")
[[ -z $(git -C "$src" status --porcelain --untracked-files=no) ]] ||
    say "working tree has uncommitted changes; installing HEAD $commit without them"

root_if_needed
"${sudo[@]}" install -d -m 0755 "${owner[@]}" "$prefix" "$prefix/releases"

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
    point_current "$commit"
    say "activated $commit: $prefix/current -> releases/$commit"
fi
printf '%s\n' "$release/build-snapshotter" "$release/overlay-land.sh"
[[ ! -e $release/nmcensus.sh ]] || printf '%s\n' "$release/nmcensus.sh"

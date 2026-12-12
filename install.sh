#!/usr/bin/env bash
# install.sh [--activate] PREFIX -- install the committed state of this
# repository as an immutable release PREFIX/releases/<commit12>/
# {workspaced,workspace,SHA256SUMS,
# bin/fuse-overlayfs,bin/bwrap,bin/SHA256SUMS}; bin/fuse-overlayfs is the fork
# third_party/fuse-overlayfs at the commit HEAD records for the submodule
# (the folders' FUSE binary: /usr/bin/fuse-overlayfs lacks lockfile=
# and resurrects lower files), built by the invoking user (root never builds
# the fork) in a fresh private directory SCRATCH/install-build.XXXXXXXX (0700,
# made for this install and removed after it; SCRATCH:
# $OVERLAYFS_PIPELINE_SCRATCH, default CHECKOUT/.scratch) from `git archive`
# of that commit in the private submodule store, so the build never touches
# the checkout at any path; no build output of an earlier run is reused.
# The fork is C++ (CMake, C++23, Ninja): the build needs cmake and ninja from
# PATH, and nothing out of a checkout beyond its own commit.
# Only the copy into PREFIX runs as root; the sums are computed from the
# copies in PREFIX. Without cmake or ninja
# the install fails: no other fuse-overlayfs is shipped. Its sum is in
# bin/SHA256SUMS (the top-level manifest's names have no "/": a running
# daemon of an older release checks it before a handover and refuses one).
# bin/bwrap is the bubblewrap fork third_party/bubblewrap at the commit HEAD
# records for it, built the same way (cmake and ninja, by the invoking user,
# in a private directory of this install, from a clean submodule checkout of
# that commit); bin/BWRAP_COMMIT names that commit. A release's `workspace up`
# runs this bwrap unless --bwrap or $BWRAP_BIN names another one.
# bin/FORK_COMMIT names the fork commit. The first install of a fork commit
# also installs that binary as PREFIX/fuse-overlayfs-<fork12>, the clients'
# FUSE path from any release: it outlives activations and rollbacks (also to
# a release without bin/); later installs of that commit ship this file, and
# every activation checks that it equals the release's bin/fuse-overlayfs.
# --activate then verifies the release against its SHA256SUMS and points
# PREFIX/current at it (atomic rename of a symlink) and hands the sockets of
# every daemon running PREFIX/current/workspaced over to it
# (`workspaced handover PREFIX`: requests in flight finish on the old
# daemon, new ones go to the new; nothing is cut).
#
# A service must run a release, never this working tree: an edit here would
# otherwise reach live landings before it is tested or committed. The release
# is built from `git archive HEAD`, so uncommitted changes cannot leak into it,
# and an existing release directory is never overwritten. The unit execs
# PREFIX/current/workspaced.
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
# release, one that fails its SHA256SUMS, and one whose `workspaced
# check-state -config FILE` (default /var/lib/<unit>/config.json; when
# PREFIX needs root, --config is refused and check-state runs as the unit's
# user) does not accept the state on disk, or that predates check-state. Then PREFIX/previous names the release
# rolled back from, and the unit (default overlayfs-pipeline) is restarted:
# there is no socket handover, so requests in flight are cut; a failed
# restart switches current and previous back. `--unit none` leaves the
# restart to the operator.
set -euo pipefail

say() { printf 'install: %s\n' "$*" >&2; }
# The fork commit HEAD records (no checkout needed).
fork_record() {
    fork=third_party/fuse-overlayfs
    fork_commit=$(git -C "$src" ls-tree HEAD "$fork" | awk '$2 == "commit" {print $3}')
    [[ -n $fork_commit ]] || { say "HEAD $commit records no commit for $fork"; exit 1; }
}
# Before a build: the private submodule store must hold that commit.
fork_checks() {
    git -C "$src/$fork" cat-file -e "$fork_commit^{commit}" 2>/dev/null ||
        { say "$src/$fork lacks commit $fork_commit (HEAD's record); run git submodule update --init $fork"; exit 1; }
    [[ $(git -C "$src/$fork" rev-parse HEAD) == "$fork_commit" ]] ||
        { say "$src/$fork is not at the recorded commit $fork_commit (HEAD of the checkout: $(git -C "$src/$fork" rev-parse HEAD)); run git submodule update $fork"; exit 1; }
    [[ -z $(git -C "$src/$fork" status --porcelain) ]] ||
        { say "$src/$fork has local changes (git -C $src/$fork status); the fork is built only from a clean checkout of the recorded commit"; exit 1; }
}

# Build the fork as the invoking user in a fresh private directory
# ($forkbuild, removed at exit); the binary is $forkbuild/build/fuse-overlayfs.
build_fork() {
    # The fork at the recorded commit (git archive leaves submodules out),
    # built as the invoking user before anything runs as root, in a private
    # directory of this install only. The tree is C++ (CMake, C++23, Ninja);
    # the googletest and jemalloc submodules are not part of it (tests and an
    # allocator the CMakeLists.txt skips when the submodule is absent), so the
    # archive alone is a complete source tree.
    cmake=$(command -v cmake) ||
        { say "no cmake for user $(id -un): $fork cannot be built; install cmake"; exit 1; }
    ninja=$(command -v ninja) ||
        { say "no ninja for user $(id -un): $fork cannot be built; install ninja"; exit 1; }
    scratchroot=${OVERLAYFS_PIPELINE_SCRATCH:-$src/.scratch}
    mkdir -p "$scratchroot"
    forkbuild=$(mktemp -d "$scratchroot/install-build.XXXXXXXX")
    chmod 0700 "$forkbuild"
    mkdir "$forkbuild/src"
    git -C "$src/$fork" archive "$fork_commit" | tar -x -C "$forkbuild/src"
    ( cd "$forkbuild/src" && PATH=$(dirname -- "$cmake"):$(dirname -- "$ninja"):$PATH \
        "$cmake" -S . -B "$forkbuild/build" -G Ninja -DCMAKE_BUILD_TYPE=Release && \
        "$ninja" -C "$forkbuild/build" fuse-overlayfs ) ||
        { say "the build of $fork $fork_commit failed (above)"; exit 1; }
}
# The bubblewrap fork: the commit HEAD records, the same checks as the
# fuse-overlayfs fork, and a build from that commit only.
bwrap_record() {
    bwrap=third_party/bubblewrap
    bwrap_commit=$(git -C "$src" ls-tree HEAD "$bwrap" | awk '$2 == "commit" {print $3}')
    [[ -n $bwrap_commit ]] || { say "HEAD $commit records no commit for $bwrap"; exit 1; }
}
bwrap_checks() {
    git -C "$src/$bwrap" cat-file -e "$bwrap_commit^{commit}" 2>/dev/null ||
        { say "$src/$bwrap lacks commit $bwrap_commit (HEAD's record); run git submodule update --init $bwrap"; exit 1; }
    [[ $(git -C "$src/$bwrap" rev-parse HEAD) == "$bwrap_commit" ]] ||
        { say "$src/$bwrap is not at the recorded commit $bwrap_commit (HEAD of the checkout: $(git -C "$src/$bwrap" rev-parse HEAD)); run git submodule update $bwrap"; exit 1; }
    [[ -z $(git -C "$src/$bwrap" status --porcelain) ]] ||
        { say "$src/$bwrap has local changes (git -C $src/$bwrap status); the fork is built only from a clean checkout of the recorded commit"; exit 1; }
}
# Build bwrap as the invoking user in a fresh private directory
# ($bwrapbuild); the binary is $bwrapbuild/src/build/bwrap.
build_bwrap() {
    cmake=$(command -v cmake) ||
        { say "no cmake for user $(id -un): $bwrap cannot be built; install cmake"; exit 1; }
    ninja=$(command -v ninja) ||
        { say "no ninja for user $(id -un): $bwrap cannot be built; install ninja"; exit 1; }
    scratchroot=${OVERLAYFS_PIPELINE_SCRATCH:-$src/.scratch}
    mkdir -p "$scratchroot"
    bwrapbuild=$(mktemp -d "$scratchroot/install-bwrap.XXXXXXXX")
    chmod 0700 "$bwrapbuild"
    mkdir "$bwrapbuild/src"
    git -C "$src/$bwrap" archive "$bwrap_commit" | tar -x -C "$bwrapbuild/src"
    ( cd "$bwrapbuild/src" && PATH=$(dirname -- "$cmake"):$(dirname -- "$ninja"):$PATH \
        "$cmake" -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DBWRAP_TESTS=OFF && \
        "$ninja" -C build bwrap ) ||
        { say "the build of $bwrap $bwrap_commit failed (above)"; exit 1; }
}
cleanup() { [[ -z ${forkbuild:-} ]] || rm -rf -- "$forkbuild"; [[ -z ${bwrapbuild:-} ]] || rm -rf -- "$bwrapbuild"; [[ -z ${stage:-} ]] || "${sudo[@]}" rm -rf "$stage"; }
trap cleanup EXIT

activate="" rollback="" target="" config="" unit=overlayfs-pipeline
while (( $# > 1 )); do
    case $1 in
        --activate) activate=1; shift ;;
        --rollback)
            rollback=1; shift
            if (( $# > 1 )) && [[ $1 != --* ]]; then target=$1; shift; fi ;;
        --config) config=${2:-}; shift 2 ;;
        --unit) unit=${2:-}; shift 2 ;;
        *) break ;;
    esac
done
(( $# == 1 )) && [[ $1 == /* ]] || { say "usage: install.sh [--activate] PREFIX | --rollback [RELEASE] [--config FILE] [--unit NAME|none] PREFIX (PREFIX absolute)"; exit 2; }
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
    # A release from before the fork was shipped has no bin/ (rollback targets).
    [[ ! -e $release/bin ]] ||
        "${sudo[@]}" sh -c 'cd "$1/bin" && sha256sum --quiet --strict -c SHA256SUMS' verify "$release" >&2 ||
        { say "$release/bin does not match its SHA256SUMS (files listed above); refusing it"; exit 1; }
    # The clients' FUSE binary PREFIX/fuse-overlayfs-<fork12>, which outlives
    # activations and rollbacks, is the release's bin/fuse-overlayfs.
    if [[ -e $release/bin/FORK_COMMIT ]]; then
        local stable
        stable=$prefix/fuse-overlayfs-$(head -c 12 "$release/bin/FORK_COMMIT")
        "${sudo[@]}" cmp -s "$release/bin/fuse-overlayfs" "$stable" ||
            { say "$stable is missing or differs from $release/bin/fuse-overlayfs; refusing it"; exit 1; }
    fi
}

# Point PREFIX/current at releases/$1 (atomic rename), recording the release
# it replaces as PREFIX/previous.
point_current() {
    replaced=$(readlink "$prefix/current" 2>/dev/null || true)
    if [[ -n $replaced && $replaced != "releases/$1" ]]; then
        "${sudo[@]}" ln -sfn "$replaced" "$prefix/.previous.$$"
        "${sudo[@]}" mv -T "$prefix/.previous.$$" "$prefix/previous"
    fi
    "${sudo[@]}" ln -sfn "releases/$1" "$prefix/.current.$$"
    "${sudo[@]}" mv -T "$prefix/.current.$$" "$prefix/current"
    replaced=${replaced#releases/}
}

if [[ -n $rollback ]]; then
    [[ -z $activate ]] || { say "--rollback takes no --activate"; exit 2; }
    [[ $unit == none || $unit =~ ^[a-z][a-z0-9-]*$ ]] || { say "rollback: --unit '$unit' is not a unit name"; exit 2; }
    root_if_needed
    as_service=()
    if (( ${#sudo[@]} )); then
        # Root never runs a caller-chosen config: the instance's own config,
        # read by its own user (check-state only reads; nothing it touches
        # becomes root's).
        [[ -z $config ]] || { say "rollback: --config is refused when PREFIX needs root; the config is /var/lib/<unit>/config.json"; exit 2; }
        [[ $unit != none ]] || { say "rollback: --unit none is refused when PREFIX needs root; name the instance's unit"; exit 2; }
        as_service=(/usr/bin/sudo -n -u "$unit" /usr/bin/env -i PATH=/usr/bin:/bin)
    fi
    if [[ -z $config ]]; then
        [[ $unit != none ]] || { say "rollback: --unit none needs --config FILE"; exit 2; }
        config=/var/lib/$unit/config.json
    fi
    known=$(ls "$prefix/releases" | tr '\n' ' ')
    current=$(readlink "$prefix/current" 2>/dev/null || true) current=${current#releases/}
    if [[ -z $target ]]; then
        target=$(readlink "$prefix/previous" 2>/dev/null || true)
        [[ -n $target ]] || { say "rollback: $prefix/previous does not exist (no activation recorded one); name the release: --rollback RELEASE (known: $known)"; exit 1; }
        [[ $target == releases/* ]] || { say "rollback: $prefix/previous -> $target is not a release under releases/; name the release (known: $known)"; exit 1; }
        target=${target#releases/}
    fi
    [[ $target =~ ^[0-9a-f]{12}$ && -d $prefix/releases/$target ]] ||
        { say "rollback: unknown release '$target' (known: $known); refusing it"; exit 1; }
    [[ $target != "$current" ]] || { say "rollback: $target is already current; nothing changed"; exit 1; }
    release=$prefix/releases/$target
    verify
    # The target release must read the state the current one left on disk.
    if ! check=$("${as_service[@]}" "$release/workspaced" check-state -config "$config" 2>&1); then
        if [[ $check == *'unknown command \"check-state\"'* || $check == *'unknown command "check-state"'* ]]; then
            say "rollback: release $target predates check-state, so it cannot confirm it reads the state of $config; refusing it (current stays ${current:-unset})"
        else
            printf '%s\n' "$check" >&2
            say "rollback: release $target does not accept the state of $config (above); current stays ${current:-unset}"
        fi
        exit 1
    fi
    say "$check"
    oldprev=$(readlink "$prefix/previous" 2>/dev/null || true)
    point_current "$target"   # sets $replaced: what current really pointed at when switched
    from=${replaced:-unset}
    say "rolled back: $prefix/current $from -> $target; $prefix/previous -> ${replaced:-${oldprev:-unset}}"
    if [[ $unit == none ]]; then
        say "next: restart the service to run $target; the restart cuts requests in flight (no socket handover); undo with --rollback ${replaced:-RELEASE}"
    else
        say "restarting $unit: requests in flight are cut (no socket handover)"
        if ! /usr/bin/sudo -n /usr/bin/systemctl restart "$unit"; then
            if [[ -n $replaced ]]; then
                "${sudo[@]}" ln -sfn "releases/$replaced" "$prefix/.current.$$"
                "${sudo[@]}" mv -T "$prefix/.current.$$" "$prefix/current"
                if [[ -n $oldprev ]]; then
                    "${sudo[@]}" ln -sfn "$oldprev" "$prefix/.previous.$$"
                    "${sudo[@]}" mv -T "$prefix/.previous.$$" "$prefix/previous"
                fi
                say "restart of $unit failed: switched back, current -> $replaced, previous unchanged; the unit's state is whatever systemctl status $unit says"
            else
                say "restart of $unit failed and there was no release before; current stays $target"
            fi
            exit 1
        fi
        say "next: check the service (systemctl status $unit; workspaced status); undo with --rollback ${replaced:-RELEASE}"
    fi
    exit 0
fi
[[ -z $config && $unit == overlayfs-pipeline ]] ||
    { say "--config and --unit belong to --rollback"; exit 2; }

src=$(cd "$(dirname "$0")" && git rev-parse --show-toplevel)
commit=$(git -C "$src" rev-parse --short=12 HEAD)
release=$prefix/releases/$commit
files=(workspaced workspace)
fork_record
bwrap_record
stable=$prefix/fuse-overlayfs-${fork_commit:0:12}
[[ -z $(git -C "$src" status --porcelain --untracked-files=no) ]] ||
    say "working tree has uncommitted changes; installing HEAD $commit without them"

root_if_needed
"${sudo[@]}" install -d -m 0755 "${owner[@]}" "$prefix" "$prefix/releases"

if [[ -e $release ]]; then
    say "$release already exists; a release is immutable"
    [[ -n $activate ]] || exit 1
else
    # The fork's binary: PREFIX/fuse-overlayfs-<fork12> when an earlier
    # install of this fork commit made it (root's, verified against its
    # release at every activation), else a fresh build.
    if [[ -e $stable ]]; then
        forkbin=$stable
    else
        fork_checks
        build_fork
        forkbin=$forkbuild/build/fuse-overlayfs
    fi
    bwrap_checks
    build_bwrap
    stage=$prefix/releases/.stage-$commit.$$
    "${sudo[@]}" install -d -m 0700 "${owner[@]}" "$stage"
    git -C "$src" archive HEAD | "${sudo[@]}" tar -x -C "$stage"
    # The release's identity (workspaced -version, status release=);
    # a release build has no test hooks (no -tags testhooks).
    ldflags="-X build-snapshotter/internal/engine.releaseCommit=$commit -X build-snapshotter/internal/engine.releaseDate=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
    if (( ${#sudo[@]} )); then
        # Nothing of the caller's environment: a fixed PATH (no caller-
        # writable directory before the system's), root's own module cache
        # filled from the module proxy and verified against go.sum and the
        # checksum database, root's own build cache.
        "${sudo[@]}" GO111MODULE=on GOTOOLCHAIN=local GOFLAGS=-mod=readonly \
            GOMODCACHE="$prefix/.gomodcache" GOCACHE="$prefix/.gocache" \
            sh -c 'cd "$1" && go mod download && go build -trimpath -ldflags "$2" -o workspaced ./cmd/workspaced && go build -trimpath -ldflags "$2" -o workspace ./cmd/workspace' build "$stage" "$ldflags"
    else
        ( cd "$stage" && GO111MODULE=on go build -trimpath -ldflags "$ldflags" -o workspaced ./cmd/workspaced &&
            GO111MODULE=on go build -trimpath -ldflags "$ldflags" -o workspace ./cmd/workspace )
    fi
    "${sudo[@]}" install -d -m 0755 "${owner[@]}" "$stage/release" "$stage/release/bin"
    # Two programs, not one binary installed twice: workspaced (the daemon and
    # the service's commands) and workspace (the user's).
    for file in "${files[@]}"; do
        "${sudo[@]}" install -m 0555 "${owner[@]}" "$stage/$file" "$stage/release/$file"
    done
    "${sudo[@]}" install -m 0555 "${owner[@]}" "$forkbin" "$stage/release/bin/fuse-overlayfs"
    "${sudo[@]}" install -m 0555 "${owner[@]}" "$bwrapbuild/src/build/bwrap" "$stage/release/bin/bwrap"
    "${sudo[@]}" sh -c 'cd "$1" && shift && sha256sum -- "$@" > SHA256SUMS && chmod 0444 SHA256SUMS' manifest "$stage/release" "${files[@]}"
    printf '%s\n' "$fork_commit" | "${sudo[@]}" sh -c 'cat > "$1" && chmod 0444 "$1"' fork-commit "$stage/release/bin/FORK_COMMIT"
    printf '%s\n' "$bwrap_commit" | "${sudo[@]}" sh -c 'cat > "$1" && chmod 0444 "$1"' bwrap-commit "$stage/release/bin/BWRAP_COMMIT"
    "${sudo[@]}" sh -c 'cd "$1" && sha256sum -- fuse-overlayfs bwrap FORK_COMMIT BWRAP_COMMIT > SHA256SUMS && chmod 0444 SHA256SUMS' manifest "$stage/release/bin"
    "${sudo[@]}" mv -T "$stage/release" "$release"
    # Each installed file is read-only (0444) so a later handover finds no
    # unreadable one in the release left as PREFIX/previous (the caller's
    # umask, 077 under the systemd manager, made the release's own files
    # 0400: root read them, the daemon's user could not).
    "${sudo[@]}" chmod -R u+rwX,go+rX,go-w "$release"
    if [[ ! -e $stable ]]; then
        "${sudo[@]}" install -m 0555 "${owner[@]}" "$release/bin/fuse-overlayfs" "$prefix/.fuse-overlayfs.$$"
        "${sudo[@]}" mv -T "$prefix/.fuse-overlayfs.$$" "$stable"
    fi
    say "installed $commit"
fi
if [[ -n $activate ]]; then
    verify
    point_current "$commit"
    say "activated $commit: $prefix/current -> releases/$commit"
    # Running daemons of this PREFIX hand their sockets over to the new
    # release: they finish their requests in flight and exit; nothing is cut.
    # `handover` prints what happened per daemon; a daemon from before
    # socket handover is named and left running (only a restart moves it).
    "${sudo[@]}" "$release/workspaced" handover "$prefix" ||
        { say "the handover of a running daemon failed (above); $prefix/current names $commit already"; exit 1; }
fi
printf '%s\n' "$release/workspaced"

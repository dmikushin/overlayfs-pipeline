#!/usr/bin/env bash
set -euo pipefail
root=/dev/shm/openhrs-landing
warm=/dev/shm/openhrs-warm
repo=/home/marcusmae/forge/hampson_russell
# Serialize admissions, not builds. Every eighth admission closes the gate
# until current builds finish, so sustained traffic cannot starve cleanup.
exec 7>"$root/admission.lock" 8>"$root/maintenance.lock"
flock -x 7
admissions=0
if [[ -f $root/admissions ]]; then
    if ! read -r admissions < "$root/admissions" || [[ ! $admissions =~ ^[0-7]$ ]]; then
        printf 'overlay-land: invalid admission counter; scheduling maintenance\n' >&2
        admissions=0
    fi
fi
# Reserve space for a full checkpoint plus several object checks. Quota
# reports KiB; filesystem headroom can be smaller than user headroom.
headroom_ok() {
    local usage available options
    available=$(LC_ALL=C df -Pk "$root" | awk 'NR==2 {print $4}') || return 1
    [[ $available =~ ^[0-9]+$ ]] && (( available >= 8*1024*1024 )) || return 1
    options=$(findmnt -n -o OPTIONS -T "$root") || return 1
    [[ -n $options ]] || return 1
    case ,$options, in
        *,usrquota,*|*,quota,*) ;;
        *) return 0 ;;
    esac
    usage=$(LC_ALL=C quota -w -f /dev/shm 2>/dev/null | awk '$1=="tmpfs" && $2 ~ /^[0-9]+\*?$/ && $4 ~ /^[0-9]+$/ {gsub(/\*/,"",$2); print $2, $4}') || return 1
    [[ $usage =~ ^([0-9]+)\ ([0-9]+)$ ]] || return 1
    (( BASH_REMATCH[2] == 0 || BASH_REMATCH[2] - BASH_REMATCH[1] >= 8*1024*1024 ))
}
if (( admissions == 0 )) || ! headroom_ok; then
    flock -x 8
    if [[ ${1:-} != --seed ]]; then
        maintenance() {
        # Snapshot reachability is local; the published Git history is not
        # stored here. Network availability must not gate local maintenance.
        roots=()
        inventory=$("$root/build-snapshotter" list -socket "$root/plugin.sock") || return
        oid=$(git -C "$repo" rev-parse --verify refs/heads/main) || return
        if [[ $inventory == *$'\n'"flat-git-$oid"$'\tCommitted\t'* || $inventory == "flat-git-$oid"$'\tCommitted\t'* ]]; then
            roots+=("flat-git-$oid")
        else
            roots+=("git-$oid")
        fi
        if pilot=$(git -C "$repo" rev-parse --verify --quiet refs/heads/overlay-pilot); then
            roots+=("git-$pilot")
        fi
        "$root/build-snapshotter" sweep -socket "$root/plugin.sock" -state "$root/state" -apply "${roots[@]}"
        }
        if ! maintenance >>"$HOME/scratch/openhrs/overlay-sweep.log" 2>&1; then
            printf 'overlay-land: snapshot maintenance failed; see ~/scratch/openhrs/overlay-sweep.log\n' >&2
        fi
    fi
fi
if ! headroom_ok; then
    printf 'overlay-land: cannot verify at least 8 GiB of free space and user quota in /dev/shm after maintenance; build not started\n' >&2
    exit 1
fi
flock -s 8
counter=$(mktemp "$root/admissions.XXXXXX")
printf '%s\n' "$(( (admissions + 1) % 8 ))" >"$counter"
mv -T "$counter" "$root/admissions"
flock -u 7
exec 7>&-
snapshot() {
    "$root/build-snapshotter" run -socket "$root/plugin.sock" -state "$root/state" -path "$root/view" "$@"
}
if [[ ${1:-} == --seed ]]; then
    base=$(git -C "$repo" rev-parse refs/heads/main)
    [[ $(git -C "$warm" rev-parse HEAD) == "$base" ]]
    snapshot -commit "git-$base" -- bash -euc '
        cp -a -- "$1/." .
        mount --bind "$PWD" "$1"
        cd "$1"
        git submodule update --init --recursive --no-fetch
        test -z "$(git status --porcelain --ignore-submodules=none)"
        ninja -C build/linux geoview_units openblas
        ninja -C build/windows geoview_units openblas
    ' seed "$warm"
    exit
fi
ref=refs/heads/main
if [[ ${1:-} == --pilot ]]; then
    ref=refs/heads/overlay-pilot
    shift
fi
if (( $# < 2 )); then
    printf 'Usage: %s [--pilot] <commit> <target-or-object-stem>...\n' "$0" >&2
    exit 2
fi
commit=$(git -C "$repo" rev-parse --verify "$1^{commit}")
shift
base=$(git -C "$repo" rev-parse --verify "$ref")
parent=$(git -C "$repo" rev-parse "$commit^")
[[ $(git -C "$repo" rev-list --parents -1 "$commit" | wc -w) == 2 ]] || { printf 'overlay-land: expected one non-merge commit\n' >&2; exit 1; }
if git -C "$repo" diff --raw "$parent" "$commit" | awk '$1==":160000" || $2=="160000" { hit=1 } END {exit !hit}'; then
    printf 'overlay-land: submodule changes require a separately prepared base\n' >&2
    exit 1
fi
tree=$(git -C "$repo" merge-tree --write-tree --merge-base="$parent" "$base" "$commit")
[[ "$tree" != "$(git -C "$repo" rev-parse "$base^{tree}")" ]] || { printf 'overlay-land: change already present on %s\n' "$ref" >&2; exit 0; }
candidate=$(git -C "$repo" show -s --format=%B "$commit" | GIT_AUTHOR_NAME=$(git -C "$repo" show -s --format=%an "$commit") GIT_AUTHOR_EMAIL=$(git -C "$repo" show -s --format=%ae "$commit") GIT_AUTHOR_DATE=$(git -C "$repo" show -s --format=%aI "$commit") git -C "$repo" commit-tree "$tree" -p "$base")
printf 'overlay-land: checking source=%s candidate=%s parent=%s\n' "$commit" "$candidate" "$base" >&2
snapshot -generation "git-$base" -commit "git-$candidate" -- bash -euc '
    mount --bind "$PWD" "$1"
    cd "$1"
    test "$(git rev-parse HEAD)" = "$4" || { printf "overlay-land: snapshot HEAD does not match expected base %s\n" "$4" >&2; exit 1; }
    git fetch --no-tags "$2" "$3"
    git checkout --detach "$3"
    test -z "$(git status --porcelain --ignore-submodules=none)"
    shift 4
    for preset in linux windows; do
        targets=()
        for target; do
            case $target in
                *.cpp|*.cc|*.c) if [[ $preset == windows ]]; then targets+=("$target.obj"); else targets+=("$target.o"); fi ;;
                *) targets+=("$target") ;;
            esac
        done
        ninja -C "build/$preset" "${targets[@]}"
    done
    test -z "$(git status --porcelain --ignore-submodules=none)"
' land "$warm" "$repo" "$candidate" "$base" "$@"
# Only this invocation owns the snapshot: the Commit RPC above succeeded.
cleanup_unpublished() {
    local rc=$?
    trap - EXIT
    if (( rc != 0 )); then
        (
            flock 9
            for protected_ref in refs/heads/main refs/heads/overlay-pilot; do
                git -C "$repo" show-ref --verify --quiet "$protected_ref" || exit 1
                if git -C "$repo" merge-base --is-ancestor "$candidate" "$protected_ref"; then
                    exit 0
                else
                    [[ $? == 1 ]] || exit 1
                fi
            done
            "$root/build-snapshotter" remove -socket "$root/plugin.sock" "git-$candidate"
        ) 9>"$root/git-publish.lock" || printf 'overlay-land: could not reclaim git-%s; maintenance sweep required\n' "$candidate" >&2
    fi
    exit "$rc"
}
trap cleanup_unpublished EXIT
if [[ $ref == refs/heads/main ]]; then
    # Serialize only the checked-out branch update, not snapshot builds.
    (
        flock 9
        [[ $(git -C "$repo" symbolic-ref HEAD) == "$ref" && $(git -C "$repo" rev-parse "$ref") == "$base" ]] || {
            printf 'overlay-land: main moved or is not checked out; reverify on current main\n' >&2
            exit 1
        }
        # BRIEF.md is maintained locally and must survive unrelated landings.
        [[ -z $(git -C "$repo" status --porcelain --untracked-files=no -- . ':!BRIEF.md') ]] || {
            printf 'overlay-land: shared checkout has tracked changes outside BRIEF.md; publication refused\n' >&2
            exit 1
        }
        if ! git -C "$repo" diff --quiet HEAD -- BRIEF.md &&
           ! git -C "$repo" diff --quiet "$base" "$candidate" -- BRIEF.md; then
            printf 'overlay-land: candidate overlaps local BRIEF.md; publication refused\n' >&2
            exit 1
        fi
        git -C "$repo" merge --ff-only "$candidate"
    ) 9>"$root/git-publish.lock"
else
    git -C "$repo" update-ref "$ref" "$candidate" "$base"
fi
printf 'overlay-land: published %s on %s (snapshot git-%s)\n' "$candidate" "$ref" "$candidate"

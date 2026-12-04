#!/usr/bin/env bash
# Verify one commit in an OverlayFS snapshot of a warmed tree and publish it
# to a Git branch only after the exact candidate built cleanly.
#
# Configuration comes only from the environment; nothing has a default:
#   BUILD_SNAPSHOTTER          absolute path of the build-snapshotter binary
#   BUILD_SNAPSHOTTER_CONFIG   pipeline config (see `build-snapshotter init`)
#   OVERLAY_LAND_REPO          shared checkout whose main ref is published
#   OVERLAY_LAND_WARM          warmed clone with build/<preset> trees (seed source)
#   OVERLAY_LAND_MAIN_REF      e.g. refs/heads/main (must be checked out in REPO)
#   OVERLAY_LAND_PRESETS       space-separated build/<preset> directories
#   OVERLAY_LAND_SEED_TARGETS  space-separated ninja targets built by --seed
#   OVERLAY_LAND_LOCK          absolute path of the Git publication lock file
# Optional:
#   OVERLAY_LAND_PILOT_REF     ref updated by --pilot (empty: --pilot refused)
#   OVERLAY_LAND_LOCAL_FILES   space-separated paths allowed to carry local
#                              modifications in REPO (must not overlap the candidate)
#
# Ordering and speculation are done by `build-snapshotter train`; admission,
# low-space refusal and snapshot maintenance by `build-snapshotter run`.
# Exit status 75 means "refused for now, retry".
set -euo pipefail

say() { printf 'overlay-land: %s\n' "$*" >&2; }
for var in BUILD_SNAPSHOTTER BUILD_SNAPSHOTTER_CONFIG OVERLAY_LAND_REPO OVERLAY_LAND_WARM \
           OVERLAY_LAND_MAIN_REF OVERLAY_LAND_PRESETS OVERLAY_LAND_SEED_TARGETS OVERLAY_LAND_LOCK; do
    [[ -n ${!var:-} ]] || { say "configuration error: $var is not set"; exit 2; }
done
export BUILD_SNAPSHOTTER_CONFIG
bs=$BUILD_SNAPSHOTTER
repo=$OVERLAY_LAND_REPO
warm=$OVERLAY_LAND_WARM
main_ref=$OVERLAY_LAND_MAIN_REF
pilot_ref=${OVERLAY_LAND_PILOT_REF:-}
read -r -a seed_targets <<<"$OVERLAY_LAND_SEED_TARGETS"
read -r -a local_files <<<"${OVERLAY_LAND_LOCAL_FILES:-}"

# Roots for automatic maintenance: the snapshots of the published refs that
# exist. A ref without a snapshot cannot be protected and is reported.
protect_args() {
    local ref oid inventory
    inventory=$("$bs" list) || return 1
    for ref in "$main_ref" ${pilot_ref:+"$pilot_ref"}; do
        oid=$(git -C "$repo" rev-parse --verify --quiet "$ref") || continue
        if grep -q "^git-$oid"$'\t'"Committed"$'\t' <<<"$inventory"; then
            printf -- '-protect\0git-%s\0' "$oid"
        else
            say "no snapshot git-$oid for $ref; run --seed (maintenance cannot protect it)"
        fi
    done
}

if [[ ${1:-} == --sweep ]]; then
    # Manual maintenance with the published refs protected; add -apply to remove.
    shift
    mapfile -d '' -t protect < <(protect_args)
    roots=()
    for (( i = 1; i < ${#protect[@]}; i += 2 )); do roots+=("${protect[i]}"); done
    exec "$bs" sweep "$@" "${roots[@]}"
fi

if [[ ${1:-} == --seed ]]; then
    base=$(git -C "$repo" rev-parse --verify "$main_ref")
    warm_head=$(git -C "$warm" rev-parse HEAD)
    [[ $warm_head == "$base" ]] || { say "warm tree is at $warm_head, $main_ref is at $base; advance $warm first"; exit 1; }
    mapfile -d '' -t protect < <(protect_args)
    exec "$bs" run "${protect[@]}" -commit "git-$base" -- bash -euc '
        warm=$1 presets=$2
        shift 2
        cp -a -- "$warm/." .
        mount --bind "$PWD" "$warm"
        cd "$warm"
        git submodule update --init --recursive --no-fetch
        test -z "$(git status --porcelain --ignore-submodules=none)"
        for preset in $presets; do ninja -C "build/$preset" "$@"; done
    ' seed "$warm" "$OVERLAY_LAND_PRESETS" "${seed_targets[@]}"
fi

# Phases run by `build-snapshotter train` (see train.go): every landing on a
# ref is one ticket of the train named after the ref. The train verifies up
# to speculation_depth landings at once, each on the candidate in front of it,
# and publishes them in ticket order.
if [[ ${1:-} == --phase ]]; then
    ref=$2 commit=$3
    shift 3
    base=${BUILD_SNAPSHOTTER_BASE:-} candidate=${BUILD_SNAPSHOTTER_CANDIDATE:-}
    case ${BUILD_SNAPSHOTTER_PHASE:-} in
    tip)
        git -C "$repo" rev-parse --verify "$ref"
        ;;
    prepare)
        parent=$(git -C "$repo" rev-parse "$commit^")
        tree=$(git -C "$repo" merge-tree --write-tree --merge-base="$parent" "$base" "$commit") || {
            say "$commit conflicts with $ref at $base; rebase it and retry"
            exit 1
        }
        if [[ $tree == "$(git -C "$repo" rev-parse "$base^{tree}")" ]]; then
            say "change $commit already present at $base"
            exit 0
        fi
        candidate=$(git -C "$repo" show -s --format=%B "$commit" | GIT_AUTHOR_NAME=$(git -C "$repo" show -s --format=%an "$commit") GIT_AUTHOR_EMAIL=$(git -C "$repo" show -s --format=%ae "$commit") GIT_AUTHOR_DATE=$(git -C "$repo" show -s --format=%aI "$commit") git -C "$repo" commit-tree "$tree" -p "$base")
        say "prepared source=$commit candidate=$candidate parent=$base ref=$ref"
        printf '%s git-%s\n' "$candidate" "$candidate"
        ;;
    verify)
        # git-<X> is committed only after X built cleanly, so an existing
        # snapshot of this exact candidate is already its verdict.
        inventory=$("$bs" list)
        if grep -q "^git-$candidate"$'\t'"Committed"$'\t' <<<"$inventory"; then
            say "git-$candidate already verified"
            exit 0
        fi
        # Build on the nearest first-parent ancestor that has a snapshot: the
        # tip, or the verified candidate of a landing in front of this one.
        gen=""
        while read -r oid; do
            if grep -q "^git-$oid"$'\t'"Committed"$'\t' <<<"$inventory"; then gen=$oid; break; fi
        done < <(git -C "$repo" rev-list --first-parent --max-count=256 "$candidate^")
        [[ -n $gen ]] || { say "no snapshot git-<oid> for any of the 256 first-parent ancestors of $candidate; run --seed"; exit 1; }
        say "verifying candidate=$candidate on snapshot git-$gen"
        mapfile -d '' -t protect < <(protect_args)
        # exec: the train cancels this phase with SIGTERM, which `pin` passes
        # on to `run`, which then removes its active snapshot.
        exec "$bs" pin "git-$gen" -- "$bs" run "${protect[@]}" -generation "git-$gen" -commit "git-$candidate" -- bash -euc '
            warm=$1 repo=$2 candidate=$3 gen=$4 presets=$5
            shift 5
            mount --bind "$PWD" "$warm"
            cd "$warm"
            test "$(git rev-parse HEAD)" = "$gen" || { printf "overlay-land: snapshot HEAD does not match its name git-%s\n" "$gen" >&2; exit 1; }
            git fetch --no-tags "$repo" "$candidate"
            git checkout --detach "$candidate"
            test -z "$(git status --porcelain --ignore-submodules=none)"
            for preset in $presets; do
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
        ' land "$warm" "$repo" "$candidate" "$gen" "$OVERLAY_LAND_PRESETS" "$@"
        ;;
    publish)
        # Publication is a compare-and-swap on the ref alone; the shared
        # checkout's HEAD, index and work tree are never a precondition. A
        # checkout attached to the ref is then brought along only when safe.
        (
            flock 9
            sync=""
            head_ref=$(git -C "$repo" symbolic-ref -q HEAD) || head_ref=""
            if [[ $head_ref != "$ref" ]]; then
                sync="checkout HEAD is ${head_ref:-detached at $(git -C "$repo" rev-parse --short HEAD)}, not $ref"
            else
                exclude=()
                for file in "${local_files[@]}"; do exclude+=(":!$file"); done
                if [[ -n $(git -C "$repo" status --porcelain --untracked-files=no -- . "${exclude[@]}") ]]; then
                    sync="checkout has tracked changes outside OVERLAY_LAND_LOCAL_FILES"
                fi
                for file in "${local_files[@]}"; do
                    if [[ -z $sync ]] && ! git -C "$repo" diff --quiet HEAD -- "$file" &&
                       ! git -C "$repo" diff --quiet "$base" "$candidate" -- "$file"; then
                        sync="candidate changes locally modified $file"
                    fi
                done
            fi
            git -C "$repo" update-ref -m "overlay-land: publish $candidate" "$ref" "$candidate" "$base" || {
                say "$ref is no longer $base; publication refused"
                exit 1
            }
            if [[ -n $sync ]]; then
                say "published; shared checkout $repo not updated: $sync"
            elif ! git -C "$repo" read-tree -m -u "$base" "$candidate"; then
                say "published; updating shared checkout $repo failed (read-tree $base -> $candidate); inspect git status there"
            fi
        ) 9>"$OVERLAY_LAND_LOCK"
        say "published $candidate on $ref (snapshot git-$candidate)"
        ;;
    discard)
        # Reclaim an unpublished candidate unless a published ref contains it.
        "$bs" list | grep -q "^git-$candidate"$'\t' || exit 0
        (
            flock 9
            for protected_ref in "$main_ref" ${pilot_ref:+"$pilot_ref"}; do
                git -C "$repo" show-ref --verify --quiet "$protected_ref" || continue
                if git -C "$repo" merge-base --is-ancestor "$candidate" "$protected_ref"; then
                    exit 0
                else
                    [[ $? == 1 ]] || exit 1
                fi
            done
            "$bs" remove -apply "git-$candidate"
        ) 9>"$OVERLAY_LAND_LOCK" || say "could not reclaim git-$candidate now; the next sweep reclaims it once unpinned"
        ;;
    *)
        say "unknown train phase '${BUILD_SNAPSHOTTER_PHASE:-}'"
        exit 2
        ;;
    esac
    exit 0
fi

ref=$main_ref
if [[ ${1:-} == --pilot ]]; then
    [[ -n $pilot_ref ]] || { say "--pilot requires OVERLAY_LAND_PILOT_REF"; exit 2; }
    ref=$pilot_ref
    shift
fi
if (( $# < 2 )); then
    printf 'Usage: %s [--pilot] <commit> <target-or-object-stem>...\n       %s --seed\n       %s --sweep [-apply]\n' "$0" "$0" "$0" >&2
    exit 2
fi
commit=$(git -C "$repo" rev-parse --verify "$1^{commit}")
shift
[[ $(git -C "$repo" rev-list --parents -1 "$commit" | wc -w) == 2 ]] || { say "expected one non-merge commit"; exit 1; }
if git -C "$repo" diff --raw "$commit^" "$commit" | awk '$1==":160000" || $2=="160000" { hit=1 } END {exit !hit}'; then
    say "submodule changes require a separately prepared base"
    exit 1
fi
# Exit 75: the train is full or a wait exceeded publication_wait_seconds.
exec "$bs" train -name "${ref//\//.}" -- "$0" --phase "$ref" "$commit" "$@"

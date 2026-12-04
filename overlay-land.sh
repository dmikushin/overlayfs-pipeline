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
#   OVERLAY_LAND_OBJECT_SUFFIXES  space-separated <preset>=<suffix>, one per
#                              preset: a target named by a C/C++ source path is
#                              built as <path><suffix> in that preset (e.g.
#                              "linux=.o windows=.obj")
#   OVERLAY_LAND_SEED_TARGETS  space-separated ninja targets built by --seed
#   OVERLAY_LAND_LOCK          absolute path of the Git publication lock file
# Optional:
#   OVERLAY_LAND_PILOT_REF     ref updated by --pilot (empty: --pilot refused)
#   OVERLAY_LAND_LOCAL_FILES   space-separated paths allowed to carry local
#                              modifications in REPO (must not overlap the candidate)
#   OVERLAY_LAND_COVER         script run in the snapshot after the named targets
#                              built: COVER <base> <candidate> <preset>...; a
#                              non-zero status rejects the candidate
#
# Every ref update and shared-checkout update runs with OVERLAY_LAND_PUBLISH=1,
# the token a reference-transaction hook in REPO may require for writing the
# published refs.
#
# Ordering and speculation are done by `build-snapshotter train`; admission,
# low-space refusal and snapshot maintenance by `build-snapshotter run`.
# Exit status 75 means "refused for now, retry".
set -euo pipefail

say() { printf 'overlay-land: %s\n' "$*" >&2; }
# test_pause NAME: with OVERLAY_LAND_TEST_PAUSE=NAME:DIR (tests only), create
# DIR/NAME.reached and wait for DIR/NAME.release, so a test can interleave
# another operation at exactly this point.
test_pause() {
    [[ ${OVERLAY_LAND_TEST_PAUSE:-} == "$1":* ]] || return 0
    local dir=${OVERLAY_LAND_TEST_PAUSE#*:}
    : >"$dir/$1.reached"
    while [[ ! -e $dir/$1.release ]]; do sleep 0.05; done
}

# advance REPO REF BASE CANDIDATE: compare-and-swap REF from BASE to
# CANDIDATE (exit status 75 when REF is no longer BASE), then move a checkout
# attached to REF along only when that is safe; otherwise say why it was left
# alone. local_files are the paths allowed to carry local modifications.
advance() {
    local repo=$1 ref=$2 base=$3 candidate=$4 sync="" head_ref file
    if [[ $(git -C "$repo" config --bool core.bare) == true ]]; then
        sync=bare
    elif ! head_ref=$(git -C "$repo" symbolic-ref -q HEAD) || [[ $head_ref != "$ref" ]]; then
        sync="checkout HEAD is ${head_ref:-detached at $(git -C "$repo" rev-parse --short HEAD)}, not $ref"
    else
        local exclude=()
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
    OVERLAY_LAND_PUBLISH=1 git -C "$repo" update-ref -m "overlay-land: publish $candidate" "$ref" "$candidate" "$base" || {
        say "$ref is no longer $base; publication refused"
        return 75
    }
    if [[ $sync == bare ]]; then
        :
    elif [[ -n $sync ]]; then
        say "published; shared checkout $repo not updated: $sync"
    elif ! OVERLAY_LAND_PUBLISH=1 git -C "$repo" read-tree -m -u "$base" "$candidate"; then
        say "published; updating shared checkout $repo failed (read-tree $base -> $candidate); inspect git status there"
    fi
}

# --mirror CANONICAL REF [LOCAL_FILE]...: run by a client (as the user) in
# its own repository after the service published REF in the CANONICAL
# repository: fast-forward the repository's REF to the canonical one, and its
# checkout as a publication would. Needs no pipeline configuration.
if [[ ${1:-} == --mirror ]]; then
    canonical=$2 ref=$3
    shift 3
    local_files=("$@")
    common=$(git rev-parse --path-format=absolute --git-common-dir)
    repo=$common
    [[ $(git -C "$common" config --bool core.bare) == true ]] || repo=$(dirname "$common")
    (
        flock 9
        # The canonical repository belongs to the service user; name it safe.
        git -c safe.directory="$canonical" -C "$repo" fetch -q --no-tags "$canonical" "$ref"
        new=$(git -C "$repo" rev-parse --verify FETCH_HEAD^{commit})
        old=$(git -C "$repo" rev-parse --verify -q "$ref^{commit}") || old=""
        if [[ -z $old ]]; then
            OVERLAY_LAND_PUBLISH=1 git -C "$repo" update-ref -m "overlay-land: mirror $canonical" "$ref" "$new" ""
        elif [[ $old != "$new" ]]; then
            git -C "$repo" merge-base --is-ancestor "$old" "$new" ||
                { say "$ref in $repo is at $old, which is not an ancestor of $new in $canonical; not mirrored"; exit 1; }
            advance "$repo" "$ref" "$old" "$new"
        fi
        say "mirrored $ref at $new from $canonical into $repo"
    ) 9>"$common/overlay-land-mirror.lock"
    exit
fi

for var in BUILD_SNAPSHOTTER BUILD_SNAPSHOTTER_CONFIG OVERLAY_LAND_REPO OVERLAY_LAND_WARM \
           OVERLAY_LAND_MAIN_REF OVERLAY_LAND_PRESETS OVERLAY_LAND_OBJECT_SUFFIXES OVERLAY_LAND_SEED_TARGETS OVERLAY_LAND_LOCK; do
    [[ -n ${!var:-} ]] || { say "configuration error: $var is not set"; exit 2; }
done
export BUILD_SNAPSHOTTER_CONFIG
bs=$BUILD_SNAPSHOTTER
repo=$OVERLAY_LAND_REPO
warm=$OVERLAY_LAND_WARM
main_ref=$OVERLAY_LAND_MAIN_REF
pilot_ref=${OVERLAY_LAND_PILOT_REF:-}
cover=${OVERLAY_LAND_COVER:-}
[[ -z $cover || ( $cover == /* && -r $cover ) ]] || { say "configuration error: OVERLAY_LAND_COVER must be an absolute path of a readable script"; exit 2; }
read -r -a seed_targets <<<"$OVERLAY_LAND_SEED_TARGETS"
for preset in $OVERLAY_LAND_PRESETS; do
    [[ " $OVERLAY_LAND_OBJECT_SUFFIXES " =~ \ $preset=([^ ]+)\  ]] ||
        { say "configuration error: OVERLAY_LAND_OBJECT_SUFFIXES has no <suffix> for preset $preset (expected $preset=<suffix>)"; exit 2; }
done
read -r -a local_files <<<"${OVERLAY_LAND_LOCAL_FILES:-}"

# The snapshot of each published ref is a named root of the snapshotter
# (`root <ref with / as .> git-<oid>`), set under the publication lock right
# after the ref moves, so every sweep protects the current tip.
#
# OVERLAY_LAND_NAMESPACE (optional; the daemon sets it to the project name)
# prefixes every snapshot, named root and train name of this adapter, so
# projects sharing one pipeline never share or overwrite each other's
# snapshots, roots or landing queues, even when their histories share commits.
ns=${OVERLAY_LAND_NAMESPACE:+$OVERLAY_LAND_NAMESPACE.}
snap=${ns}git-
root_name() { printf '%s%s' "$ns" "${1//\//.}"; }

if [[ ${1:-} == --sweep ]]; then
    # Manual maintenance; the named roots are protected. Add -apply to remove.
    shift
    exec "$bs" sweep "$@"
fi

if [[ ${1:-} == --seed-warm ]]; then
    # The service's own seed, built like every landing: in a snapshot, inside
    # the build sandbox (the configure command and seed targets are project
    # code). The snapshot starts from the ref's current seeded snapshot (or
    # empty), is moved to the tip of the main ref, configured with
    # OVERLAY_LAND_CONFIGURE (a bash script run in the tree at the warm path),
    # built, checked clean, committed as git-<tip> and only then made the
    # ref's named root. The warm path itself stays an empty mount point.
    # Seeds of one project run one at a time.
    exec 8>>"$OVERLAY_LAND_LOCK.seed"
    flock 8
    mkdir -p "$warm"
    chmod 0700 "$warm"
    # A landing may publish between these two reads; the check before the
    # root update (ref still at tip, root still prev) catches that.
    tip=$(git -C "$repo" rev-parse --verify "$main_ref^{commit}")
    test_pause seed-between-reads
    prev=$("$bs" root "$(root_name "$main_ref")" 2>/dev/null) || prev=""
    if [[ $prev == "${snap}$tip" ]]; then
        say "${snap}$tip is already the seeded snapshot of $main_ref"
        exit 0
    fi
    exec "$bs" pin "${snap}$tip" -- "$0" --seed-warm-pinned "$tip" "$prev"
fi
if [[ ${1:-} == --seed-warm-pinned ]]; then
    tip=$2 prev=$3
    generation=()
    [[ -z $prev ]] || generation=(-generation "$prev")
    # A committed snapshot of exactly this tip is a finished seed (it is
    # committed only after a clean build) whose root update did not happen,
    # e.g. because its client died: resume at the root update.
    if "$bs" list | awk -F'\t' -v name="${snap}$tip" '$1 == name && $2 == "Committed" { found = 1 } END { exit !found }'; then
        say "${snap}$tip is already built; setting the root only"
    else
    "$bs" run "${generation[@]}" -commit "${snap}$tip" -- bash -euc '
        warm=$1 repo=$2 tip=$3 presets=$4 configure=$5
        shift 5
        mount --bind "$PWD" "$warm"
        cd "$warm"
        [ -e .git ] || git init -q .
        git fetch -q --no-tags "$repo" "$tip"
        git checkout -q --detach "$tip"
        git submodule update -q --init --recursive
        [ -z "$configure" ] || bash -euc "$configure"
        for preset in $presets; do ninja -C "build/$preset" "$@"; done
        dirty=$(git status --porcelain --ignore-submodules=none)
        test -z "$dirty" || { printf "overlay-land: the seed of %s left changes in the tree:\n%s\n" "$tip" "$dirty" >&2; exit 1; }
    ' seed "$warm" "$repo" "$tip" "$OVERLAY_LAND_PRESETS" "${OVERLAY_LAND_CONFIGURE:-}" "${seed_targets[@]}"
    fi
    # Under the publication lock, and only if both the ref and its root are
    # still what this seed read: a landing that published meanwhile moved
    # them to a newer tip, which an older seed must not replace.
    (
        flock 9
        current=$("$bs" root "$(root_name "$main_ref")" 2>/dev/null) || current=""
        head=$(git -C "$repo" rev-parse --verify "$main_ref^{commit}")
        if [[ $current != "$prev" || $head != "$tip" ]]; then
            say "seed of $tip superseded: $main_ref is at $head and its root $(root_name "$main_ref") at ${current:-none} (the seed read $tip and ${prev:-none}); root left alone, ${snap}$tip is reclaimed by a sweep"
            exit 0
        fi
        "$bs" root "$(root_name "$main_ref")" "${snap}$tip"
    ) 9>"$OVERLAY_LAND_LOCK"
    exit
fi

if [[ ${1:-} == --seed ]]; then
    base=$(git -C "$repo" rev-parse --verify "$main_ref")
    warm_head=$(git -C "$warm" rev-parse HEAD)
    [[ $warm_head == "$base" ]] || { say "warm tree is at $warm_head, $main_ref is at $base; advance $warm first"; exit 1; }
    for preset in $OVERLAY_LAND_PRESETS; do
        [[ -f $warm/build/$preset/build.ninja ]] ||
            { say "warm tree has no configured preset $preset ($warm/build/$preset/build.ninja is missing); configure it before --seed, a generation without it fails every landing on that preset"; exit 1; }
    done
    # Pinned until it is the named root of the ref.
    exec "$bs" pin "${snap}$base" -- "$0" --seed-pinned "$base"
fi
if [[ ${1:-} == --seed-pinned ]]; then
    base=$2
    # The warm tree is shared and mutable: the copy is checked, not the
    # source, so a snapshot named git-<base> always holds exactly <base>.
    "$bs" run -commit "${snap}$base" -- bash -euc '
        warm=$1 base=$2 presets=$3
        shift 3
        cp -a -- "$warm/." .
        mount --bind "$PWD" "$warm"
        cd "$warm"
        head=$(git rev-parse --verify HEAD) && test "$head" = "$base" ||
            { printf "overlay-land: seed copy of %s is at %s, not %s; the warm tree moved during --seed\n" "$warm" "${head:-no commit}" "$base" >&2; exit 1; }
        git submodule update --init --recursive --no-fetch
        dirty=$(git status --porcelain --ignore-submodules=none)
        test -z "$dirty" || { printf "overlay-land: warm tree %s has local changes; seed refused:\n%s\n" "$warm" "$dirty" >&2; exit 1; }
        for preset in $presets; do ninja -C "build/$preset" "$@"; done
    ' seed "$warm" "$base" "$OVERLAY_LAND_PRESETS" "${seed_targets[@]}"
    exec "$bs" root "$(root_name "$main_ref")" "${snap}$base"
fi

if [[ ${1:-} == --exec ]]; then
    # Run a command in a throwaway snapshot at the tip of the main ref, with
    # the tree at the warm path: built on the snapshot of the ref's named root
    # (pinned), moved to the tip when the ref is ahead of it, discarded after.
    # -o DIR: the command writes its results into the empty directory
    # $OVERLAY_LAND_OUT, which is extracted into DIR afterwards (--tar-out
    # writes them as a tar stream on stdout instead; the command's own stdout
    # then goes to stderr).
    shift
    tar_out=""
    if [[ ${1:-} == -o ]]; then
        out=${2:?-o needs DIR}
        shift 2
        [[ ${1:-} == -- ]] && shift
        mkdir -p "$out"
        "$0" --exec --tar-out -- "$@" | tar -x -C "$out"
        exit
    fi
    [[ ${1:-} == --tar-out ]] && { tar_out=1; shift; }
    [[ ${1:-} == -- ]] && shift
    (( $# )) || { say "usage: $0 --exec [-o DIR | --tar-out] [--] COMMAND [ARG]..."; exit 2; }
    tip=$(git -C "$repo" rev-parse --verify "$main_ref")
    tip_snap=$("$bs" root "$(root_name "$main_ref")")
    exec "$bs" pin "$tip_snap" -- "$bs" run -generation "$tip_snap" -- bash -euc '
        warm=$1 repo=$2 tip=$3 tar_out=$4
        shift 4
        view=$PWD
        mount --bind "$view" "$warm"
        cd "$warm"
        if [[ $(git rev-parse HEAD) != "$tip" ]]; then
            git fetch -q --no-tags "$repo" "$tip"
            git checkout -q --detach "$tip"
        fi
        [[ -n $tar_out ]] || exec "$@"
        # The view path is free once the snapshot is bound at the warm path.
        mount -t tmpfs overlay-land-out "$view"
        export OVERLAY_LAND_OUT=$view
        "$@" >&2
        tar -C "$OVERLAY_LAND_OUT" -cf - .
    ' exec "$warm" "$repo" "$tip" "$tar_out" "$@"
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
        if ! tree=$(git -C "$repo" merge-tree --write-tree --name-only --merge-base="$parent" "$base" "$commit"); then
            say "$commit conflicts with $ref at $base; rebase it and retry:"
            printf '%s\n' "$tree" | sed -n '2,/^$/p' | sed '/^$/d; s/^/  conflict: /' >&2
            exit 1
        fi
        if [[ $tree == "$(git -C "$repo" rev-parse "$base^{tree}")" ]]; then
            say "the change of $commit (its diff against $parent) is already contained in $base; nothing to land"
            exit 0
        fi
        # The committer is the change's own committer unless the environment
        # names one: the service user has no Git identity of its own.
        candidate=$(git -C "$repo" show -s --format=%B "$commit" | GIT_AUTHOR_NAME=$(git -C "$repo" show -s --format=%an "$commit") GIT_AUTHOR_EMAIL=$(git -C "$repo" show -s --format=%ae "$commit") GIT_AUTHOR_DATE=$(git -C "$repo" show -s --format=%aI "$commit") \
            GIT_COMMITTER_NAME=${GIT_COMMITTER_NAME:-$(git -C "$repo" show -s --format=%cn "$commit")} \
            GIT_COMMITTER_EMAIL=${GIT_COMMITTER_EMAIL:-$(git -C "$repo" show -s --format=%ce "$commit")} \
            git -C "$repo" commit-tree "$tree" -p "$base")
        say "prepared source=$commit candidate=$candidate parent=$base ref=$ref"
        printf '%s %s%s\n' "$candidate" "$snap" "$candidate"
        ;;
    verify)
        # git-<X> is committed only after X built cleanly, so an existing
        # snapshot of this exact candidate is already its verdict.
        # The generation of <oid> is git-<oid>, or flat-git-<oid> once the
        # snapshotter flattened its chain and a sweep removed the chain; the
        # snapshotter resolves git-<oid> to either for pin and run.
        inventory=$("$bs" list)
        has_generation() { grep -qE "^(flat-)?${snap//./\\.}$1"$'\t'"Committed"$'\t' <<<"$inventory"; }
        if has_generation "$candidate"; then
            say "${snap}$candidate already verified"
            exit 0
        fi
        # Build on the nearest first-parent ancestor that has a snapshot: the
        # tip, or the verified candidate of a landing in front of this one.
        gen=""
        while read -r oid; do
            if has_generation "$oid"; then gen=$oid; break; fi
        done < <(git -C "$repo" rev-list --first-parent --max-count=256 "$candidate^")
        if [[ -z $gen ]]; then
            committed=$(awk -F'\t' '$2 == "Committed" {print $1}' <<<"$inventory" | head -5 | tr '\n' ' ')
            say "no generation (git-<oid> or flat-git-<oid>) for any of the 256 first-parent ancestors of $candidate; committed snapshots: ${committed:-none}; run --seed at the tip"
            exit 1
        fi
        say "verifying candidate=$candidate on snapshot ${snap}$gen"
        # exec: the train cancels this phase with SIGTERM, which `pin` passes
        # on to `run`, which then removes its active snapshot.
        exec "$bs" pin "${snap}$gen" -- "$bs" run -generation "${snap}$gen" -commit "${snap}$candidate" -- bash -euc '
            warm=$1 repo=$2 candidate=$3 gen=$4 base=$5 presets=$6 cover=$7 suffixes=" $8 "
            shift 8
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
                        *.cpp|*.cc|*.cxx|*.c)
                            [[ $suffixes =~ \ $preset=([^ ]+)\  ]]
                            targets+=("$target${BASH_REMATCH[1]}") ;;
                        *) targets+=("$target") ;;
                    esac
                done
                # Regenerate the manifest first, so an object stem of a source file
                # the commit adds (new to a CONFIGURE_DEPENDS glob) is a known target.
                ninja -C "build/$preset" build.ninja >/dev/null
                ninja -C "build/$preset" "${targets[@]}"
            done
            # Every consumer of a file this landing changes, not only the named targets.
            [[ -z $cover ]] || bash "$cover" "$base" "$candidate" $presets
            test -z "$(git status --porcelain --ignore-submodules=none)"
        ' land "$warm" "$repo" "$candidate" "$gen" "$base" "$OVERLAY_LAND_PRESETS" "$cover" "$OVERLAY_LAND_OBJECT_SUFFIXES" "$@"
        ;;
    publish)
        # Publication is a compare-and-swap on the ref alone; the shared
        # checkout's HEAD, index and work tree are never a precondition. A
        # checkout attached to the ref is then brought along only when safe.
        (
            flock 9
            advance "$repo" "$ref" "$base" "$candidate" || exit
            # The train still pins git-<candidate>, so no sweep can take it before this.
            "$bs" root "$(root_name "$ref")" "${snap}$candidate" ||
                say "published; named root $(root_name "$ref") NOT moved to ${snap}$candidate: sweeps do not protect the new tip"
        ) 9>"$OVERLAY_LAND_LOCK"
        say "published $candidate on $ref (snapshot ${snap}$candidate)"
        ;;
    discard)
        # Reclaim an unpublished candidate unless a published ref contains it.
        inventory=$("$bs" list)  # not piped into grep -q: SIGPIPE under pipefail read as "absent"
        awk -F'\t' -v name="$snap$candidate" '$1 == name { found = 1 } END { exit !found }' <<<"$inventory" || exit 0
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
            "$bs" remove -apply "${snap}$candidate"
        ) 9>"$OVERLAY_LAND_LOCK" || say "could not reclaim ${snap}$candidate now; the next sweep reclaims it once unpinned"
        ;;
    *)
        say "unknown train phase '${BUILD_SNAPSHOTTER_PHASE:-}'"
        exit 2
        ;;
    esac
    exit 0
fi

# --land names this mode explicitly (the daemon always passes it, so no
# argument of a request can select another mode).
[[ ${1:-} == --land ]] && shift
ref=$main_ref
if [[ ${1:-} == --pilot ]]; then
    [[ -n $pilot_ref ]] || { say "--pilot requires OVERLAY_LAND_PILOT_REF"; exit 2; }
    ref=$pilot_ref
    shift
fi
if (( $# < 2 )); then
    printf 'Usage: %s [--pilot] <commit> <target-or-object-stem>...\n       %s --seed\n       %s --sweep [-apply]\n       %s --exec [--] COMMAND [ARG]...\n' "$0" "$0" "$0" "$0" >&2
    exit 2
fi
# Resolve the commit where the caller stands: HEAD or a branch name given from
# a worker worktree means that worktree's commit, not the shared checkout's.
# Worktrees share the object store with REPO.
where=$(git rev-parse --show-toplevel 2>/dev/null) || where=""
if [[ -z $where ]] || ! commit=$(git rev-parse --verify --quiet "$1^{commit}" 2>/dev/null) || ! git -C "$repo" cat-file -e "$commit^{commit}" 2>/dev/null; then
    where=$repo
    commit=$(git -C "$repo" rev-parse --verify "$1^{commit}")
fi
subject=$(git -C "$repo" show -s --format=%s "$commit")
say "landing $commit \"$subject\" ('$1' resolved in $where)"
# A commit already in the ref's history is never a change to land: it is the
# wrong commit (typically HEAD resolved in a checkout that sits on the ref).
# Reporting it as "already present" with status 0 made callers believe their
# own, different change had landed.
if git -C "$repo" merge-base --is-ancestor "$commit" "$ref"; then
    say "refused: $commit is already part of $ref's history, so it cannot be the change you meant to land; '$1' resolved in $where. Pass the hash of your commit, or run from the worktree that holds it."
    exit 1
fi
shift
[[ $(git -C "$repo" rev-list --parents -1 "$commit" | wc -w) == 2 ]] || { say "expected one non-merge commit"; exit 1; }
if git -C "$repo" diff --raw "$commit^" "$commit" | awk '$1==":160000" || $2=="160000" { hit=1 } END {exit !hit}'; then
    say "submodule changes require a separately prepared base"
    exit 1
fi
# A change that truncates a non-empty file to nothing is refused: that is how
# an exhausted quota showed up in commits (files written as empty).
empty_blob=$(git -C "$repo" hash-object -t blob --stdin </dev/null)
emptied=$(git -C "$repo" diff --raw --no-renames --no-abbrev "$commit^" "$commit" |
    awk -v e="$empty_blob" -F'\t' '{ split($1, f, " "); if (f[5] == "M" && f[3] != e && f[4] == e) print $2 }')
if [[ -n $emptied ]]; then
    say "refused: $commit turns non-empty files into empty ones: $(tr '\n' ' ' <<<"$emptied")(truncated by a full disk or quota?)"
    exit 1
fi
# Exit 75: the train is full or a wait exceeded publication_wait_seconds.
exec "$bs" train -name "$(root_name "$ref")" -- "$0" --phase "$ref" "$commit" "$@"

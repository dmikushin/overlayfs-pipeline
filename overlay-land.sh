#!/usr/bin/env bash
# The landing adapter of one project: seed, run commands at the tip, and land
# commits on the project's published line, each verified in an OverlayFS
# snapshot at the project's build path before it is published. The pipeline
# knows nothing about how the project builds: the project's own seed and
# verify scripts (declared in its overlayfs-pipeline.yml) decide that.
#
# The daemon runs this script with the project's settings in the environment
# (project.go `environ`); nothing has a default:
#   BUILD_SNAPSHOTTER          absolute path of the build-snapshotter binary
#   BUILD_SNAPSHOTTER_CONFIG   pipeline config
#   OVERLAY_LAND_PROJECT       project name
#   OVERLAY_LAND_REPO          canonical bare repository
#   OVERLAY_LAND_REF           the published line (internal to the pipeline)
#   OVERLAY_LAND_PATH          build path: where the tree appears in every build
#   OVERLAY_LAND_SEED          seed script, relative to the tree
#   OVERLAY_LAND_VERIFY        verify script, relative to the tree
#   OVERLAY_LAND_LOCK          the project's state lock (publication takes it)
#   OVERLAY_LAND_MAINT_LOCK    the snapshotter's maintenance lock (publication
#                              takes it shared first: one lock order everywhere,
#                              maintenance -> project state)
#   OVERLAY_LAND_LOCK_TIMEOUT  seconds to wait for the maintenance lock
#   OVERLAY_LAND_EPOCH         the epoch this landing builds in
#   OVERLAY_LAND_PREFIX        snapshot name prefix, <project>.<epoch>.git-
#   OVERLAY_LAND_TRAIN         train name
#   OVERLAY_LAND_TRAIN_FLAGS   extra train flags (project limits), may be empty
#
# Hooks run inside the build sandbox at OVERLAY_LAND_PATH, from the tree being
# built: the seed with PIPELINE_TIP=<oid> and no arguments; verify with
# PIPELINE_BASE=<oid> PIPELINE_CANDIDATE=<oid> and the landing's own arguments
# verbatim. Their exit status decides.
#
# Ordering and speculation are done by `build-snapshotter train`; admission,
# low-space refusal and snapshot maintenance by `build-snapshotter run`.
# Exit status 75 means "refused for now, retry".
set -euo pipefail

# Messages to the client never change an outcome: a client whose stderr cannot
# take them (non-blocking and full, or closed) must not turn a publication
# that succeeded into a failure under set -e.
# The write runs in a subshell, so a SIGPIPE (the client closed its stderr)
# ends only that subshell, never this script; the message goes to the
# original stderr (fd 3), bash's own complaint about a failed write nowhere.
say() { (printf 'overlay-land: %s\n' "$*" >&3) 3>&2 2>/dev/null || true; }
for var in BUILD_SNAPSHOTTER BUILD_SNAPSHOTTER_CONFIG OVERLAY_LAND_PROJECT OVERLAY_LAND_REPO OVERLAY_LAND_REF \
           OVERLAY_LAND_PATH OVERLAY_LAND_SEED OVERLAY_LAND_VERIFY OVERLAY_LAND_LOCK OVERLAY_LAND_MAINT_LOCK OVERLAY_LAND_LOCK_TIMEOUT OVERLAY_LAND_PREFIX OVERLAY_LAND_EPOCH OVERLAY_LAND_TRAIN; do
    [[ -n ${!var:-} ]] || { say "configuration error: $var is not set"; exit 2; }
done
export BUILD_SNAPSHOTTER_CONFIG
bs=$BUILD_SNAPSHOTTER
repo=$OVERLAY_LAND_REPO
ref=$OVERLAY_LAND_REF
path=$OVERLAY_LAND_PATH
snap=$OVERLAY_LAND_PREFIX
read -r -a train_flags <<<"${OVERLAY_LAND_TRAIN_FLAGS:-}"

if [[ ${1:-} == --seed ]]; then
    # Seed TIP: in a fresh snapshot inside the build sandbox, check out TIP at
    # the build path, run the project's seed script, require a clean tree,
    # commit <prefix><TIP>. `up`, the only caller, creates the build path
    # (without following symlinks), leases the snapshot until its epoch is
    # recorded, and holds the project's lock.
    tip=${2:?--seed needs TIP}
    if "$bs" list | awk -F'\t' -v name="${snap}$tip" '$1 == name && $2 == "Committed" { found = 1 } END { exit !found }'; then
        say "${snap}$tip is already seeded"
        exit 0
    fi
    exec "$bs" run -commit "${snap}$tip" -- bash -euc '
        path=$1 repo=$2 tip=$3 seed=$4
        mount --bind "$PWD" "$path"
        cd "$path"
        git init -q .
        git fetch -q --no-tags "$repo" "$tip"
        git checkout -q --detach "$tip"
        git submodule update -q --init --recursive
        PIPELINE_TIP=$tip "./$seed"
        dirty=$(git status --porcelain --ignore-submodules=none)
        test -z "$dirty" || { printf "overlay-land: the seed of %s left changes in the tree:\n%s\n" "$tip" "$dirty" >&2; exit 1; }
    ' seed "$path" "$repo" "$tip" "$OVERLAY_LAND_SEED"
fi

if [[ ${1:-} == --exec ]]; then
    # Run a command in a throwaway snapshot at the tip of the published line,
    # with the tree at the build path: built on the project's generation
    # (pinned), moved to the tip when the line is ahead of it, discarded
    # after. --tar-out: the command writes its results into the empty
    # directory $OVERLAY_LAND_OUT, which is written as a tar stream on stdout
    # (the command's own stdout then goes to stderr).
    shift
    tar_out=""
    [[ ${1:-} == --tar-out ]] && { tar_out=1; shift; }
    [[ ${1:-} == -- ]] && shift
    (( $# )) || { say "usage: $0 --exec [--tar-out] -- COMMAND [ARG]..."; exit 2; }
    tip=$(git -C "$repo" rev-parse --verify "$ref")
    generation=$("$bs" generation -project "$OVERLAY_LAND_PROJECT")
    exec "$bs" pin "$generation" -- "$bs" run -generation "$generation" -- bash -euc '
        path=$1 repo=$2 tip=$3 tar_out=$4
        shift 4
        view=$PWD
        mount --bind "$view" "$path"
        cd "$path"
        if [[ $(git rev-parse HEAD) != "$tip" ]]; then
            git fetch -q --no-tags "$repo" "$tip"
            git checkout -q --detach "$tip"
        fi
        [[ -n $tar_out ]] || exec "$@"
        # The view path is free once the snapshot is bound at the build path.
        mount -t tmpfs overlay-land-out "$view"
        export OVERLAY_LAND_OUT=$view
        "$@" >&2
        tar -C "$OVERLAY_LAND_OUT" -cf - .
    ' exec "$path" "$repo" "$tip" "$tar_out" "$@"
fi

# Phases run by `build-snapshotter train` (see train.go): every landing is one
# ticket of the project's train. The train verifies up to speculation_depth
# landings at once, each on the candidate in front of it, and publishes them
# in ticket order.
if [[ ${1:-} == --phase ]]; then
    commit=$2
    shift 2
    base=${BUILD_SNAPSHOTTER_BASE:-} candidate=${BUILD_SNAPSHOTTER_CANDIDATE:-}
    case ${BUILD_SNAPSHOTTER_PHASE:-} in
    tip)
        git -C "$repo" rev-parse --verify "$ref"
        ;;
    prepare)
        parent=$(git -C "$repo" rev-parse "$commit^")
        if ! tree=$(git -C "$repo" merge-tree --write-tree --name-only --merge-base="$parent" "$base" "$commit"); then
            say "$commit conflicts with the published line at $base; rebase it and retry:"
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
        say "prepared source=$commit candidate=$candidate parent=$base"
        printf '%s %s%s\n' "$candidate" "$snap" "$candidate"
        ;;
    verify)
        # <prefix><X> is committed only after X verified, so an existing
        # snapshot of this exact candidate is already its verdict. The
        # snapshotter resolves a name to its flat- checkpoint for pin and run.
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
            say "no snapshot ${snap}<oid> for any of the 256 first-parent ancestors of $candidate; run up to seed the project"
            exit 1
        fi
        say "verifying candidate=$candidate on snapshot ${snap}$gen"
        # exec: the train cancels this phase with SIGTERM, which `pin` passes
        # on to `run`, which then removes its active snapshot. The build's
        # output goes to stderr: stdout carries only the published OID.
        exec "$bs" pin "${snap}$gen" -- "$bs" run -generation "${snap}$gen" -commit "${snap}$candidate" -- bash -euc '
            path=$1 repo=$2 candidate=$3 gen=$4 base=$5 verify=$6
            shift 6
            exec >&2
            mount --bind "$PWD" "$path"
            cd "$path"
            test "$(git rev-parse HEAD)" = "$gen" || { printf "overlay-land: snapshot HEAD does not match its name %s\n" "$gen" >&2; exit 1; }
            git fetch -q --no-tags "$repo" "$candidate"
            git checkout -q --detach "$candidate"
            test -z "$(git status --porcelain --ignore-submodules=none)"
            PIPELINE_BASE=$base PIPELINE_CANDIDATE=$candidate "./$verify" "$@"
            dirty=$(git status --porcelain --ignore-submodules=none)
            test -z "$dirty" || { printf "overlay-land: verify left changes in the tree:\n%s\n" "$dirty" >&2; exit 1; }
        ' land "$path" "$repo" "$candidate" "$gen" "$base" "$OVERLAY_LAND_VERIFY" "$@"
        ;;
    publish)
        # A compare-and-swap of the published line, under the project's state
        # lock, only while the project is up (exit 77 -> 75 "project is down")
        # and only in the epoch this landing built in: after `up`
        # activated another epoch its candidate would not be the project's
        # generation (exit 76; the landing exits 75 "land again"). The train
        # still pins the candidate's snapshot, which from now on is the
        # project's generation. The maintenance lock is held shared around
        # it (a sweep holds it exclusive from reading the published lines to
        # its last removal): a sweep either runs first, while the train still
        # pins the candidate, or reads the new tip.
        # Nothing in the locked section writes to the client: its messages and
        # git's are captured and replayed after both locks are released, so a
        # client that does not read cannot keep the locks.
        # Not `messages=$(...) || status=$?`: in an || list bash ignores errexit
        # inside the subshell, so a failed record read would read as "down".
        set +e
        messages=$(
        (
            set -e  # a command substitution does not inherit errexit
            flock -s -w "$OVERLAY_LAND_LOCK_TIMEOUT" 7 || {
                say "the maintenance lock stayed busy for $OVERLAY_LAND_LOCK_TIMEOUT s (lock_timeout_seconds); publication retried"
                exit 75
            }
            flock 9
            [[ -z ${OVERLAY_LAND_TEST_SAY_IN_PUBLISH:-} ]] || say "$OVERLAY_LAND_TEST_SAY_IN_PUBLISH"  # test hook
            # Under set -e a record that cannot be read ends this subshell
            # with `project`'s own error and exit status 1, never as "down".
            record=$("$bs" project -project "$OVERLAY_LAND_PROJECT")
            [[ $(sed -n 's/^down=//p' <<<"$record") == false ]] || {
                say "project $OVERLAY_LAND_PROJECT is down; not published"
                exit 77
            }
            active=$(sed -n 's/^epoch=//p' <<<"$record")
            [[ $active == "$OVERLAY_LAND_EPOCH" ]] || {
                say "project $OVERLAY_LAND_PROJECT is now in epoch ${active:-unknown}, this landing verified in epoch $OVERLAY_LAND_EPOCH; not published"
                exit 76
            }
            # Only a line that moved is "retry" (75); any other failure of the
            # update (a refusing hook, a full disk) is final, with its cause.
            git -C "$repo" update-ref -m "overlay-land: publish $candidate" "$ref" "$candidate" "$base" || {
                if [[ $(git -C "$repo" rev-parse --verify "$ref") != "$base" ]]; then
                    say "the published line is no longer $base; publication refused"
                    exit 75
                fi
                say "publication failed: git update-ref of $ref to $candidate failed although the line is still at $base (see git's message above)"
                exit 1
            }
        ) 7>>"$OVERLAY_LAND_MAINT_LOCK" 9>"$OVERLAY_LAND_LOCK" 2>&1
        )
        status=$?
        set -e
        [[ -z $messages ]] || (printf '%s\n' "$messages" >&3) 3>&2 2>/dev/null || true
        (( status == 0 )) || exit "$status"
        say "published $candidate (snapshot ${snap}$candidate)"
        ;;
    discard)
        # Reclaim an unpublished candidate unless the published line contains it.
        inventory=$("$bs" list)  # not piped into grep -q: SIGPIPE under pipefail read as "absent"
        awk -F'\t' -v name="$snap$candidate" '$1 == name { found = 1 } END { exit !found }' <<<"$inventory" || exit 0
        # The check alone is under the project's state lock; `remove` takes the
        # maintenance lock, which must never be taken under the state lock
        # (publication takes them in the other order). Removing outside is
        # safe: `remove` refuses a snapshot that a project's generation or
        # another snapshot still uses.
        contained=$(
            (
                flock 9
                if git -C "$repo" merge-base --is-ancestor "$candidate" "$ref"; then echo yes; else [[ $? == 1 ]] && echo no; fi
            ) 9>"$OVERLAY_LAND_LOCK"
        ) || contained=""
        if [[ $contained == no ]]; then
            "$bs" remove -apply "${snap}$candidate" ||
                say "could not reclaim ${snap}$candidate now; the next sweep reclaims it once unpinned"
        fi
        ;;
    *)
        say "unknown train phase '${BUILD_SNAPSHOTTER_PHASE:-}'"
        exit 2
        ;;
    esac
    exit 0
fi

# --land COMMIT [ARG...]: the daemon always passes --land and a full commit id
# already stored in REPO; ARGs go to the verify script verbatim.
[[ ${1:-} == --land ]] || { say "usage: $0 --seed | --exec [--tar-out] -- CMD... | --land COMMIT [ARG]..."; exit 2; }
shift
(( $# >= 1 )) || { say "usage: $0 --land COMMIT [ARG]..."; exit 2; }
commit=$(git -C "$repo" rev-parse --verify "$1^{commit}")
shift
say "landing $commit \"$(git -C "$repo" show -s --format=%s "$commit")\""
# A commit already in the line's history is never a change to land: it is the
# wrong commit (typically HEAD resolved in a checkout that sits on the line).
if git -C "$repo" merge-base --is-ancestor "$commit" "$ref"; then
    say "refused: $commit is already part of the published line, so it cannot be the change you meant to land. Pass the hash of your commit, or run from the worktree that holds it."
    exit 1
fi
[[ $(git -C "$repo" rev-list --parents -1 "$commit" | wc -w) == 2 ]] || { say "expected one non-merge commit"; exit 1; }
if git -C "$repo" diff --raw "$commit^" "$commit" | awk '$1==":160000" || $2=="160000" { hit=1 } END {exit !hit}'; then
    say "submodule changes require a separately prepared base"
    exit 1
fi
# Exit 75: the train is full, closed (project down), or a wait exceeded
# publication_wait_seconds. On success the published OID (which contains the
# change) is the only output on stdout.
status=0
"$bs" train -name "$OVERLAY_LAND_TRAIN" "${train_flags[@]}" -- "$0" --phase "$commit" "$@" || status=$?
if (( status == 76 )); then
    say "the project was reseeded while this landing verified; land again"
    exit 75
fi
if (( status == 77 )); then
    say "the project is down (run up); not published"
    exit 75
fi
(( status == 0 )) || exit "$status"
# The outcome is established; printing it cannot change it (a client that
# closed its stdout must not turn a publication into a failure).
published=$(git -C "$repo" rev-parse --verify "$ref")
(printf '%s\n' "$published") 2>/dev/null || true

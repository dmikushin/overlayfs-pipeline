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
#   OVERLAY_LAND_MODULES       the project's submodule mirrors: <path>.git per
#                              submodule path, nested paths joined with /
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

# The daemon runs this script with stdout and stderr on pipes of its own
# (project.go adapter), never on the client's descriptors, so these writes
# neither block nor fail whatever the client does.
say() { printf 'overlay-land: %s\n' "$*" >&2; }
for var in BUILD_SNAPSHOTTER BUILD_SNAPSHOTTER_CONFIG OVERLAY_LAND_PROJECT OVERLAY_LAND_REPO OVERLAY_LAND_MODULES OVERLAY_LAND_REF \
           OVERLAY_LAND_PATH OVERLAY_LAND_SEED OVERLAY_LAND_VERIFY OVERLAY_LAND_LOCK OVERLAY_LAND_MAINT_LOCK OVERLAY_LAND_LOCK_TIMEOUT OVERLAY_LAND_PREFIX OVERLAY_LAND_EPOCH OVERLAY_LAND_TRAIN; do
    [[ -n ${!var:-} ]] || { say "configuration error: $var is not set"; exit 2; }
done
export BUILD_SNAPSHOTTER_CONFIG
# No git command in a snapshot (the pipeline's own fetch and checkout, and
# whatever the project's seed and verify run) collects garbage or runs
# maintenance on its own: a repack inside a verify build rewrote the whole
# object store into the landing's layer (~0.5 GB per layer on a 26k-file tree) and
# made the build's other git commands fail on vanished packs. A project
# script that names its own GIT_CONFIG_* replaces these.
export GIT_CONFIG_COUNT=2 GIT_CONFIG_KEY_0=gc.auto GIT_CONFIG_VALUE_0=0 GIT_CONFIG_KEY_1=maintenance.auto GIT_CONFIG_VALUE_1=false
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
        # Check out the submodules of the tree in the current directory from
        # the service mirrors only (no network, no credentials): each
        # submodule URL is set to its mirror, recursively.
        modules() {
            local dir=$1 prefix=$2 name path
            [ -f "$dir/.gitmodules" ] || return 0
            git -C "$dir" config -f .gitmodules --get-regexp "^submodule\..*\.path$" | while read -r key path; do
                name=${key#submodule.}
                name=${name%.path}
                git -C "$dir" config "submodule.$name.url" "$OVERLAY_LAND_MODULES/$prefix$path.git"
                # The remote of the checkout too: a submodule cloned at seed from
                # another mirror root fetches from the URL just set.
                [ ! -e "$dir/$path/.git" ] || git -C "$dir/$path" remote set-url origin "$OVERLAY_LAND_MODULES/$prefix$path.git"
                git -C "$dir" -c protocol.file.allow=always submodule update -q --init -- "$path"
                modules "$dir/$path" "$prefix$path/"
            done
        }
        mount --bind "$PWD" "$path"
        cd "$path"
        git init -q .
        # The snapshot borrows the canonical repository'"'"'s objects (read-only in
        # the build): a fetch adds only what the commit adds.
        alt=.git/objects/info/alternates
        grep -qxF "$OVERLAY_LAND_REPO/objects" "$alt" 2>/dev/null || echo "$OVERLAY_LAND_REPO/objects" >> "$alt"
        git fetch -q --no-tags --no-recurse-submodules "$repo" "$tip"
        git checkout -q --detach "$tip"
        modules . ""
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
    # --commit OID: an unpublished candidate instead of the tip, fetched from
    # the request's own repository $OVERLAY_LAND_EXEC_REPO (its objects never
    # enter the canonical one) and built on the nearest first-parent ancestor
    # of OID^ that has a snapshot, the rule verify uses.
    shift
    tar_out="" commit=""
    [[ ${1:-} == --tar-out ]] && { tar_out=1; shift; }
    [[ ${1:-} == --commit ]] && { commit=$2; shift 2; }
    [[ ${1:-} == -- ]] && shift
    (( $# )) || { say "usage: $0 --exec [--tar-out] [--commit OID] -- COMMAND [ARG]..."; exit 2; }
    source_repo=$repo
    if [[ -n $commit ]]; then
        source_repo=${OVERLAY_LAND_EXEC_REPO:?--commit needs OVERLAY_LAND_EXEC_REPO}
        tip=$commit
        inventory=$("$bs" list)
        has_generation() { grep -qE "^(flat-)?${snap//./\\.}$1"$'\t'"Committed"$'\t' <<<"$inventory"; }
        gen=""
        while read -r oid; do
            if has_generation "$oid"; then gen=$oid; break; fi
        done < <(git -C "$source_repo" rev-list --first-parent --max-count=256 "$commit^" 2>/dev/null)
        if [[ -z $gen ]]; then
            say "no snapshot ${snap}<oid> for any of the 256 first-parent ancestors of $commit; rebase it onto the published line (or run up to seed the project)"
            exit 1
        fi
        generation=${snap}$gen
        say "exec of $commit on snapshot $generation"
    else
        tip=$(git -C "$repo" rev-parse --verify "$ref")
        generation=$("$bs" generation -project "$OVERLAY_LAND_PROJECT")
    fi
    exec "$bs" pin "$generation" -- "$bs" run -generation "$generation" -- bash -euc '
        path=$1 repo=$2 tip=$3 tar_out=$4
        shift 4
        # Check out the submodules of the tree in the current directory from
        # the service mirrors only (no network, no credentials): each
        # submodule URL is set to its mirror, recursively.
        modules() {
            local dir=$1 prefix=$2 name path
            [ -f "$dir/.gitmodules" ] || return 0
            git -C "$dir" config -f .gitmodules --get-regexp "^submodule\..*\.path$" | while read -r key path; do
                name=${key#submodule.}
                name=${name%.path}
                git -C "$dir" config "submodule.$name.url" "${OVERLAY_LAND_EXEC_MODULES:-$OVERLAY_LAND_MODULES}/$prefix$path.git"
                # The remote of the checkout too: a submodule cloned at seed from
                # another mirror root fetches from the URL just set.
                [ ! -e "$dir/$path/.git" ] || git -C "$dir/$path" remote set-url origin "${OVERLAY_LAND_EXEC_MODULES:-$OVERLAY_LAND_MODULES}/$prefix$path.git"
                git -C "$dir" -c protocol.file.allow=always submodule update -q --init -- "$path"
                modules "$dir/$path" "$prefix$path/"
            done
        }
        view=$PWD
        mount --bind "$view" "$path"
        cd "$path"
        # The snapshot borrows the canonical repository'"'"'s objects (read-only in
        # the build): a fetch adds only what the commit adds.
        alt=.git/objects/info/alternates
        grep -qxF "$OVERLAY_LAND_REPO/objects" "$alt" 2>/dev/null || echo "$OVERLAY_LAND_REPO/objects" >> "$alt"
        if [[ $(git rev-parse HEAD) != "$tip" ]]; then
            git fetch -q --no-tags --no-recurse-submodules "$repo" "$tip"
            git checkout -q --detach "$tip"
            modules . ""
        fi
        [[ -n $tar_out ]] || exec "$@"
        # The view path is free once the snapshot is bound at the build path.
        mount -t tmpfs overlay-land-out "$view"
        export OVERLAY_LAND_OUT=$view
        # The command output goes to stderr (stdout is the tar stream); a
        # failed command still has its results streamed, then its status
        # ends the adapter with a message that says the command failed after
        # writing its output.
        status=0
        "$@" >&2 || status=$?
        tar -C "$OVERLAY_LAND_OUT" -cf - .
        if (( status != 0 )); then
            printf "overlay-land: the command failed with status %d after writing its output to OVERLAY_LAND_OUT, streamed to the client\n" "$status" >&2
            exit "$status"
        fi
    ' exec "$path" "$source_repo" "$tip" "$tar_out" "$@"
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
        # Exit 1: the change does not apply (the conflict refusal below).
        # merge-tree's output: the tree, then [paths] conflicting paths, a
        # blank line, then [informational] messages (git-merge-tree(1)). Any
        # other failure has no such output and is told with git's own words.
        if ! tree=$(git -C "$repo" merge-tree --write-tree --name-only --merge-base="$parent" "$base" "$commit"); then
            # merge-tree writes the tree, then one line per conflicting path,
            # a blank line, then its own message about them (CONFLICT
            # (content): Merge conflict in PATH). Both lists are read by the
            # count [paths] the tree line carries, never by where the blank
            # line falls. The form this replaced ran `sed -n '2,/^$/p'`, which
            # stops reading at the first line shorter than two characters and
            # so lost the second and later paths (2026-12-08).
            # --name-only prints no conflict count: the first line is the tree
            # OID and the conflicting paths are every line up to the first
            # blank one (verified against git-merge-tree(1) 2026-12-08: tree,
            # paths, blank, informational messages). A merge that fails without
            # naming any path (not a content conflict) is told with git's words.
            pathlist=$(printf '%s\n' "$tree" | sed -n '2,/^$/p' | sed '/^$/d')
            if [[ -z $pathlist ]]; then
                say "overlay-land: prepare: merge-tree of $commit onto $base failed, naming no conflicting path (not a conflict of the change with the line); nothing was built; not a verdict of the project's verify hook: $(head -c 600 <<<"$tree" | tr '\n' ' ')"
                exit 1
            fi
            detail=$(printf '%s\n' "$tree" | sed -n '/^$/,$p' | sed '1d')
            # The refusal in one line each (I2): the component and phase, the
            # change, the line it does not apply to, and the confirmed cause
            # (merge-tree's paths and its own lines for them). It goes to stderr
            # only: the train captures the prepare phase's stderr and recites it
            # in its own refusal, so the client gets it once, whole, whether or
            # not its stderr is read before the request's process ends. The
            # familiar "  conflict: PATH" lines follow, once.
            refusal() {
                printf '%s\n' "overlay-land: prepare: $commit does not apply to the published line at $base; merge-tree named the conflicting paths below" \
                    "overlay-land: prepare: conflicting paths: $(printf '%s\n' "$pathlist" | paste -sd' ' -)" \
                    "overlay-land: prepare: the change $commit does not apply to the line at $base and was not built; nothing was published; not a verdict of the project's verify hook"
                if [[ -n $detail ]]; then
                    printf '%s\n' "$detail" | grep -v '^$' | sed 's/^/overlay-land: prepare: merge-tree: /'
                fi
            }
            refusal >&2
            printf '%s\n' "$pathlist" | sed 's/^/  conflict: /' >&2
            exit 1
        fi
        if [[ $tree == "$(git -C "$repo" rev-parse "$base^{tree}")" ]]; then
            # $base is what the train gave us: the published tip when this
            # landing is at the head of the train, the candidate of the landing
            # in front otherwise. Say which one contains the change (I2).
            if [[ $base == "$(git -C "$repo" rev-parse --verify "$ref")" ]]; then
                say "overlay-land: prepare: already contained: the diff of $commit against its parent $parent is already contained in $base, the published tip; nothing to land"
            else
                say "overlay-land: prepare: already contained: the diff of $commit against its parent $parent is already contained in $base, a train candidate only, not the published tip; nothing to land"
            fi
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
            # The project's generation is missing: an environment fault,
            # never the candidate's (no rejection): exit 75.
            say "no snapshot ${snap}<oid> for any of the 256 first-parent ancestors of $candidate: the project's generation is missing; the service recorded it"
            exit 75
        fi
        # The verify hook that judges a candidate is the one the published line
        # has at the candidate's base, read from the canonical repository:
        # never the candidate's own, which would let a change rewrite the gate
        # that judges it. A hook a candidate changes takes effect for the
        # landings whose base contains it, that is, once it is published. A
        # base without the hook judges nothing: exit 80, never a fallback to
        # the candidate's.
        hook_entry=$(git -C "$repo" ls-tree "$base" -- "$OVERLAY_LAND_VERIFY")
        if [[ -z $hook_entry ]]; then
            if [[ -n $(git -C "$repo" ls-tree "$candidate" -- "$OVERLAY_LAND_VERIFY") ]]; then
                say "refused: candidate $candidate has the verify hook $OVERLAY_LAND_VERIFY, the published line at its base $base does not; a hook is run only once published, so land it in a change judged by a hook the published line has"
            else
                say "refused: the published line at $base has no verify hook $OVERLAY_LAND_VERIFY (nor has candidate $candidate); nothing can judge the change"
            fi
            exit 80
        fi
        read -r hook_mode _ hook_oid _ <<<"$hook_entry"
        say "verifying candidate=$candidate on snapshot ${snap}$gen with the verify hook $OVERLAY_LAND_VERIFY $hook_oid of base $base"
        # Exit status of this phase (train.go): 0 verified; 79 the project's
        # verify hook ran to its end and rejected the candidate (a verdict,
        # the only one); anything else is a failure of the pipeline around
        # the hook (no snapshot, plugin, lease, admission, mount, fetch, a
        # hook that could not be run or did not complete, the store changing
        # under the hook) and judges nothing. Only the wrapper below exits
        # 79: when the hook exited by itself with status 1..125, or left the
        # tree dirty; it reports that on its verdict line. 126 and 127 (the
        # hook could not be run) and death by a signal are not verdicts.
        # The train cancels this phase with SIGTERM: it is passed on to
        # `pin`, which passes it on to `run`, which then removes its active
        # snapshot. The build's output goes to stderr: stdout carries only
        # the published OID.
        "$bs" pin "${snap}$gen" -- "$bs" run -generation "${snap}$gen" -commit "${snap}$candidate" -- bash -euc '
            path=$1 repo=$2 candidate=$3 gen=$4 base=$5 verify=$6 rejected=$7 hook_mode=$8 hook_oid=$9
            shift 9
            # Check out the submodules of the tree in the current directory from
            # the service mirrors only (no network, no credentials): each
            # submodule URL is set to its mirror, recursively.
            modules() {
                local dir=$1 prefix=$2 name path
                [ -f "$dir/.gitmodules" ] || return 0
                git -C "$dir" config -f .gitmodules --get-regexp "^submodule\..*\.path$" | while read -r key path; do
                    name=${key#submodule.}
                    name=${name%.path}
                    git -C "$dir" config "submodule.$name.url" "$OVERLAY_LAND_MODULES/$prefix$path.git"
                    # The remote of the checkout too: a submodule cloned at seed from
                    # another mirror root fetches from the URL just set.
                    [ ! -e "$dir/$path/.git" ] || git -C "$dir/$path" remote set-url origin "$OVERLAY_LAND_MODULES/$prefix$path.git"
                    git -C "$dir" -c protocol.file.allow=always submodule update -q --init -- "$path"
                    modules "$dir/$path" "$prefix$path/"
                done
            }
            exec >&2
            mount --bind "$PWD" "$path"
            cd "$path"
            # The snapshot borrows the canonical repository'"'"'s objects (read-only in
            # the build): a fetch adds only what the commit adds.
            alt=.git/objects/info/alternates
            grep -qxF "$OVERLAY_LAND_REPO/objects" "$alt" 2>/dev/null || echo "$OVERLAY_LAND_REPO/objects" >> "$alt"
            test "$(git rev-parse HEAD)" = "$gen" || { printf "overlay-land: snapshot HEAD does not match its name %s\n" "$gen" >&2; exit 1; }
            git fetch -q --no-tags --no-recurse-submodules "$repo" "$candidate"
            git checkout -q --detach "$candidate"
            modules . ""
            test -z "$(git status --porcelain --ignore-submodules=none)"
            # The published hook, outside the work tree (inside .git, so the
            # tree stays the candidate'"'"'s), with its mode in the base: a hook
            # not executable there is not run (126), as from the tree.
            hooks=.git/overlay-land-hook
            rm -rf "$hooks"
            mkdir -p "$hooks/$(dirname "$verify")"
            run=$hooks/$verify
            if [ "$hook_mode" = 120000 ]; then
                ln -s "$(git cat-file blob "$hook_oid")" "$run"
            else
                git cat-file blob "$hook_oid" > "$run"
                [ "$hook_mode" != 100755 ] || chmod 755 "$run"
            fi
            # The hook runs in a process group of its own (job control), so
            # a hook that kills its group does not take this wrapper along.
            set -m
            PIPELINE_BASE=$base PIPELINE_CANDIDATE=$candidate "./$run" "$@" &
            hook=$!
            set +m
            status=0
            wait "$hook" || status=$?
            rm -rf "$hooks"
            if [ "$status" -ge 1 ] && [ "$status" -le 125 ]; then
                printf "overlay-land: verdict: the verify hook %s exited with status %d; candidate %s rejected\n" "$verify" "$status" "$candidate" >&2
                exit "$rejected"
            elif [ "$status" -eq 126 ] || [ "$status" -eq 127 ]; then
                printf "overlay-land: the verify hook %s could not be run (status %d: %s); not a verdict\n" "$verify" "$status" \
                    "$([ "$status" -eq 127 ] && echo "its interpreter missing from the build" || echo "not executable, or its interpreter missing or not executable")" >&2
                exit 69
            elif [ "$status" -gt 128 ]; then
                printf "overlay-land: the verify hook %s was killed by signal %d (SIG%s) and did not complete; not a verdict\n" \
                    "$verify" $((status - 128)) "$(kill -l $((status - 128)) 2>/dev/null || echo "?")" >&2
                exit 69
            elif [ "$status" -ne 0 ]; then
                printf "overlay-land: the verify hook %s ended with status %d, outside 1..125; not a verdict\n" "$verify" "$status" >&2
                exit 69
            fi
            dirty=$(git status --porcelain --ignore-submodules=none)
            test -z "$dirty" || {
                printf "overlay-land: verify left changes in the tree:\n%s\n" "$dirty" >&2
                printf "overlay-land: verdict: the verify hook %s left the tree dirty; candidate %s rejected\n" "$verify" "$candidate" >&2
                exit "$rejected"
            }
        ' land "$path" "$repo" "$candidate" "$gen" "$base" "$OVERLAY_LAND_VERIFY" 79 "$hook_mode" "$hook_oid" "$@" &
        child=$!
        trap 'kill -TERM "$child" 2>/dev/null || true' TERM
        status=0
        wait "$child" || status=$?
        while kill -0 "$child" 2>/dev/null; do  # woken by the TERM trap
            status=0
            wait "$child" || status=$?
        done
        trap - TERM
        # A verdict stands only if the store still holds what the hook built
        # on: a store loss or a sweep during the hook fails the hook too.
        if (( status == 79 )); then
            if ! inventory=$("$bs" list) || ! has_generation "$gen"; then
                say "the store changed while the verify hook ran: snapshot ${snap}$gen is gone or the store is unreadable; the hook's failure is not a verdict"
                exit 75
            fi
        fi
        exit "$status"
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
        (
            flock -s -w "$OVERLAY_LAND_LOCK_TIMEOUT" 7 || {
                say "the maintenance lock stayed busy for $OVERLAY_LAND_LOCK_TIMEOUT s (lock_timeout_seconds); not published"
                exit 74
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
                now=$(git -C "$repo" rev-parse --verify "$ref") || {
                    say "publication failed: $ref cannot be read after its update failed (see git's messages above)"
                    exit 1
                }
                if [[ $now != "$base" ]]; then
                    say "the published line is no longer $base; publication refused"
                    exit 75
                fi
                # The line is unmoved: the update itself failed (a refusing
                # hook, lock contention, a full disk). The train retries it a
                # few times with the same verified candidate (78), then gives up.
                say "publication failed: git update-ref of $ref to $candidate failed although the line is still at $base (see git's message above)"
                exit 78
            }
            # Durability (the host may reset uncleanly): git fsyncs the ref's
            # lock file (core.fsync=reference, set by the service) but not the
            # directory that records its rename; flush both before "published".
            reffile=$repo/$ref
            [[ -e $reffile ]] || reffile=$repo/packed-refs
            sync -- "$reffile" "$(dirname -- "$reffile")" || {
                say "publication: $ref moved to $candidate, but fsync of $reffile failed (see sync's message above); not reported as published"
                exit 1
            }
        ) 7>>"$OVERLAY_LAND_MAINT_LOCK" 9>"$OVERLAY_LAND_LOCK"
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
# An unlanded parent is refused before any merge is attempted (I2: one line,
# cause and action, naming candidate, parent and published tip): the merge
# below would otherwise surface only a generic git error.
parent=$(git -C "$repo" rev-parse "$commit^")
tip=$(git -C "$repo" rev-parse --verify "$ref")
if ! git -C "$repo" merge-base --is-ancestor "$parent" "$tip"; then
    say "refused: unlanded parent: candidate $commit has parent $parent, which is not an ancestor of the published tip $tip; rebase the candidate onto the published line and land again"
    exit 1
fi
# Every target (the ARGs, passed to verify) is checked before the build: a
# file of the commit's tree, such a path without its extension, or a bare
# token of at most 64 characters [A-Za-z0-9][A-Za-z0-9._/+-]* (a build
# system's target such as `all`). This is a typo guard, not a secret filter:
# it refuses `NAME=VALUE`, spaces, `@` and `:`, but a secret shaped like a
# target passes (and argv is visible in the host's process list anyway).
tree_paths=""
for target in "$@"; do
    [[ $target =~ ^[A-Za-z0-9][A-Za-z0-9._/+-]{0,63}$ ]] && continue
    if [[ -z $tree_paths ]]; then
        tree_paths=$(git -C "$repo" ls-tree -r --name-only "$commit")
    fi
    # (An empty target would match the empty stem of a dotfile.)
    if [[ -n $target ]] && grep -qxF -- "$target" <<<"$tree_paths" || { [[ -n $target ]] && sed 's/\.[^./]*$//' <<<"$tree_paths" | grep -qxF -- "$target"; }; then
        continue
    fi
    say "refused: a target is neither a file of $commit, such a path without its extension, nor a bare target name ([A-Za-z0-9][A-Za-z0-9._/+-], at most 64 characters); targets are not shown. Pass file paths or target names; pass a secret in a file, never on the command line."
    exit 2
done
# Exit 75: the train is full, closed (project down), or a wait exceeded
# publication_wait_seconds. On success the published OID (which contains the
# change) is the only output on stdout.
status=0
"$bs" train -name "$OVERLAY_LAND_TRAIN" "${train_flags[@]}" -- "$0" --phase "$commit" "$@" || status=$?
if (( status == 76 )); then
    say "the project was reseeded while this landing verified; land again"
    exit 75
fi
if (( status == 74 )); then
    say "publication timed out on the maintenance lock; not published, not a verdict; land again"
    exit 75
fi
if (( status == 77 )); then
    say "the project is down; not published"
    exit 75
fi
(( status == 0 )) || exit "$status"
git -C "$repo" rev-parse --verify "$ref"

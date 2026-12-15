#!/usr/bin/env bash
# run-tests.sh [--build-root DIR] [--config release|testhooks|both] [-j N] [ctest args...]
#
# Configure, build and test cpp/ in a linked worktree, from any cwd, without
# writing in the source tree. Every agent used to assemble this by hand and
# three reviewers configured without OVERLAYFS_PIPELINE_SCRATCH, so WS_FUSE_BIN
# named a missing binary and the FUSE tests failed instead of the tree.
#
# The checkout is the one this script lives in, whatever the caller's cwd. The
# fork's pinned binary is resolved EXACTLY as cpp/CMakeLists.txt resolves it
# (tests/scratch_paths.py fork_binary: scratch root $OVERLAYFS_PIPELINE_SCRATCH
# else CHECKOUT/.scratch, then fuse-build/fuse-overlayfs-<12 hex of the commit
# `git ls-tree HEAD third_party/fuse-overlayfs` records>). If it is missing the
# script stops BEFORE configuring or building: no fallback, no WS_FUSE_BIN
# override, because a build against a different binary tests a different tree.
#
# Builds are out of tree, one directory per configuration, under
#   --build-root DIR   or   ~/scratch/overlayfs-pipeline/cpp-build/<branch>-<12hex HEAD>
# and a directory never changes identity: one configured for another checkout,
# or holding the other configuration, makes the script stop and name it.
#
# In a linked worktree the fork submodule directory is empty, so FORK_DIR is
# <main checkout>/third_party/fuse-overlayfs, the same value land.sh builds
# with. The main checkout is asked of git, not guessed from the path.
#
# One summary line per configuration; exit 0 only when every one passed.
set -euo pipefail

usage() { sed -n '2p' "${BASH_SOURCE[0]}" | sed 's/^# //'; }

# "$1", not "$*": "$*" joins the caller's words with IFS, which turns the
# tab-separated ls-tree line a caller passes into a space-separated string.
die() { printf '%s\n' "$1" >&2; exit 1; }

case ${1:-} in -h|--help) usage; exit 0 ;; esac

srcdir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
checkout=$(dirname "$srcdir")
branch=$(git -C "$checkout" rev-parse --abbrev-ref HEAD 2>/dev/null) ||
    die "run-tests: $checkout is not a git checkout; the pinned fork commit is read from HEAD"
# A detached HEAD has no branch; name it by commit so two detached checkouts
# of the same commit still share one build tree, as they share one tree.
case $branch in HEAD) branch=detached ;; esac
head12=$(git -C "$checkout" rev-parse --short=12 HEAD)

build_root="${HOME}/scratch/overlayfs-pipeline/cpp-build/${branch}-${head12}"
configs=(release testhooks)
jobs=$(nproc)
ctest_args=()

while [ $# -gt 0 ]; do
    case $1 in
    --build-root)   [ $# -ge 2 ] || die "run-tests: --build-root needs a directory"; build_root=$2; shift 2 ;;
    --build-root=*) build_root=${1#*=}; shift ;;
    --config)       [ $# -ge 2 ] || die "run-tests: --config needs release, testhooks or both"
                    case $2 in
                    release|testhooks) configs=("$2") ;;
                    both) configs=(release testhooks) ;;
                    *) die "run-tests: --config $2 is not release, testhooks or both" ;;
                    esac; shift 2 ;;
    --config=*)     die "run-tests: write --config $([ "${1#*=}" ] && echo "${1#*=}") as two words" ;;
    -j)             [ $# -ge 2 ] || die "run-tests: -j needs a job count"; jobs=$2; shift 2 ;;
    -j*)            jobs=${1#-j}; shift ;;
    --)             shift; ctest_args=("$@"); break ;;
    -*)             ctest_args=("$@"); break ;;
    *)              die "run-tests: unexpected argument $1 (ctest arguments follow the script's own options)" ;;
    esac
done
[[ $jobs =~ ^[1-9][0-9]*$ ]] || die "run-tests: -j $jobs is not a positive number"

# --- the pinned fork binary, resolved as cpp/CMakeLists.txt resolves it ------

pin_line=$(git -C "$checkout" ls-tree HEAD third_party/fuse-overlayfs) ||
    die "run-tests: git ls-tree HEAD third_party/fuse-overlayfs in $checkout failed; the pinned commit cannot be named"
# Named fields, not `read _ _ pin _`: `_` looks like a throwaway and gets
# reused. if/then, not `[ ] && ... || ...`: under set -e the && / || chain is
# one command whose failure is the script's.
read -r mode type pin path <<<"$pin_line" || true
if [ "$mode" != 160000 ] || [ "$type" != commit ] || [ ${#pin} -lt 12 ]; then
    die "run-tests: git ls-tree HEAD third_party/fuse-overlayfs in $checkout printed no 12-hex commit ([$pin_line]); the pinned commit cannot be named"
fi
pin12=${pin:0:12}

if [ -n "${OVERLAYFS_PIPELINE_SCRATCH:-}" ]; then
    scratch=${OVERLAYFS_PIPELINE_SCRATCH%/}
else
    scratch=$checkout/.scratch
fi
fuse_bin=$scratch/fuse-build/fuse-overlayfs-$pin12

if [ ! -f "$fuse_bin" ] || [ ! -x "$fuse_bin" ]; then
    printf 'run-tests: %s is missing or not executable; nothing was configured or built.\n' "$fuse_bin" >&2
    printf 'run-tests: it is the fork binary cpp/CMakeLists.txt names for commit %s, which HEAD records at %s\n' \
        "$pin" "${pin_line##*	}" >&2
    if [ -z "${OVERLAYFS_PIPELINE_SCRATCH:-}" ]; then
        printf 'run-tests: OVERLAYFS_PIPELINE_SCRATCH is unset, so the scratch root is %s; setting it moves the lookup elsewhere.\n' "$scratch" >&2
    else
        printf 'run-tests: the scratch root is $OVERLAYFS_PIPELINE_SCRATCH=%s\n' "$scratch" >&2
    fi
    printf 'run-tests: build it with: deploy/build-fuse-overlayfs.sh %s/fuse-build\n' "$scratch" >&2
    exit 1
fi

# --- the fork sources (FORK_DIR) ---------------------------------------------

# The empty directory a linked worktree leaves where the submodule belongs;
# only then is the main checkout's fork used.
fork_dir=$checkout/third_party/fuse-overlayfs
if [ ! -e "$fork_dir/src/sys/stdfs.cpp" ]; then
    main_checkout=$(git -C "$checkout" rev-parse --path-format=absolute --git-common-dir)
    main_checkout=${main_checkout%/.git}
    fork_dir=$main_checkout/third_party/fuse-overlayfs
    [ -e "$fork_dir/src/sys/stdfs.cpp" ] ||
        die "run-tests: no fork sources: $checkout/third_party/fuse-overlayfs is not initialised and neither is $fork_dir. Initialise the submodule in the main checkout (git submodule update --init third_party/fuse-overlayfs); this script never does."
fi

# --- the test TMPDIR ---------------------------------------------------------
#
# Every test temp dir lives under TMPDIR (ws::test::TempDir refuses /tmp), and
# it belongs to this build tree, not to a build directory inside it: one
# /dev/shm/ovp-t/<config>-<8 hex> per configuration and build root. The root is
# deliberately short because a test binds a control socket under it, and it is
# tmpfs because fsyncs on the scratch disk stall for seconds under parallel load:
# DaemonRecovery.ServeStartSweepsTheLeftoversAndAnswersStatus timed out its
# 10-second server start after 14 seconds there, while the same binary passed in
# 20 ms here. This formula is the one cpp/CMakeLists.txt computes, so a plain
# `ctest` in the build dir gets the same value. WS_FUSE_BIN and every other
# scratch-root path remain on $OVERLAYFS_PIPELINE_SCRATCH or CHECKOUT/.scratch.
#
# Why not $dir/tmp, which is where it was: length is a hard limit, not a
# preference. A test binds its control socket at <temp dir>/s/control.sock or
# <temp dir>/c.sock, and a socket path over 107 bytes is refused with EINVAL
# (measured on this host, swarm/tmpx/socketlen: 107 binds, 108 does not). The
# temp dir under TMPDIR is 25 bytes (/wscore-test-XXXXXX). The build root
# ~/scratch/overlayfs-pipeline/swarm/tmpx/build makes:
#   <build>/<config>/tmp   testhooks 73 -> s/control.sock 143, c.sock 108
#                          release   71 -> s/control.sock 141, c.sock 106
#   t/<config>-<8 hex>     testhooks 63 -> s/control.sock 133, c.sock 98
#                          release   61 -> s/control.sock 131, c.sock 96
# The control socket of ControlClient.CorpusAgainstGoDaemon has c.sock's
# length. Handover's plugin socket has s/control.sock's: Go's daemon failed
# "listen unix .../run/plugin.sock: bind: invalid argument" with the
# build-root TMPDIR and listened with t/, its log in run3.log and run4.log.
# temp_dir_test.cpp asserts s/control.sock stays under 108.
#
# The hash separates the build roots agents use on this machine; two agents
# with the same scratch root and the same build root share one TMPDIR, and that
# is their own collision to avoid by passing different --build-root values.
#
# Removed after the run, pass or fail, and recreated empty before it: this
# script owns the directory, and a killed test's leftovers (a mount, a daemon of
# a stale binary) must not meet the next run. A test binary started under it by
# hand is removed with it.
#
# if/then, not `[ ... ] && ...`: under set -e a function whose last command is
# a false test returns 1, and the caller aborts before cmake runs.
configure_opts() {
    local c=$1
    opts=(-G Ninja "-DFORK_DIR=$fork_dir" "-DWS_FUSE_BIN=$fuse_bin")
    if [ "$c" = testhooks ]; then
        opts+=(-DWS_TESTHOOKS=ON)
    fi
}

# The 8 hex of sha1 of the build root, as printf/sha1sum/head -c 8 give it.
build_root_hex() {
    printf '%s' "$build_root" | sha1sum | head -c 8
}

# /dev/shm/ovp-t/<config>-<8 hex>, recomputed from the values as they stand, so
# the removal after the run deletes exactly the directory the run was given.
test_tmpdir() {
    printf '/dev/shm/ovp-t/%s-%s' "$1" "$(build_root_hex)"
}

# An empty directory for one configuration's tests (the comment above says
# why). The name is checked first: rm -rf takes a variable, and an empty one
# would be the caller's cwd.
reset_test_tmpdir() {
    local dir=$1 stale
    case $dir in
    /dev/shm/ovp-t/release-[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f] | \
        /dev/shm/ovp-t/testhooks-[0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]) ;;
    *) die "run-tests: the test TMPDIR $dir is not /dev/shm/ovp-t/<config>-<8 hex>; refusing to empty it" ;;
    esac
    # Emptied, not deleted: deleting the root of a bind mount fails with EBUSY,
    # emptying it refuses that mount with EXDEV. The first name a stale run left
    # is named in the refusal, and -quit stops there.
    if [ -d "$dir" ]; then
        stale=$(find "$dir" -mindepth 1 -maxdepth 1 -print -quit 2>/dev/null) || true
        if [ -n "$stale" ]; then
            rm -rf "$dir" ||
                die "run-tests: emptying $dir failed; $stale is left from a killed run (a mount of a stale test?). Unmount it and rerun."
        fi
    fi
    mkdir -p "$dir"
}

# A build directory never changes identity: the source tree it configured, or
# the configuration it holds. This script's -D options do override a cache
# (measured: WS_TESTHOOKS, CMAKE_BUILD_TYPE and WS_FUSE_BIN all took the new
# value on a reconfigure), so the guard is about identity, not about staleness:
# a release binary run against a testhooks cache, or a cache of another
# checkout whose objects ninja would keep, is never a valid result.
check_cache() {
    local dir=$1 c=$2 recorded
    if [ ! -f "$dir/CMakeCache.txt" ]; then
        if [ -d "$dir" ] && [ -n "$(ls -A "$dir" 2>/dev/null)" ]; then
            die "run-tests: $dir is not empty and holds no CMakeCache.txt; remove it or pass --build-root"
        fi
        return 0
    fi
    recorded=$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$dir/CMakeCache.txt")
    [ "$recorded" = "$srcdir" ] ||
        die "run-tests: $dir was configured for ${recorded:-<nothing>}, this run for $srcdir. Pass another --build-root or remove $dir."
    recorded=$(sed -n 's/^WS_TESTHOOKS:BOOL=//p' "$dir/CMakeCache.txt")
    if { [ "$c" = release ] && [ "$recorded" != OFF ]; } || { [ "$c" = testhooks ] && [ "$recorded" != ON ]; }; then
        die "run-tests: $dir is the WS_TESTHOOKS=$recorded build, not the $c one. A directory never changes configuration; pass another --build-root or remove $dir."
    fi
}

printf 'run-tests: checkout=%s branch=%s head=%s\n' "$checkout" "$branch" "$head12"
printf 'run-tests: fuse-bin=%s\n' "$fuse_bin"
printf 'run-tests: fork-dir=%s\n' "$fork_dir"
printf 'run-tests: build-root=%s configs=%s -j%s%s\n' "$build_root" "${configs[*]}" "$jobs" \
    "$([ ${#ctest_args[@]} -gt 0 ] && echo " ctest-args=${ctest_args[*]}")"

started=${EPOCHSECONDS:-$(date +%s)}
failed=()
for c in "${configs[@]}"; do
    dir=$build_root/$c
    # The build types cpp/CMakeLists.txt prescribes: its guard refuses
    # WS_TESTHOOKS=ON with CMAKE_BUILD_TYPE=Release, and Release is the default
    # type CMake falls back to, so the testhooks build is Debug and the release
    # build RelWithDebInfo, named here because ctest -C needs the same value.
    if [ "$c" = release ]; then build_type=RelWithDebInfo; else build_type=Debug; fi
    configure_opts "$c"
    check_cache "$dir" "$c"
    cmake -S "$srcdir" -B "$dir" "${opts[@]}" "-DCMAKE_BUILD_TYPE=$build_type"
    cmake --build "$dir" "-j$jobs"
    run_tmpdir=$(test_tmpdir "$c")
    printf 'run-tests: test-tmpdir=%s\n' "$run_tmpdir"
    reset_test_tmpdir "$run_tmpdir"
    # -C names this configuration explicitly: ctest switches to multi-config as
    # soon as it is given --config, and Ninja then needs -C to find the tests.
    # TMPDIR is not passed here: cpp/CMakeLists.txt gives every ctest test the
    # one value test_tmpdir computes, so a plain ctest and this script agree.
    if ! ctest --test-dir "$dir" -C "$build_type" --output-on-failure "${ctest_args[@]}"; then
        failed+=("$c")
    fi
    # Its test failure is ctest's to report above; this removal is this
    # script's own leftover only, and under set -e a failed rm would end the
    # run before the summary.
    rm -rf "$run_tmpdir" || printf 'run-tests: could not remove the test TMPDIR %s (a mount of a killed test?)\n' "$run_tmpdir" >&2
done

elapsed=$(( ${EPOCHSECONDS:-$(date +%s)} - started ))
printf '\nrun-tests: summary branch=%s head=%s (seconds=%s)\n' "$branch" "$head12" "$elapsed"
for c in "${configs[@]}"; do
    status=PASS
    for f in "${failed[@]}"; do [ "$f" = "$c" ] && status=FAIL; done
    printf 'run-tests: config=%s status=%s build=%s\n' "$c" "$status" "$build_root/$c"
done
[ ${#failed[@]} -eq 0 ] || { printf 'run-tests: failed configs: %s\n' "${failed[*]}" >&2; exit 1; }

#!/usr/bin/env bash
# nmcensus.sh [--crosscheck] <windows|linux>... -- the link census, nm-based.
#
# Replaces linkstat2.sh / linkstat3.sh, which measured the LINKER's complaint
# after `ninja -k 0`.  That number is wrong twice over: a dependent target
# whose dependency failed to build reports the DEPENDENCY's whole debt, and a
# target links against whatever the link line happens to carry.
#
# Default run: no link is attempted.  Each target's own objects are read with
# llvm-nm and its own debt is computed from them; missing objects are built as
# OBJECTS only.  This is seconds, not minutes.
#
# --crosscheck additionally runs `ninja -k 0 <target>` and requires the
# linker's undefined set to be a SUBSET of the nm set.  Anything else means the
# link line carries objects the target does not own -- a broken CMake graph.
#
# owner: main, 2026-12-04 11:33, per the owner's ruling of 11:23 and his
# question of 11:31 ("такой скрипт должен работать почти мгновенно").
set -u
cross=""
if [[ ${1:-} == --crosscheck ]]; then cross="--crosscheck"; shift; fi
root=/dev/shm/openhrs-landing
repo=/home/marcusmae/forge/hampson_russell
out=~/scratch/openhrs/nmcensus
tool=$HOME/scratch/openhrs/nmcensus.py
mkdir -p "$out"
main=$(git -C "$repo" rev-parse refs/heads/main)
snapshots=$("$root/build-snapshotter" list -socket "$root/plugin.sock" | awk -F'\t' '$2 == "Committed" {print $1}')
base=
for candidate in $(git -C "$repo" rev-list --first-parent -n 50 main); do
    # Two snapshot spellings exist in the inventory: git-<sha> (older exports)
    # and flat-git-<sha> (current).  Matching only the first found NOTHING once
    # main's tip started being exported flat (2026-12-04 15:20, w15-nmcensus),
    # and the wrapper then refused with "no committed snapshot among the last
    # 50 main commits"; layer-bodycmp.sh has accepted both spellings since its
    # own flat exports appeared.
    if grep -qx "git-$candidate" <<<"$snapshots" || grep -qx "flat-git-$candidate" <<<"$snapshots"; then
        base=$candidate; break
    fi
done
[[ -n $base ]] || { echo "nmcensus: no committed snapshot among the last 50 main commits" >&2; exit 1; }
generation=git-$base
grep -qx "git-$base" <<<"$snapshots" || generation=flat-git-$base
view=$(mktemp -d "$root/views/v.XXXXXX")
"$root/build-snapshotter" run -socket "$root/plugin.sock" -state "$root/state" -path "$view" \
    -generation "$generation" -- env out="$out" repo="$repo" main="$main" tool="$tool" cross="$cross" bash -uc '
        mount --bind "$PWD" /dev/shm/openhrs-warm
        cd /dev/shm/openhrs-warm
        if [[ $(git rev-parse HEAD) != "$main" ]]; then
            git fetch -q "$repo" "$main"
            git checkout -q --detach "$main"
        fi
        for preset in $1; do
            build=build/$preset
            ninja -C "$build" build.ninja >/dev/null
            mapfile -t targets < <(grep -oE "(CXX_SHARED_LIBRARY|EXECUTABLE|CXX_STATIC_LIBRARY)_LINKER__[A-Za-z0-9_]+_(Release|Debug|RelWithDebInfo|MinSizeRel)" \
                                  "$build/build.ninja" \
                                  | sed -E "s/^[A-Z_]+_LINKER__//; s/_(Release|Debug|RelWithDebInfo|MinSizeRel)$//" \
                                  | sort -u)
            python3 "$tool" $cross "$preset" "$build" "$out" "${targets[@]}"
        done
    ' nmcensus "$*"
rc=$?
rmdir "$view" 2>/dev/null || true
exit $rc

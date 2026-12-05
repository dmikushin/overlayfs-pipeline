#!/usr/bin/env bash
# nmcensus.sh [--crosscheck] [--ignore-object-library NAME]... OUTDIR PRESET...
#
# Link census of every linked target of each preset (build/<PRESET> of the
# project tree), read from the objects with llvm-nm by nmcensus.py, at the tip
# of the published ref. It runs in a throwaway snapshot through the landing
# adapter (`overlay-land.sh --exec`), so it never writes to a shared tree and
# needs no settings of its own: the project's configuration is the one its
# landing entry point already exports.
#
# Required environment:
#   OVERLAY_LAND   the project's landing entry point: a command that accepts
#                  `--exec -o DIR -- CMD` like overlay-land.sh (directly with
#                  the project's settings, or through `build-snapshotter exec
#                  -project P -o DIR -- CMD` to the pipeline daemon)
#
# Default run: no link is attempted. Each target's own objects are built (as
# objects only) and read; --crosscheck additionally links each target and
# requires the linker's undefined names to be a subset of the nm set.
# Results: OUTDIR/<preset>-nm.tsv and the per-target files nmcensus.py writes.
set -euo pipefail

say() { printf 'nmcensus: %s\n' "$*" >&2; }
[[ -n ${OVERLAY_LAND:-} ]] || { say "configuration error: OVERLAY_LAND (the project's landing entry point) is not set"; exit 2; }
options=()
while [[ ${1:-} == --* ]]; do
    case $1 in
        --crosscheck) options+=("$1"); shift ;;
        --ignore-object-library) options+=("$1" "${2:?--ignore-object-library needs NAME}"); shift 2 ;;
        *) say "unknown option $1"; exit 2 ;;
    esac
done
if (( $# < 2 )); then
    printf 'Usage: %s [--crosscheck] [--ignore-object-library NAME]... OUTDIR PRESET...\n' "$0" >&2
    exit 2
fi
out=$1
shift
[[ $out == /* ]] || out=$PWD/$out
mkdir -p "$out"
tool=$(cd "$(dirname "$0")" && pwd)/nmcensus.py
[[ -r $tool ]] || { say "$tool is missing; it is installed next to this script"; exit 2; }

# Options and presets go through as separate words: count, then both lists.
# The census writes into $OVERLAY_LAND_OUT inside the snapshot; `--exec -o`
# extracts it into OUTDIR as the caller, so the pipeline (which may run as
# another user) never writes the caller's directories.
# The census script travels as an argument: a project build sees no host
# path but its own (the pipeline gives it a minimal root).
exec "$OVERLAY_LAND" --exec -o "$out" -- bash -euc '
    source=$1 nopt=$2
    shift 2
    options=("${@:1:nopt}")
    shift "$nopt"
    for preset; do
        python3 -c "$source" "${options[@]}" "$preset" "build/$preset" "$OVERLAY_LAND_OUT"
    done
' nmcensus "$(cat "$tool")" "${#options[@]}" "${options[@]}" "$@"

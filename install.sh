#!/usr/bin/env bash
# install.sh DEST -- install the committed state of this repository as an
# immutable release DEST/<commit>/{build-snapshotter,overlay-land.sh,
# nmcensus.sh,nmcensus.py}.
#
# A service must run a release, never this working tree: an edit here would
# otherwise reach live landings before it is tested or committed. The release
# is built from `git archive HEAD`, so uncommitted changes cannot leak into it,
# and an existing release directory is never overwritten. Prints the entry paths.
set -euo pipefail

say() { printf 'install: %s\n' "$*" >&2; }
(( $# == 1 )) && [[ $1 == /* ]] || { say "usage: install.sh DEST (absolute)"; exit 2; }
dest=$1
src=$(cd "$(dirname "$0")" && git rev-parse --show-toplevel)
commit=$(git -C "$src" rev-parse --short=12 HEAD)
release=$dest/$commit
[[ ! -e $release ]] || { say "$release already exists; a release is immutable"; exit 1; }
[[ -z $(git -C "$src" status --porcelain --untracked-files=no) ]] ||
    say "working tree has uncommitted changes; installing HEAD $commit without them"

mkdir -p "$dest"
stage=$(mktemp -d "$dest/.stage-$commit.XXXXXX")
trap 'rm -rf "$stage"' EXIT
git -C "$src" archive HEAD | tar -x -C "$stage"
( cd "$stage" && GO111MODULE=on go build -trimpath -o build-snapshotter . )
mkdir "$stage/release"
install -m 0555 "$stage/build-snapshotter" "$stage/release/build-snapshotter"
for script in overlay-land.sh nmcensus.sh nmcensus.py; do
    install -m 0555 "$stage/$script" "$stage/release/$script"
done
mv -T "$stage/release" "$release"
say "installed $commit"
printf '%s\n' "$release/build-snapshotter" "$release/overlay-land.sh" "$release/nmcensus.sh"

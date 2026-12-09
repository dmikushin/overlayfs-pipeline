#!/bin/bash
# folder_safepath_fixture.sh SHAPE ROOT TREE FOV: folder_rechain.py (from TREE) run directly on a folder
# the client shaped, as the independent review's probes did (reviews/independent-folder/probe/
# rechain_ignored_symlink_escape.sh, independent-folder2/probe/rechain_symlink_rmtree_outside.sh,
# independent-folder/probe/rechain_opaque_drop.sh). SHAPE:
#   escape  ignored symlink gen -> outside/; the new base adds the file gen/victim.txt (outside/victim.txt exists)
#   rmtree  ignored symlink gen -> outside/; the new base adds the file gen/precious (outside/precious/ is a directory)
#   opaque  the agent replaced d/ wholesale through the fork (d/ opaque in the upper) keeping d/keep.c byte-identical
# Prints key=value lines: rc=, plan_exists=, outside=<what outside/ holds>, stderr=, dropped=, shows_d=.
set -u
SHAPE=$1 R=$2 TREE=$3 FOV=$4
rm -rf "$R"; mkdir -p "$R"; cd "$R"
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null
G="git -c user.name=a -c user.email=a@b"
mkdir -p canon l0 l1 outside repo/refs/heads repo/objects/info hooks upper work mnt
case $SHAPE in
  escape|rmtree)
    f=victim.txt; [ $SHAPE = rmtree ] && f=precious
    (cd canon && git init -q && printf 'gen\n' > .gitignore && echo t > top.c && git add . && $G commit -qm O) >/dev/null
    O=$(git -C canon rev-parse HEAD)
    (cd canon && mkdir gen && echo UPSTREAM > gen/$f && git add -f gen/$f && $G commit -qm N) >/dev/null
    N=$(git -C canon rev-parse HEAD)
    git -C canon archive $O | tar -x -C l0; mkdir -p l1/gen; cp canon/gen/$f l1/gen/
    if [ $SHAPE = rmtree ]; then mkdir outside/precious; echo ENGINE > outside/precious/state.json; else echo ENGINE > outside/victim.txt; fi
    ln -s "$R/outside" upper/gen ;;
  opaque)
    (cd canon && git init -q && mkdir d && echo keep > d/keep.c && echo old > d/old.c && echo t > top.c && git add . && $G commit -qm O) >/dev/null
    O=$(git -C canon rev-parse HEAD)
    (cd canon && echo t2 > top.c && $G commit -qam N) >/dev/null
    N=$(git -C canon rev-parse HEAD)
    git -C canon archive $O | tar -x -C l0; cp canon/top.c l1/top.c ;;
esac
echo $O > repo/HEAD
echo "$R/canon/.git/objects" > repo/objects/info/alternates
printf '[core]\n\trepositoryformatversion = 0\n\tbare = false\n' > repo/config
GIT_DIR=repo git read-tree $O
echo "gitdir: $R/repo" > upper/.git
if [ $SHAPE = opaque ]; then
  "$FOV" -o lowerdir=$R/l0,upperdir=$R/upper,workdir=$R/work mnt && rm -rf mnt/d && mkdir mnt/d && echo keep > mnt/d/keep.c && echo new > mnt/d/new.c && fusermount3 -u mnt
fi
python3 "$TREE/folder_rechain.py" --mode rechain --upper "$R/upper" --work "$R/work" --old-lowers "$R/l0" --new-lowers "$R/l1:$R/l0" \
  --store "$R/canon/.git/objects" --old-base $O --new-base $N --scratch "$R/scratch" --plan "$R/plan" --fov "$FOV" \
  --git-dir "$R/repo" --hooks-dir "$R/hooks" > report.json 2> stderr.txt
echo "rc=$?"
echo "plan_exists=$([ -e plan/plan.json ] && echo yes || echo no)"
echo "outside=$(cd outside && { find . -mindepth 1 -printf '%y:%p\n' | sort; cat victim.txt precious/state.json 2>/dev/null; } | tr '\n' ' ')"
echo "stderr=$(tr '\n' ' ' < stderr.txt)"
echo "dropped=$(python3 -c "import json;print(' '.join(json.load(open('report.json')).get('dropped_same_as_new_lower', [])))" 2>/dev/null)"
if [ $SHAPE = opaque ]; then
  "$FOV" -o lowerdir=$R/l1:$R/l0,upperdir=$R/upper,workdir=$R/work mnt && echo "shows_d=$(ls mnt/d | tr '\n' ' ')" && fusermount3 -u mnt
fi

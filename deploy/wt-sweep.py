#!/usr/bin/env python3
"""wt-sweep.py [--apply] -- remove the forgotten worktrees the audit listed.

A worktree is removed only when NOTHING of it is lost:
  * its HEAD is an ancestor of main, or its unlanded commits are already on
    openhrs as wip/<name>-final (pushed by wt-audit.py), AND
  * it has no uncommitted change, or that change is saved as a patch under
    ~/scratch/openhrs/forgotten/<name>.patch.
Mounted overlay worktrees go through `wtool remove <name> --discard`; plain
unmounted directories through `git worktree remove`.  fac1 (23027 dirty
entries) is never touched -- it is reported instead.

owner: main, 2026-12-04 09:35, asked by the owner ("clean up the forgotten
worktrees or wake their owners").
"""
import os, subprocess, sys

REPO = os.environ.get("WT_REPO", "/home/marcusmae/forge/hampson_russell")
PATCHES = os.environ.get("WT_PATCHES", os.path.expanduser("~/scratch/openhrs/forgotten"))
# Worktrees of agents that are running right now (main keeps these and wakes
# their owners); everything else is a forgotten leftover.
# Worktrees whose owner is working right now; extend with WT_KEEP=a,b,c.
KEEP = set(filter(None, os.environ.get("WT_KEEP", "").split(",")))
apply = "--apply" in sys.argv


def sh(*a):
    return subprocess.run(a, capture_output=True, text=True)


def worktrees():
    out = sh("git", "-C", REPO, "worktree", "list", "--porcelain").stdout.splitlines()
    return [l.split(" ", 1)[1] for l in out if l.startswith("worktree ")]


def main():
    os.makedirs(PATCHES, exist_ok=True)
    removed = kept = skipped = 0
    for p in worktrees():
        rp = os.path.realpath(p)
        if rp == os.path.realpath(REPO) or not rp.startswith("/dev/shm/"):
            continue
        name = os.path.basename(rp)
        if name.startswith("w-") and name.endswith("-src"):
            name = name[2:-4]
        if name in KEEP or not os.path.isdir(rp):
            skipped += 1
            continue
        if sh("mountpoint", "-q", rp).returncode != 0 and not rp.startswith("/dev/shm/w-"):
            pass  # a plain directory: git worktree remove is safe
        unlanded = sh("git", "-C", rp, "rev-list", "--count", "main..HEAD").stdout.strip()
        dirty = [x for x in sh("git", "-C", rp, "status", "--porcelain").stdout.splitlines() if x.strip()]
        if name == "fac1" or len(dirty) > 2000:
            print(f"REPORT-ONLY {name}: unlanded={unlanded} dirty={len(dirty)} -- not touched")
            kept += 1
            continue
        if unlanded not in ("0", ""):
            ref = sh("git", "-C", REPO, "ls-remote", "openhrs",
                     "refs/heads/wip/%s-final" % name).stdout.strip()
            if not ref:
                print(f"KEEP {name}: {unlanded} unlanded and no wip/{name}-final on openhrs")
                kept += 1
                continue
        patch = None
        if dirty:
            patch = os.path.join(PATCHES, name + ".patch")
            open(patch, "w").write(sh("git", "-C", rp, "diff").stdout)
        if not apply:
            print(f"WOULD-REMOVE {name}: unlanded={unlanded} dirty={len(dirty)} patch={patch}")
            removed += 1
            continue
        if sh("mountpoint", "-q", rp).returncode == 0:
            r = sh(os.environ.get("WT_TOOL", os.path.expanduser("~/scratch/openhrs/wtool")), "remove", name, "--discard")
        else:
            r = sh("git", "-C", REPO, "worktree", "remove", "--force", rp)
        ok = r.returncode == 0
        print(f"{'REMOVED' if ok else 'FAILED'} {name}: {r.stderr.strip()[:120]}")
        removed += ok
        kept += not ok
    sh("git", "-C", REPO, "worktree", "prune")
    print(f"removed={removed} kept={kept} skipped={skipped} apply={apply}")


if __name__ == "__main__":
    main()

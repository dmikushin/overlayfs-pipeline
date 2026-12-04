#!/usr/bin/env python3
"""wt-audit.py -- inventory of the overlay worktrees under /dev/shm.

For every registered git worktree and every mounted overlay it prints one line:
  name  state  unlanded  dirty  upper_mtime_age_min  backup
state: mounted | unmounted-dir-exists | registration-only
backups: pushed to openhrs wip/<name>-final when anything is unlanded.

owner: main, 2026-12-04 09:30, asked by the owner ("clean up the forgotten
worktrees or wake their owners").
"""
import os, subprocess, sys, time

REPO = os.environ.get("WT_REPO", "/home/marcusmae/forge/hampson_russell")
UPPERS = "/dev/shm/openhrs-wtupper"


def sh(*a, **k):
    return subprocess.run(a, capture_output=True, text=True, **k)


def main():
    now = time.time()
    regs = sh("git", "-C", REPO, "worktree", "list", "--porcelain").stdout.splitlines()
    paths = [l.split(" ", 1)[1] for l in regs if l.startswith("worktree ")]
    main_wt = os.path.realpath(REPO)
    print(f"{'name':28} {'state':20} {'unlanded':>8} {'dirty':>5} {'age_min':>7}  backup")
    n = {"mounted": 0, "unmounted-dir-exists": 0, "registration-only": 0}
    for p in paths:
        rp = os.path.realpath(p)
        if rp == main_wt:
            continue
        name = os.path.basename(rp)
        if name.startswith("w-") and name.endswith("-src"):
            name = name[2:-4]
        mounted = sh("mountpoint", "-q", rp).returncode == 0
        if mounted:
            state = "mounted"
        elif os.path.isdir(rp):
            state = "unmounted-dir-exists"
        else:
            state = "registration-only"
        n[state] += 1
        unlanded = dirty = "-"
        age = "-"
        if state != "registration-only":
            r = sh("git", "-C", rp, "rev-list", "--count", "main..HEAD")
            unlanded = r.stdout.strip() or "?"
            d = sh("git", "-C", rp, "status", "--porcelain")
            dirty = str(len([x for x in d.stdout.splitlines() if x.strip()]))
            up = os.path.join(UPPERS, name, "upper")
            try:
                age = f"{(now - os.stat(up).st_mtime) / 60:.0f}"
            except OSError:
                age = "-"
        backup = ""
        if unlanded not in ("-", "0") or dirty not in ("-", "0"):
            r = sh("git", "-C", rp, "push", "-q", "openhrs", "HEAD:refs/heads/wip/%s-final" % name)
            backup = "wip/%s-final" % name if r.returncode == 0 else "PUSH-FAILED"
        if state != "registration-only":
            print(f"{name:28} {state:20} {unlanded:>8} {dirty:>5} {age:>7}  {backup}")
    print("counts:", n, "total registered:", len(paths))


if __name__ == "__main__":
    main()

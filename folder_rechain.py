#!/usr/bin/env python3
"""Service-side part of the merge rechain (design amendments A1, C1, C2), run as the service user
while the folder is UNMOUNTED.

1. Mount the OLD view read-only and privately (lowerdir = upper:old lowers, no upperdir).
2. W = commit of the working tree: temporary index (read-tree HEAD, add -A), write-tree, commit-tree
   with parent HEAD. Objects go to a scratch object dir; the working tree is not touched.
3. Merge NEW with W, merge base OLD (git merge-tree --write-tree). Merged commit M (parents W, NEW).
4. Write exactly the paths whose content differs between tree(W) and tree(M) into the upper
   (content of M, mtime now; deletions become whiteouts c 0 0).
5. Import the scratch objects into the folder repository; set its index and HEAD (branch) to M.
6. On the upper: delete every ignored file (per M's .gitignore), then mtime = now on every
   remaining non-ignored file outside .git.
Prints one JSON object with what it did.
"""
import argparse
import json
import os
import shutil
import stat
import subprocess
import sys
import time


def run(cmd, env=None, cwd=None, inp=None, check=True):
    p = subprocess.run(cmd, env=env, cwd=cwd, input=inp, capture_output=True)
    if check and p.returncode != 0:
        sys.stderr.write("rechain_merge: %s failed rc=%d\n%s\n" % (cmd, p.returncode, p.stderr.decode()))
        sys.exit(2)
    return p


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--upper", required=True)
    a.add_argument("--old-lowers", required=True, help="colon list, newest first")
    a.add_argument("--store", required=True, help="shared objects dir")
    a.add_argument("--old-base", required=True)
    a.add_argument("--new-base", required=True)
    a.add_argument("--scratch", required=True)
    a.add_argument("--fov", required=True)
    a.add_argument("--new-lower", help="variant: drop upper files byte-identical to the new lowers (A1 clause)")
    o = a.parse_args()
    t0 = time.monotonic()
    report = {}
    view = os.path.join(o.scratch, "view")
    objs = os.path.join(o.scratch, "objects")
    shutil.rmtree(o.scratch, ignore_errors=True)
    os.makedirs(view)
    os.makedirs(os.path.join(objs, "info"))
    gitdir = os.path.join(o.upper, ".git")
    run([o.fov, "-o", "lowerdir=%s:%s" % (o.upper, o.old_lowers), view])
    try:
        env = dict(os.environ, GIT_DIR=os.path.join(view, ".git"), GIT_WORK_TREE=view,
                   GIT_INDEX_FILE=os.path.join(o.scratch, "index.W"), GIT_OBJECT_DIRECTORY=objs,
                   GIT_ALTERNATE_OBJECT_DIRECTORIES="%s:%s" % (os.path.join(view, ".git", "objects"), o.store),
                   GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL="/dev/null",
                   GIT_AUTHOR_NAME="service", GIT_AUTHOR_EMAIL="svc@x",
                   GIT_COMMITTER_NAME="service", GIT_COMMITTER_EMAIL="svc@x")
        g = lambda *args, **kw: run(["git", "-c", "core.hooksPath=/dev/null", "-c", "core.fsmonitor=false"] + list(args), env=env, **kw)
        head = g("rev-parse", "HEAD").stdout.decode().strip()
        g("read-tree", "HEAD")
        g("add", "-A")
        w_tree = g("write-tree").stdout.decode().strip()
        w = g("commit-tree", w_tree, "-p", head, "-m", "rechain: working tree of the folder").stdout.decode().strip()
        mt = g("merge-tree", "--write-tree", "--merge-base=" + o.old_base, o.new_base, w, check=False)
        lines = mt.stdout.decode().split("\n")
        m_tree = lines[0].strip()
        report["merge_rc"] = mt.returncode
        report["merge_messages"] = [l for l in lines[1:] if l]
        m = g("commit-tree", m_tree, "-p", w, "-p", o.new_base, "-m", "rechain: merge new base").stdout.decode().strip()
        diff = g("diff-tree", "-r", "-z", "--no-renames", w_tree, m_tree).stdout.decode().split("\0")
    finally:
        run(["fusermount3", "-u", view])
    env = dict(env, GIT_DIR=gitdir, GIT_WORK_TREE=o.upper,
               GIT_ALTERNATE_OBJECT_DIRECTORIES="%s:%s" % (os.path.join(gitdir, "objects"), o.store))
    # raw diff-tree -z: ":om nm os ns S\0path\0"
    written, whiteouts, skipped = [], [], []
    i = 0
    while i < len(diff) - 1:
        meta, path = diff[i], diff[i + 1]
        i += 2
        _, nmode, _, nsha, st = meta.lstrip(":").split(" ")
        dst = os.path.join(o.upper, path)
        if nmode == "160000" or meta.split(" ")[0].lstrip(":") == "160000":
            skipped.append(path)
            continue
        data = None if st == "D" else run(["git", "cat-file", "blob", nsha], env=env).stdout
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        if os.path.lexists(dst):
            if os.path.isdir(dst) and not os.path.islink(dst):
                shutil.rmtree(dst)
            else:
                os.unlink(dst)
        if st == "D":
            os.mknod(dst, stat.S_IFCHR | 0o000, os.makedev(0, 0))
            whiteouts.append(path)
            continue
        if nmode == "120000":
            os.symlink(data.decode(), dst)
        else:
            with open(dst, "wb") as f:
                f.write(data)
            os.chmod(dst, 0o755 if nmode == "100755" else 0o644)
        written.append(path)
    # Whiteouts inside the raw upper .git (e.g. index.lock, HEAD.lock: the fork whites out names
    # removed in a merged directory) look like existing lock files to a host-side git. Drop every
    # whiteout under .git that shadows nothing in a lower.
    dropped = []
    lowers = o.old_lowers.split(":")
    for root, _, files in os.walk(gitdir):
        for fn in files:
            p = os.path.join(root, fn)
            st_ = os.lstat(p)
            if stat.S_ISCHR(st_.st_mode) and st_.st_rdev == 0:
                rel = os.path.relpath(p, o.upper)
                if not any(os.path.lexists(os.path.join(l, rel)) for l in lowers):
                    os.unlink(p)
                    dropped.append(rel)
    report["dropped_git_whiteouts"] = dropped
    # import the scratch objects into the folder repository, then index and HEAD := M
    for root, _, files in os.walk(objs):
        rel = os.path.relpath(root, objs)
        if rel.startswith("info"):
            continue
        os.makedirs(os.path.join(gitdir, "objects", rel), exist_ok=True)
        for fn in files:
            d = os.path.join(gitdir, "objects", rel, fn)
            if not os.path.exists(d):
                shutil.copy2(os.path.join(root, fn), d)
    renv = dict(env, GIT_DIR=gitdir, GIT_WORK_TREE=o.upper, GIT_OBJECT_DIRECTORY=os.path.join(gitdir, "objects"),
                GIT_ALTERNATE_OBJECT_DIRECTORIES=o.store)
    del renv["GIT_INDEX_FILE"]
    run(["git", "read-tree", m], env=renv)
    run(["git", "update-ref", "-m", "rechain onto %s" % o.new_base, "HEAD", m], env=renv)
    # C2 on the unmounted upper: drop ignored files, touch the rest
    gi = os.path.join(o.scratch, "gitignore.M")
    with open(gi, "wb") as f:
        f.write(run(["git", "cat-file", "-p", "%s:.gitignore" % m], env=renv, check=False).stdout)
    ign = run(["git", "ls-files", "-z", "--others", "--ignored", "--exclude-from=" + gi], env=renv, cwd=o.upper).stdout.decode().split("\0")
    ignored = [p for p in ign if p]
    for p in ignored:
        os.unlink(os.path.join(o.upper, p))
    dropped_same = []
    if o.new_lower:
        lowers_new = [o.new_lower] + o.old_lowers.split(":")
        for root, dirs, files in os.walk(o.upper):
            if root == o.upper and ".git" in dirs:
                dirs.remove(".git")
            for fn in files:
                p = os.path.join(root, fn)
                rel = os.path.relpath(p, o.upper)
                st_ = os.lstat(p)
                if not stat.S_ISREG(st_.st_mode):
                    continue
                for l in lowers_new:
                    q = os.path.join(l, rel)
                    if os.path.lexists(q):
                        sq = os.lstat(q)
                        if stat.S_ISREG(sq.st_mode) and (sq.st_mode & 0o111) == (st_.st_mode & 0o111):
                            with open(p, "rb") as f1, open(q, "rb") as f2:
                                if f1.read() == f2.read():
                                    os.unlink(p)
                                    dropped_same.append(rel)
                        break
    report["dropped_same_as_new_lower"] = dropped_same
    now = time.time()
    touched = []
    for root, dirs, files in os.walk(o.upper):
        if root == o.upper and ".git" in dirs:
            dirs.remove(".git")
        for fn in files:
            p = os.path.join(root, fn)
            st_ = os.lstat(p)
            if stat.S_ISCHR(st_.st_mode) or fn.startswith(".wh."):
                continue
            os.utime(p, (now, now), follow_symlinks=False)
            touched.append(os.path.relpath(p, o.upper))
    report.update(head_before=head, W=w, W_tree=w_tree, M=m, M_tree=m_tree, written=written, whiteouts=whiteouts,
                  skipped_gitlinks=skipped, deleted_ignored=ignored, touched=sorted(touched),
                  seconds=round(time.monotonic() - t0, 3))
    print(json.dumps(report, indent=1))


if __name__ == "__main__":
    main()

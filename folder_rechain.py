#!/usr/bin/env python3
"""Service side of a folder's rechain and of its materialized base (design/one-folder.md D1, S2).

Run by `build-snapshotter folder-job` as the service user, in a job unit of the service's user
manager (a normal mount namespace: fusermount3 works there), while the folder's own mount is
STOPPED. Derived from the feasibility experiment's rechain_merge.py (slices/onefolder-experiment).

rechain (D1), following the published line from the old base to the new one:
1. the caller appends the new lower (--new-lowers is the new chain, top first);
2. W = commit of the working tree, built in a private read-only view (lowerdir = upper:old lowers)
   with a temporary index; objects go to a scratch directory; the working tree is not touched;
3. T = three-way merge: base = old HEAD's tree, ours = new base's tree, theirs = W's tree
   (git merge-tree --write-tree --merge-base); conflicts stay as conflict markers in T;
4. M = commit with parents (old HEAD, new base) and the new base's tree; HEAD := M (detached);
5. through a private writable mount of the new chain over the upper: write the paths where T
   differs from W, and set the index to T, so the agent's changes stay uncommitted (staged);
6. on the unmounted upper: delete every ignored file, delete every file byte-identical to the
   file the new lower chain has at that path, set mtime = now on the remaining non-ignored files.

materialize (S2, a base off the published line): the lowers are the snapshots up to the nearest
first-parent ancestor G that has one; W = G's tree; T = the base's tree; HEAD := base; step 5 writes
the difference into the upper with mtime = now (newer than every warm object). Nothing is deleted.

Prints one JSON object with what it did; exit 2 on a failure.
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
        sys.stderr.write("folder_rechain: %s failed rc=%d\n%s\n" % (cmd, p.returncode, p.stderr.decode(errors="replace")))
        sys.exit(2)
    return p


def is_whiteout(st_):
    return stat.S_ISCHR(st_.st_mode) and st_.st_rdev == 0


def same_file(a, b):
    """True when A (an upper file) has the same type, content and exec bit as B (a lower file)."""
    sa, sb = os.lstat(a), os.lstat(b)
    if stat.S_ISLNK(sa.st_mode) and stat.S_ISLNK(sb.st_mode):
        return os.readlink(a) == os.readlink(b)
    if not (stat.S_ISREG(sa.st_mode) and stat.S_ISREG(sb.st_mode)):
        return False
    if (sa.st_mode & 0o111) != (sb.st_mode & 0o111) or sa.st_size != sb.st_size:
        return False
    with open(a, "rb") as f1, open(b, "rb") as f2:
        while True:
            x, y = f1.read(1 << 20), f2.read(1 << 20)
            if x != y:
                return False
            if not x:
                return True


def lower_of(lowers, rel):
    """The file the lower chain (top first) shows at REL, or None (absent or whited out)."""
    parts = rel.split("/")
    for l in lowers:
        for i in range(1, len(parts)):
            d = os.path.join(l, *parts[:i])
            if os.path.lexists(d) and is_whiteout(os.lstat(d)):
                return None
        q = os.path.join(l, rel)
        if os.path.lexists(q):
            return None if is_whiteout(os.lstat(q)) else q
    return None


def upper_files(upper):
    """Files (not directories, not whiteouts) of the raw upper outside the root .git."""
    out = []
    for root, dirs, files in os.walk(upper):
        if root == upper and ".git" in dirs:
            dirs.remove(".git")
        for fn in files:
            p = os.path.join(root, fn)
            if is_whiteout(os.lstat(p)) or fn.startswith(".wh."):
                continue
            out.append(os.path.relpath(p, upper))
    return sorted(out)


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--mode", choices=("rechain", "materialize"), required=True)
    a.add_argument("--upper", required=True)
    a.add_argument("--work", required=True)
    a.add_argument("--old-lowers", required=True, help="colon list, top first")
    a.add_argument("--new-lowers", required=True, help="colon list, top first")
    a.add_argument("--store", required=True, help="the canonical repository's objects directory")
    a.add_argument("--extra-objects", default="", help="objects directory of commits the client sent (off-line base)")
    a.add_argument("--new-base", required=True)
    a.add_argument("--scratch", required=True)
    a.add_argument("--fov", required=True)
    o = a.parse_args()
    t0 = time.monotonic()
    report = {"mode": o.mode}
    view = os.path.join(o.scratch, "view")
    mnt = os.path.join(o.scratch, "mnt")
    objs = os.path.join(o.scratch, "objects")
    shutil.rmtree(o.scratch, ignore_errors=True)
    os.makedirs(view)
    os.makedirs(mnt)
    os.makedirs(os.path.join(objs, "info"))
    alternates = [o.store] + ([o.extra_objects] if o.extra_objects else [])
    base_env = dict(os.environ, GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL="/dev/null",
                    GIT_AUTHOR_NAME="overlayfs-pipeline", GIT_AUTHOR_EMAIL="overlayfs-pipeline@localhost",
                    GIT_COMMITTER_NAME="overlayfs-pipeline", GIT_COMMITTER_EMAIL="overlayfs-pipeline@localhost")
    # Engine-side git never runs the folder's hooks or fsmonitor (design S1: the agent can still
    # write the folder's .git/config until S3 makes it read-only).
    safe = ["git", "-c", "core.hooksPath=/dev/null", "-c", "core.fsmonitor=false", "-c", "safe.directory=*"]

    # Steps 2-4 in the read-only view of the old chain.
    run([o.fov, "-o", "lowerdir=%s:%s" % (o.upper, o.old_lowers), view])
    try:
        env = dict(base_env, GIT_DIR=os.path.join(view, ".git"), GIT_WORK_TREE=view,
                   GIT_INDEX_FILE=os.path.join(o.scratch, "index.W"), GIT_OBJECT_DIRECTORY=objs,
                   GIT_ALTERNATE_OBJECT_DIRECTORIES=":".join([os.path.join(view, ".git", "objects")] + alternates))
        g = lambda *args, **kw: run(safe + list(args), env=env, **kw)
        head = g("rev-parse", "--verify", "HEAD^{commit}").stdout.decode().strip()
        head_tree = g("rev-parse", "HEAD^{tree}").stdout.decode().strip()
        new_tree = g("rev-parse", o.new_base + "^{tree}").stdout.decode().strip()
        if o.mode == "rechain":
            g("read-tree", "HEAD")
            g("add", "-A")
            w_tree = g("write-tree").stdout.decode().strip()
            w = g("commit-tree", w_tree, "-p", head, "-m", "folder rechain: working tree").stdout.decode().strip()
            mt = g("merge-tree", "--write-tree", "--name-only", "--merge-base=" + head_tree, o.new_base, w, check=False)
            if mt.returncode not in (0, 1):
                sys.stderr.write("folder_rechain: merge-tree failed rc=%d\n%s\n" % (mt.returncode, mt.stderr.decode(errors="replace")))
                sys.exit(2)
            out = mt.stdout.decode().split("\n")
            t_tree = out[0].strip()
            conflicts, i = [], 1
            while i < len(out) and out[i]:
                conflicts.append(out[i])
                i += 1
            report["conflicts"] = sorted(set(conflicts))
            report["merge_messages"] = [l for l in out[i:] if l]
            m = g("commit-tree", new_tree, "-p", head, "-p", o.new_base,
                  "-m", "folder rechain onto %s" % o.new_base).stdout.decode().strip()
            report.update(W=w, W_tree=w_tree)
        else:
            w_tree, t_tree, m = head_tree, new_tree, o.new_base
            report["conflicts"] = []
        diff = g("diff-tree", "-r", "-z", "--no-renames", w_tree, t_tree).stdout.decode().split("\0")
        gitlinks = [l.split("\t", 1)[1] for l in g("ls-tree", "-r", "-z", t_tree).stdout.decode().split("\0")
                    if l.startswith("160000 ")]
    finally:
        run(["fusermount3", "-u", view])

    # Step 5 through a private writable mount of the new chain (no trash: the merged content
    # replaces the agent's version and contains its edit). The workdir is emptied first: the fork
    # at 0b11d53a8dab leaves removed directories in it as work/N and restarts N at every mount, so
    # a later mkdir fails with EEXIST (design D4; experiment repro_workdir_leak.sh).
    for e in os.listdir(o.work):
        p = os.path.join(o.work, e)
        shutil.rmtree(p) if os.path.isdir(p) and not os.path.islink(p) else os.unlink(p)
    run([o.fov, "-o", "lowerdir=%s,upperdir=%s,workdir=%s" % (o.new_lowers, o.upper, o.work), mnt])
    try:
        env = dict(base_env, GIT_DIR=os.path.join(mnt, ".git"), GIT_WORK_TREE=mnt,
                   GIT_ALTERNATE_OBJECT_DIRECTORIES=":".join([objs] + alternates))
        g = lambda *args, **kw: run(safe + list(args), env=env, **kw)
        written, deleted, skipped = [], [], []
        i = 0
        while i < len(diff) - 1:
            meta, path = diff[i], diff[i + 1]
            i += 2
            omode, nmode, _, nsha, st = meta.lstrip(":").split(" ")
            if "160000" in (omode, nmode):
                skipped.append(path)  # a submodule's checkout comes from the lower
                continue
            dst = os.path.join(mnt, path)
            if os.path.lexists(dst):
                if os.path.isdir(dst) and not os.path.islink(dst):
                    shutil.rmtree(dst)
                else:
                    os.unlink(dst)
            if st == "D":
                deleted.append(path)
                continue
            data = g("cat-file", "blob", nsha).stdout
            os.makedirs(os.path.dirname(dst) or mnt, exist_ok=True)
            if nmode == "120000":
                os.symlink(data.decode(), dst)
            else:
                with open(dst, "wb") as f:
                    f.write(data)
                os.chmod(dst, 0o755 if nmode == "100755" else 0o644)
            written.append(path)
        # The new commits and blobs into the folder's own object store (the agent's git needs them).
        dest = os.path.join(mnt, ".git", "objects")
        for srcdir in [objs] + ([o.extra_objects] if o.extra_objects else []):
            for root, _, files in os.walk(srcdir):
                rel = os.path.relpath(root, srcdir)
                if rel == "info" or rel.startswith("info/") or "incoming-" in rel:
                    continue
                os.makedirs(os.path.join(dest, rel), exist_ok=True)
                for fn in files:
                    d = os.path.join(dest, rel, fn)
                    if not os.path.exists(d):
                        shutil.copyfile(os.path.join(root, fn), d)
        env["GIT_ALTERNATE_OBJECT_DIRECTORIES"] = ":".join(alternates)
        g("update-ref", "--no-deref", "-m", "folder %s onto %s" % (o.mode, o.new_base), "HEAD", m)
        g("read-tree", t_tree)
        # Ignored files of the upper (step 6), decided by the merged tree's rules, per repository:
        # a path inside a submodule follows the submodule's own rules.
        ignored = []
        groups = {}
        for p in upper_files(o.upper):
            owner = ""
            for gl in gitlinks:
                if p.startswith(gl + "/") and len(gl) > len(owner):
                    owner = gl
            groups.setdefault(owner, []).append(p)
        for owner, paths in groups.items():
            if owner and not os.path.exists(os.path.join(mnt, owner, ".git")):
                continue
            cenv = env if not owner else base_env
            cmd = safe + (["-C", os.path.join(mnt, owner)] if owner else []) + ["check-ignore", "--stdin", "-z"]
            rels = [p[len(owner) + 1:] if owner else p for p in paths]
            ci = run(cmd, env=cenv, inp="\0".join(rels).encode() + b"\0", check=False)
            if ci.returncode not in (0, 1):
                sys.stderr.write("folder_rechain: check-ignore in %r failed rc=%d\n%s\n" % (owner, ci.returncode, ci.stderr.decode(errors="replace")))
                sys.exit(2)
            ignored += [(owner + "/" + r) if owner else r for r in ci.stdout.decode().split("\0") if r]
    finally:
        run(["fusermount3", "-u", mnt])

    # Step 6 on the unmounted upper.
    ignored = sorted(set(ignored))
    deleted_ignored, dropped_same, touched = [], [], []
    now = time.time()
    if o.mode == "rechain":
        for p in ignored:
            os.unlink(os.path.join(o.upper, p))
            deleted_ignored.append(p)
        lowers_new = o.new_lowers.split(":")
        for p in upper_files(o.upper):
            q = lower_of(lowers_new, p)
            if q is not None and same_file(os.path.join(o.upper, p), q):
                os.unlink(os.path.join(o.upper, p))
                dropped_same.append(p)
    skip = set(ignored)
    for p in upper_files(o.upper):
        if p in skip:
            continue
        os.utime(os.path.join(o.upper, p), (now, now), follow_symlinks=False)
        touched.append(p)
    report.update(head_before=head, head=m, base=o.new_base, T_tree=t_tree, written=written, deleted=deleted,
                  skipped_gitlinks=skipped, deleted_ignored=deleted_ignored, dropped_same_as_new_lower=dropped_same,
                  touched=touched, seconds=round(time.monotonic() - t0, 3))
    shutil.rmtree(o.scratch, ignore_errors=True)
    print(json.dumps(report, indent=1))


if __name__ == "__main__":
    main()

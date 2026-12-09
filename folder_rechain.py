#!/usr/bin/env python3
"""Service side of a folder's rechain and of its materialized base (design/one-folder.md D1, S2).

Run by `build-snapshotter folder-job` as the service user, in a job unit of the service's user
manager (a normal mount namespace: fusermount3 works there), while the folder's own mount is
STOPPED. Derived from the feasibility experiment's rechain_merge.py (slices/onefolder-experiment).

rechain, following the published line from the old base O to the new base N (D1 as corrected
by the owner, 2026-12-08: the agent's commits stay in history, its uncommitted changes keep their
staged/unstaged shape). With H = the agent's HEAD:
1. the caller appends the new lower (--new-lowers is the new chain, top first);
2. in a private read-only view (lowerdir = upper:old lowers), with a temporary index: I = commit of
   the agent's index, W = commit of its working tree (index + add -A), both with parent H; the
   working tree is not touched;
3. M = merge of H and N (merge base O), committed with parents (H, N) and the merged tree;
   T = three-way merge (base H's tree, ours M, theirs W); I' = the same merge of I;
   conflicts stay as conflict markers and are listed;
4. the plan (M, T, I', the paths where T differs from W, the new objects) is written durably;
5. through a private writable mount of the new chain over the upper: write those paths, set the
   index to I' and HEAD to M (detached);
6. on the unmounted upper: delete the ignored files under the project's declared build and cache
   directories (--build-dirs, the fork's trash_exclude prefixes) and `.ninja_log`/`.ninja_deps` at
   the root of each, delete every file byte-identical to the file the new lower chain has at that
   path, set mtime = now on the remaining non-ignored files. Every other file, ignored or not, is
   kept: ignored files outside the build directories are the agent's work (A5: `.env`, notes); no
   build directories declared = no ignored file deleted. The deleted files and their bytes are
   reported (deleted_build_outputs, deleted_build_bytes) and shown by `folder ls`/`status`.
Steps 5-6 are idempotent: a killed job is finished by running it again on the same plan
(--plan present); before the plan exists nothing in the upper has changed.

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
    """Files (not directories, not whiteouts) of the raw upper outside the root .git (the engine's
    `gitdir:` file naming the folder's repository, or a directory)."""
    out = []
    for root, dirs, files in os.walk(upper):
        if root == upper and ".git" in dirs:
            dirs.remove(".git")
        for fn in files:
            if fn == ".git":
                continue  # the root's and the submodules' `gitdir:` files (engine state)
            p = os.path.join(root, fn)
            if is_whiteout(os.lstat(p)) or fn.startswith(".wh."):
                continue
            out.append(os.path.relpath(p, upper))
    return sorted(out)


def build_outputs(upper, ignored, build_dirs):
    """The files step 6 deletes: the IGNORED files under one of BUILD_DIRS (colon list of
    tree-relative directories), plus `.ninja_log` and `.ninja_deps` at the root of each (present
    in the upper, ignored or not). Nothing when no directory is declared."""
    dirs = [d for d in build_dirs.split(":") if d]
    out = [q for q in ignored if any(q.startswith(d + "/") for d in dirs)]
    for d in dirs:
        for n in (".ninja_log", ".ninja_deps"):
            q = d + "/" + n
            if os.path.isfile(os.path.join(upper, q)) and not os.path.islink(os.path.join(upper, q)):
                out.append(q)
    return sorted(set(out))


def kill_point(o, point):
    """Test builds only: Go passes --kill-at from BUILD_SNAPSHOTTER_TEST_KILL_AT (journal-points,
    family folder-rechain); the job dies here as a SIGKILL would end it."""
    if o.kill_at == point:
        os.kill(os.getpid(), 9)


def unmount_quietly(path):
    subprocess.run(["fusermount3", "-u", "-z", path], capture_output=True)


def merge(g, base, ours, theirs):
    """git merge-tree --write-tree: (tree, conflicted paths). Conflicts stay as markers in the tree."""
    mt = g("merge-tree", "--write-tree", "--name-only", "--merge-base=" + base, ours, theirs, check=False)
    if mt.returncode not in (0, 1):
        sys.stderr.write("folder_rechain: merge-tree %s %s %s failed rc=%d\n%s\n" % (base, ours, theirs, mt.returncode, mt.stderr.decode(errors="replace")))
        sys.exit(2)
    out = mt.stdout.decode().split("\n")
    conflicts, i = [], 1
    while i < len(out) and out[i]:
        conflicts.append(out[i])
        i += 1
    return out[0].strip(), sorted(set(conflicts))


def plan(o, alternates, base_env, safe, plan_dir):
    """Steps 1-4 in a private read-only view of the old chain; the result is the durable PLAN_DIR
    (plan.json + the new objects), written whole or not at all (rename)."""
    view = os.path.join(o.scratch, "view")
    tmp = plan_dir + ".tmp"
    shutil.rmtree(tmp, ignore_errors=True)
    objs = os.path.join(tmp, "objects")
    os.makedirs(view)
    os.makedirs(os.path.join(objs, "info"))
    run([o.fov, "-o", "lowerdir=%s:%s" % (o.upper, o.old_lowers), view])
    try:
        env = dict(base_env, GIT_DIR=o.git_dir, GIT_WORK_TREE=view, GIT_OBJECT_DIRECTORY=objs,
                   GIT_ALTERNATE_OBJECT_DIRECTORIES=":".join([os.path.join(o.git_dir, "objects")] + alternates))
        g = lambda *args, **kw: run(safe + list(args), env=env, **kw)
        head = g("rev-parse", "--verify", "HEAD^{commit}").stdout.decode().strip()
        head_tree = g("rev-parse", "HEAD^{tree}").stdout.decode().strip()
        p = {"mode": o.mode, "head_before": head, "base": o.new_base}
        if o.mode == "rechain":
            # I: the agent's index; W: its working tree (index + add -A). Both on top of HEAD.
            idx = os.path.join(o.scratch, "index")
            src = os.path.join(o.git_dir, "index")
            if os.path.exists(src):
                shutil.copyfile(src, idx)
            ienv = dict(env, GIT_INDEX_FILE=idx)
            if not os.path.exists(src):
                run(safe + ["read-tree", "HEAD"], env=ienv)
            i_tree = run(safe + ["write-tree"], env=ienv).stdout.decode().strip()
            run(safe + ["add", "-A"], env=ienv)
            w_tree = run(safe + ["write-tree"], env=ienv).stdout.decode().strip()
            i = g("commit-tree", i_tree, "-p", head, "-m", "folder rechain: index").stdout.decode().strip()
            w = g("commit-tree", w_tree, "-p", head, "-m", "folder rechain: working tree").stdout.decode().strip()
            # M: the agent's HEAD merged with the new base (merge base: the old base).
            m_tree, head_conflicts = merge(g, o.old_base, head, o.new_base)
            m = g("commit-tree", m_tree, "-p", head, "-p", o.new_base,
                  "-m", "folder rechain onto %s" % o.new_base).stdout.decode().strip()
            # T: the working tree carried onto M; I': the index carried onto M (same staged and
            # unstaged shape as before).
            t_tree, conflicts = merge(g, head_tree, m, w)
            ip_tree, _ = merge(g, head_tree, m, i)
            p.update(I=i, I_tree=i_tree, W=w, W_tree=w_tree, M_tree=m_tree, head_conflicts=head_conflicts,
                     conflicts=sorted(set(conflicts + head_conflicts)))
        else:
            w_tree = head_tree
            m = o.new_base
            t_tree = ip_tree = g("rev-parse", o.new_base + "^{tree}").stdout.decode().strip()
            p["conflicts"] = []
        diff = g("diff-tree", "-r", "-z", "--no-renames", w_tree, t_tree).stdout.decode().split("\0")
        entries = []
        for k in range(0, len(diff) - 1, 2):
            omode, nmode, _, nsha, st = diff[k].lstrip(":").split(" ")
            entries.append({"path": diff[k + 1], "old_mode": omode, "mode": nmode, "blob": nsha, "status": st})
        gitlinks = [l.split("\t", 1)[1] for l in g("ls-tree", "-r", "-z", t_tree).stdout.decode().split("\0")
                    if l.startswith("160000 ")]
        p.update(head=m, T_tree=t_tree, index_tree=ip_tree, entries=entries, gitlinks=gitlinks)
    finally:
        run(["fusermount3", "-u", view])
    with open(os.path.join(tmp, "plan.json"), "w") as f:
        json.dump(p, f)
        f.flush()
        os.fsync(f.fileno())
    os.rename(tmp, plan_dir)
    return p


def apply(o, p, alternates, base_env, safe, plan_dir):
    """Steps 5-6 from the plan; idempotent, so a killed apply is finished by running it again."""
    mnt = os.path.join(o.scratch, "mnt")
    objs = os.path.join(plan_dir, "objects")
    os.makedirs(mnt, exist_ok=True)
    # The workdir is emptied first: the fork at 0b11d53a8dab left removed directories in it as
    # work/N and restarted N at every mount (design D4; experiment repro_workdir_leak.sh).
    for e in os.listdir(o.work):
        q = os.path.join(o.work, e)
        shutil.rmtree(q) if os.path.isdir(q) and not os.path.islink(q) else os.unlink(q)
    run([o.fov, "-o", "lowerdir=%s,upperdir=%s,workdir=%s" % (o.new_lowers, o.upper, o.work), mnt])
    try:
        env = dict(base_env, GIT_DIR=o.git_dir, GIT_WORK_TREE=mnt,
                   GIT_ALTERNATE_OBJECT_DIRECTORIES=":".join([objs] + alternates))
        g = lambda *args, **kw: run(safe + list(args), env=env, **kw)
        written, deleted, skipped = [], [], []
        for n, e in enumerate(p["entries"]):
            path = e["path"]
            if "160000" in (e["old_mode"], e["mode"]):
                skipped.append(path)  # a submodule's checkout comes from the lower
                continue
            dst = os.path.join(mnt, path)
            if os.path.lexists(dst):
                if os.path.isdir(dst) and not os.path.islink(dst):
                    shutil.rmtree(dst)
                else:
                    os.unlink(dst)
            if e["status"] == "D":
                deleted.append(path)
            else:
                data = g("cat-file", "blob", e["blob"]).stdout
                os.makedirs(os.path.dirname(dst) or mnt, exist_ok=True)
                if e["mode"] == "120000":
                    os.symlink(data.decode(), dst)
                else:
                    with open(dst, "wb") as f:
                        f.write(data)
                    os.chmod(dst, 0o755 if e["mode"] == "100755" else 0o644)
                written.append(path)
            if n == len(p["entries"]) // 2:
                kill_point(o, "folder-applying")
        # The new commits and blobs into the folder's own repository (the agent's git needs them).
        dest = os.path.join(o.git_dir, "objects")
        for srcdir in [objs] + ([o.extra_objects] if o.extra_objects else []):
            for root, _, files in os.walk(srcdir):
                rel = os.path.relpath(root, srcdir)
                if rel == "info" or rel.startswith("info/") or "incoming-" in rel:
                    continue
                os.makedirs(os.path.join(dest, rel), exist_ok=True)
                for fn in files:
                    d = os.path.join(dest, rel, fn)
                    if not os.path.exists(d):
                        shutil.copyfile(os.path.join(root, fn), d + ".tmp")
                        os.rename(d + ".tmp", d)
        env["GIT_ALTERNATE_OBJECT_DIRECTORIES"] = ":".join(alternates)
        g("update-ref", "--no-deref", "-m", "folder %s onto %s" % (o.mode, o.new_base), "HEAD", p["head"])
        g("read-tree", p["index_tree"])
        # Ignored files of the upper (step 6), decided by the merged tree's rules, per repository:
        # a path inside a submodule follows the submodule's own rules.
        ignored, groups = [], {}
        for q in upper_files(o.upper):
            owner = ""
            for gl in p["gitlinks"]:
                if q.startswith(gl + "/") and len(gl) > len(owner):
                    owner = gl
            groups.setdefault(owner, []).append(q)
        for owner, paths in groups.items():
            # A submodule's repository is the folder repository's modules/<path>, named directly.
            mod = os.path.join(o.git_dir, "modules", owner)
            if owner and not os.path.isdir(mod):
                continue
            cenv = env if not owner else dict(base_env, GIT_DIR=mod, GIT_WORK_TREE=os.path.join(mnt, owner))
            cmd = safe + ["check-ignore", "--stdin", "-z"]
            rels = [q[len(owner) + 1:] if owner else q for q in paths]
            ci = run(cmd, env=cenv, inp="\0".join(rels).encode() + b"\0", check=False)
            if ci.returncode not in (0, 1):
                sys.stderr.write("folder_rechain: check-ignore in %r failed rc=%d\n%s\n" % (owner, ci.returncode, ci.stderr.decode(errors="replace")))
                sys.exit(2)
            ignored += [(owner + "/" + r) if owner else r for r in ci.stdout.decode().split("\0") if r]
    finally:
        run(["fusermount3", "-u", mnt])
    kill_point(o, "folder-written")
    # Step 6 on the unmounted upper.
    ignored = sorted(set(ignored))
    deleted_build, deleted_bytes, dropped_same, touched = [], 0, [], []
    now = time.time()
    if o.mode == "rechain":
        for q in build_outputs(o.upper, ignored, o.build_dirs):
            deleted_bytes += os.lstat(os.path.join(o.upper, q)).st_size
            os.unlink(os.path.join(o.upper, q))
            deleted_build.append(q)
        lowers_new = o.new_lowers.split(":")
        for q in upper_files(o.upper):
            low = lower_of(lowers_new, q)
            if low is not None and same_file(os.path.join(o.upper, q), low):
                os.unlink(os.path.join(o.upper, q))
                dropped_same.append(q)
    skip = set(ignored)
    for q in upper_files(o.upper):
        if q in skip:
            continue
        os.utime(os.path.join(o.upper, q), (now, now), follow_symlinks=False)
        touched.append(q)
    kill_point(o, "folder-applied")
    return dict(written=written, deleted=deleted, skipped_gitlinks=skipped, deleted_build_outputs=deleted_build,
                deleted_build_bytes=deleted_bytes,
                dropped_same_as_new_lower=dropped_same, touched=touched)


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--mode", choices=("rechain", "materialize"), required=True)
    a.add_argument("--upper", required=True)
    a.add_argument("--work", required=True)
    a.add_argument("--old-lowers", required=True, help="colon list, top first")
    a.add_argument("--new-lowers", required=True, help="colon list, top first")
    a.add_argument("--store", required=True, help="the canonical repository's objects directory")
    a.add_argument("--extra-objects", default="", help="objects directory of commits the client sent (off-line base)")
    a.add_argument("--old-base", default="", help="rechain: the folder's base before it (M's merge base)")
    a.add_argument("--new-base", required=True)
    a.add_argument("--scratch", required=True, help="private mountpoints; emptied at start")
    a.add_argument("--plan", required=True, help="the durable plan directory: present = steps 1-4 done")
    a.add_argument("--fov", required=True)
    a.add_argument("--git-dir", required=True, help="the folder's own repository (engine-owned; its config was "
                   "rewritten from the engine's template just before this run)")
    a.add_argument("--hooks-dir", required=True, help="the engine's empty hooks directory")
    a.add_argument("--build-dirs", default="", help="colon list of the project's build and cache directories "
                   "inside the tree (folder.build_dirs); only ignored files under them are deleted")
    a.add_argument("--kill-at", default="")
    o = a.parse_args()
    if o.mode == "rechain" and not o.old_base:
        a.error("--old-base is required for a rechain")
    t0 = time.monotonic()
    # A killed earlier run may have left its private mounts.
    for name in ("view", "mnt"):
        unmount_quietly(os.path.join(o.scratch, name))
    shutil.rmtree(o.scratch, ignore_errors=True)
    os.makedirs(o.scratch)
    alternates = [o.store] + ([o.extra_objects] if o.extra_objects else [])
    base_env = dict(os.environ, GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL="/dev/null", GIT_CONFIG_SYSTEM="/dev/null",
                    GIT_AUTHOR_NAME="overlayfs-pipeline", GIT_AUTHOR_EMAIL="overlayfs-pipeline@localhost",
                    GIT_COMMITTER_NAME="overlayfs-pipeline", GIT_COMMITTER_EMAIL="overlayfs-pipeline@localhost")
    # Engine-side git never runs the folder's hooks or fsmonitor (design S1, D3): the repository is
    # named directly (--git-dir), never found through the folder's `.git` file.
    safe = ["git", "-c", "core.hooksPath=" + o.hooks_dir, "-c", "core.fsmonitor=false", "-c", "safe.directory=*"]
    resumed = os.path.exists(os.path.join(o.plan, "plan.json"))
    if resumed:
        with open(os.path.join(o.plan, "plan.json")) as f:
            p = json.load(f)
    else:
        p = plan(o, alternates, base_env, safe, o.plan)
    kill_point(o, "folder-planned")
    report = dict(p, resumed=resumed)
    report.pop("entries")
    report.update(apply(o, p, alternates, base_env, safe, o.plan))
    report["seconds"] = round(time.monotonic() - t0, 3)
    shutil.rmtree(o.scratch, ignore_errors=True)
    print(json.dumps(report, indent=1))


if __name__ == "__main__":
    main()

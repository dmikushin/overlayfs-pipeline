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
   paths (--build-dirs, the fork's trash_exclude prefixes; the build tool's own state there, e.g. its
   log of what it built, is one of them when the project ignores it), delete every file byte-identical to the file the new lower chain has at that
   path, set mtime = now on the remaining non-ignored files. Every other file, ignored or not, is
   kept: ignored files outside the build directories, and those matching --ignored-work, are the
   agent's work (A5: `.env`, notes); no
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
import fnmatch
import json
import os
import shutil
import stat
import subprocess
import sys
import time

import folder_safepath as safepath


def run(cmd, env=None, cwd=None, inp=None, check=True):
    p = subprocess.run(cmd, env=env, cwd=cwd, input=inp, capture_output=True)
    if check and p.returncode != 0:
        sys.stderr.write("folder_rechain: %s failed rc=%d\n%s\n" % (cmd, p.returncode, p.stderr.decode(errors="replace")))
        sys.exit(2)
    return p


def is_whiteout(st_):
    return stat.S_ISCHR(st_.st_mode) and st_.st_rdev == 0


def upper_files(upper):
    """Files (not directories, not whiteouts) of the raw upper outside every `.git` directory (the
    root's is the engine's; a nested repository under a build directory is hidden from the engine's
    walks, ruling F10, and one anywhere else was refused by gitfile_mask before this runs)."""
    out = []
    for root, dirs, files in os.walk(upper):
        if ".git" in dirs:
            dirs.remove(".git")
        for fn in files:
            if fn == ".git":
                continue  # the root's and the submodules' `gitdir:` files (engine state)
            p = os.path.join(root, fn)
            if is_whiteout(os.lstat(p)) or fn.startswith(".wh."):
                continue
            out.append(os.path.relpath(p, upper))
    return sorted(out)


def ignored_upper(o, env, base_env, safe, gitlinks, tree):
    """The files of the raw upper that git ignores in TREE (a mount showing the upper), decided per
    repository: a path inside a submodule follows the submodule's own rules."""
    ignored, groups = [], {}
    for q in upper_files(o.upper):
        owner = ""
        for gl in gitlinks:
            if q.startswith(gl + "/") and len(gl) > len(owner):
                owner = gl
        groups.setdefault(owner, []).append(q)
    for owner, paths in groups.items():
        # A submodule's repository is the folder repository's modules/<path>, named directly.
        mod = os.path.join(o.git_dir, "modules", owner)
        if owner and not os.path.isdir(mod):
            continue
        cenv = env if not owner else dict(base_env, GIT_DIR=mod, GIT_WORK_TREE=os.path.join(tree, owner))
        cmd = safe + ["check-ignore", "--stdin", "-z"]
        rels = [q[len(owner) + 1:] if owner else q for q in paths]
        ci = run(cmd, env=cenv, inp="\0".join(rels).encode() + b"\0", check=False)
        if ci.returncode not in (0, 1):
            sys.stderr.write("folder_rechain: check-ignore in %r failed rc=%d\n%s\n" % (owner, ci.returncode, ci.stderr.decode(errors="replace")))
            sys.exit(2)
        ignored += [(owner + "/" + r) if owner else r for r in ci.stdout.decode().split("\0") if r]
    return sorted(set(ignored))


def masked_lowers(o, lowers):
    """lowerdir of a read-only view of the folder (upper over LOWERS) in which every `<sub>/.git`
    of the upper resolves inside the git view (folder_safepath.gitfile_mask); raises Refused for
    one that names no submodule of the folder."""
    mask = safepath.gitfile_mask(o.upper, o.git_dir, o.scratch, o.build_dirs)
    return ":".join(([mask] if mask else []) + [o.upper, lowers])


def index_and_tree(o, env, safe):
    """(I, W): the tree of the folder's index, and of its working tree (the index plus `add -A`:
    tracked changes and untracked files, ignored ones left out), through a copy of the index."""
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
    return i_tree, w_tree


def _oid(v):
    v = v.strip()
    return v if len(v) in (40, 64) and all(c in "0123456789abcdef" for c in v) else ""


def view_ref(git_dir, name):
    """The oid the ref NAME (HEAD, refs/...) of the git view names, read from its files (loose, then
    packed-refs), "" when it does not resolve. No git: git skips a ref whose object is missing."""
    for _ in range(5):
        try:
            with open(os.path.join(git_dir, name)) as f:
                v = f.read().strip()
        except (FileNotFoundError, NotADirectoryError, IsADirectoryError):
            break
        if v.startswith("ref: "):
            name = v[5:]
            continue
        return _oid(v)
    try:
        with open(os.path.join(git_dir, "packed-refs")) as f:
            for l in f:
                parts = l.split()
                if len(parts) == 2 and parts[1] == name:
                    return _oid(parts[0])
    except FileNotFoundError:
        pass
    return ""


def view_refs(git_dir, prefixes):
    """{refname: oid} of the git view's refs below PREFIXES (loose files and packed-refs)."""
    refs = {}
    try:
        with open(os.path.join(git_dir, "packed-refs")) as f:
            for l in f:
                parts = l.split()
                if len(parts) == 2 and _oid(parts[0]) and parts[1].startswith(tuple(p + "/" for p in prefixes)):
                    refs[parts[1]] = parts[0]
    except FileNotFoundError:
        pass
    for p in prefixes:
        for root, _, files in os.walk(os.path.join(git_dir, p)):
            for fn in files:
                full = os.path.join(root, fn)
                oid = view_ref(git_dir, os.path.relpath(full, git_dir))
                if oid:
                    refs[os.path.relpath(full, git_dir)] = oid
    return refs


def view_reflog(git_dir, name):
    """The new-value oids of the reflog of NAME (logs/<name>) of the git view, oldest first."""
    try:
        with open(os.path.join(git_dir, "logs", name)) as f:
            return [x for x in (_oid(l.split(" ", 2)[1]) for l in f if len(l.split(" ", 2)) > 2) if x]
    except FileNotFoundError:
        return []


def missing_objects(safe, env, oids):
    """The OIDS the repositories of ENV (its object directory and alternates) do not have."""
    oids = [x for x in dict.fromkeys(oids) if x]
    if not oids:
        return []
    p = run(safe + ["cat-file", "--batch-check"], env=env, inp=("\n".join(oids) + "\n").encode(), check=False)
    return [l.split()[0] for l in p.stdout.decode().split("\n") if l.endswith(" missing")]


def missing_reachable(safe, env, tips, published):
    """The objects TIPS reach (the published line left out) that ENV's repositories do not have."""
    if missing_objects(safe, env, tips):
        return missing_objects(safe, env, tips)
    p = run(safe + ["rev-list", "--objects", "--missing=print", "--stdin"], env=env,
            inp=("\n".join(list(dict.fromkeys(t for t in tips if t)) + (["^" + published] if published else [])) + "\n").encode(), check=False)
    if p.returncode != 0:
        return ["(rev-list: %s)" % p.stderr.decode(errors="replace").strip()[-200:]]
    return [l[1:] for l in p.stdout.decode().split("\n") if l.startswith("?")]


def recover_index_blobs(safe, env, view, index_file):
    """Ruling F8: the blobs of the index (INDEX_FILE) the service does not have, recovered from the
    folder's tree where the file the view shows (read without following a link: folder_safepath) still
    hashes to the index's blob; written into ENV's object directory. Returns the paths still missing."""
    ienv = dict(env, GIT_INDEX_FILE=index_file) if index_file else env
    need = {}
    for l in run(safe + ["ls-files", "-s", "-z"], env=ienv).stdout.decode(errors="surrogateescape").split("\0"):
        if "\t" in l:
            meta, path = l.split("\t", 1)
            mode, oid = meta.split()[:2]
            if mode != "160000":
                need.setdefault(oid, (mode, path))
    still = []
    for oid in missing_objects(safe, env, list(need)):
        mode, path = need[oid]
        data = None
        if mode == "120000":
            st_ = safepath.lstat(view, path)
            if st_ is not None and stat.S_ISLNK(st_.st_mode):
                fd, name = safepath.open_parent(view, path)
                try:
                    data = os.fsencode(os.readlink(name, dir_fd=fd))
                finally:
                    os.close(fd)
        else:
            data = safepath.read_file(view, path)
        if data is not None:
            got = run(safe + ["hash-object", "-w", "--no-filters", "--stdin"], env=env, inp=data).stdout.decode().strip()
            if got == oid:
                continue
        still.append(path)
    return still


def waiting_reason(what):
    return ("%s: not in the service's repositories (the shadow repository, the canonical objects); the engine does "
            "not read the client's object store, so the folder waits for its next request, whose pack delivers them "
            "(ruling F8)" % what)


SHADOW_SUBJECT = "overlayfs-pipeline folder shadow"


def shadow_git(o, base_env, safe):
    """git on the folder's private shadow repository (objects of its own, the canonical ones
    through its alternates)."""
    env = dict(base_env, GIT_DIR=o.shadow_repo)
    env.pop("GIT_WORK_TREE", None)
    return lambda *args, **kw: run(safe + list(args), env=env, **kw)


def read_shadow(o, base_env, safe):
    """The shadow commit of --shadow-ref: its recorded state. Exit 3 (with the reason on stderr)
    when it is missing or unreadable."""
    commit, rec = shadow_record(o, base_env, safe)
    if commit is None:
        sys.stderr.write("folder_rechain: %s\n" % rec)
        sys.exit(3)
    return rec


def shadow_record(o, base_env, safe):
    """(commit, record) of the folder's shadow ref, or (None, reason)."""
    if not os.path.isdir(o.shadow_repo):
        return None, "no shadow repository %s" % o.shadow_repo
    sg = shadow_git(o, base_env, safe)
    c = sg("rev-parse", "--verify", "-q", o.shadow_ref + "^{commit}", check=False)
    if c.returncode != 0:
        return None, "no shadow ref %s in %s" % (o.shadow_ref, o.shadow_repo)
    commit = c.stdout.decode().strip()
    body = sg("cat-file", "commit", commit, check=False)
    if body.returncode != 0:
        return None, "shadow %s unreadable: %s" % (commit, body.stderr.decode(errors="replace").strip())
    text = body.stdout.decode(errors="replace")
    try:
        rec = json.loads(text.split("\n\n", 1)[1].split("\n\n", 1)[1])
    except (IndexError, ValueError) as e:
        return None, "shadow %s: its record does not parse (%s)" % (commit, e)
    rec["w_tree"] = text.split("\n", 1)[0].split(" ", 1)[1]
    rec["commit"] = commit
    # Every object the state needs must be there (a pack lost or damaged makes it unreadable).
    chk = sg("rev-list", "--objects", "--missing=print", commit, "--", check=False)
    missing = [l for l in chk.stdout.decode().split("\n") if l.startswith("?")]
    if chk.returncode != 0 or missing:
        return None, "shadow %s unreadable: %s" % (commit, (", ".join(missing[:5]) or chk.stderr.decode(errors="replace").strip()))
    return commit, rec


def ensure_shadow_repo(o, base_env, safe):
    if os.path.isdir(o.shadow_repo):
        return
    tmp = o.shadow_repo + ".tmp"
    shutil.rmtree(tmp, ignore_errors=True)
    run(safe + ["init", "-q", "--bare", tmp], env=base_env)
    with open(os.path.join(tmp, "objects", "info", "alternates"), "w") as f:
        f.write(o.store + "\n")
    run(safe + ["config", "-f", os.path.join(tmp, "config"), "gc.auto", "0"], env=base_env)
    os.chmod(tmp, 0o700)
    os.rename(tmp, o.shadow_repo)


def build_path_of(rel, prefixes):
    return any(rel == b or rel.startswith(b + "/") for b in prefixes)


def build_outputs(ignored, build_dirs, ignored_work=""):
    """The files step 6 deletes: the IGNORED files under one of BUILD_DIRS (colon list of
    tree-relative paths, folder.build_dirs plus the cache volumes inside the tree: a directory covers
    everything below it, a file names itself; build_path_of), except those matching an
    IGNORED_WORK glob (A5: they are work even below a build directory). The engine names no build
    tool: what a project's tool keeps beside its outputs goes only if the project ignores it there.
    Nothing when no path is declared."""
    dirs = [d for d in build_dirs.split(":") if d]
    globs = [x for x in ignored_work.split(":") if x]
    out = [q for q in ignored if build_path_of(q, dirs)]
    return sorted(q for q in set(out) if not any(fnmatch.fnmatchcase(q, x) for x in globs))


def take_shadow(o, alternates, base_env, safe):
    """The folder's state as git objects in its private shadow repository, under --shadow-ref:
    a commit whose tree is the working tree W (tracked and untracked files, ignored ones left out),
    whose parents are HEAD, a commit of the index, and the tips of the folder's branches and tags,
    and whose message records HEAD, the index's tree, the refs, the exact permission bits that a
    tree cannot hold, and the time. Read through a private read-only view (lowerdir = upper:lowers);
    the folder's own mount is not touched. Also reports what the reaper needs (A5): clean (index
    and working tree equal HEAD) and the ignored files of the upper that count as work."""
    view = os.path.join(o.scratch, "view")
    objs = os.path.join(o.scratch, "objects")
    os.makedirs(view)
    os.makedirs(os.path.join(objs, "info"))
    ensure_shadow_repo(o, base_env, safe)
    shadow_objs = os.path.join(o.shadow_repo, "objects")
    env = dict(base_env, GIT_DIR=o.git_dir, GIT_WORK_TREE=view, GIT_OBJECT_DIRECTORY=objs,
               GIT_ALTERNATE_OBJECT_DIRECTORIES=":".join([os.path.join(o.git_dir, "objects"), shadow_objs] + alternates))
    # git walks the view where the kernel follows no symlink (folder_safepath.nosymfollow).
    safe_v = safepath.nosymfollow(view) + safe
    g = lambda *args, **kw: run(safe_v + list(args), env=env, **kw)
    run([o.fov, "-o", "lowerdir=%s" % masked_lowers(o, o.old_lowers), view])
    try:
        refs = view_refs(o.git_dir, ["refs/heads", "refs/tags"])
        gone = missing_reachable(safe_v, env, [view_ref(o.git_dir, "HEAD")] + list(refs.values()), o.published)
        if not gone:
            gone = ["index entries " + ", ".join(p[:3]) for p in [recover_index_blobs(safe_v, env, view, "")] if p]
        if gone:
            return {"mode": "shadow", "waiting": waiting_reason("objects of HEAD, the branches, tags or index (%s)" % ", ".join(gone[:3]))}
        head = g("rev-parse", "--verify", "HEAD^{commit}").stdout.decode().strip()
        head_tree = g("rev-parse", "HEAD^{tree}").stdout.decode().strip()
        i_tree, w_tree = index_and_tree(o, env, safe_v)
        gitlinks = [l.split("\t", 1)[1] for l in g("ls-tree", "-r", "-z", w_tree).stdout.decode().split("\0")
                    if l.startswith("160000 ")]
        ignored = ignored_upper(o, env, base_env, safe_v, gitlinks, view)
        build = [b for b in o.build_dirs.split(":") if b]
        globs = [x for x in o.ignored_work.split(":") if x]
        work = [q for q in ignored if any(fnmatch.fnmatchcase(q, x) for x in globs) or not build_path_of(q, build)]
        # A5: an ignored file outside the build directories is work, so the shadow keeps it too
        # (a file inside a submodule belongs to the submodule's repository and is not stored).
        unstored = [q for q in work if any(q.startswith(gl + "/") for gl in gitlinks)]
        stored = [q for q in work if q not in unstored]
        s_tree = w_tree
        if stored:
            ienv = dict(env, GIT_INDEX_FILE=os.path.join(o.scratch, "index"))
            run(safe_v + ["add", "-f", "--pathspec-from-file=-", "--pathspec-file-nul"], env=ienv,
                inp="\0".join(stored).encode() + b"\0")
            s_tree = run(safe + ["write-tree"], env=ienv).stdout.decode().strip()
        modes = {}
        for l in [l for l in g("ls-tree", "-r", "-z", s_tree).stdout.decode().split("\0") if l]:
            meta, path = l.split("\t", 1)
            mode = meta.split(" ")[0]
            if mode not in ("100644", "100755"):
                continue
            st_ = safepath.lstat(view, path)  # no link followed on the way (Refused names it)
            if st_ is None:
                continue
            perm = stat.S_IMODE(st_.st_mode)
            if perm != (0o755 if mode == "100755" else 0o644):
                modes[path] = "%04o" % perm
    finally:
        run(["fusermount3", "-u", view])
    refs = {}
    for l in g("for-each-ref", "--format=%(refname) %(objectname)", "refs/heads", "refs/tags").stdout.decode().split("\n"):
        if l:
            name, oid = l.split(" ")
            refs[name] = oid
    report = {"mode": "shadow", "head": head, "head_tree": head_tree, "index_tree": i_tree, "w_tree": s_tree,
              "clean": i_tree == head_tree and w_tree == head_tree, "ignored_work": work, "ignored_work_not_stored": unstored,
              "ignored_build": len(ignored) - len(work), "modes": modes}
    prev, prec = shadow_record(o, base_env, safe)
    if prev and all(prec.get(k) == v for k, v in (("head", head), ("index_tree", i_tree), ("w_tree", s_tree), ("refs", refs), ("modes", modes))):
        report.update(commit=prev, unchanged=True, taken=prec["taken"])
        return report
    taken = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())
    rec = {"folder": o.folder, "base": o.new_base, "head": head, "index_tree": i_tree, "refs": refs, "modes": modes, "taken": taken}
    i = g("commit-tree", i_tree, "-p", head, "-m", "folder shadow: index").stdout.decode().strip()
    parents = [head, i] + sorted(set(refs.values()) - {head, i})
    argv = ["commit-tree", s_tree]
    for x in parents:
        argv += ["-p", x]
    commit = g(*argv, inp=(SHADOW_SUBJECT + " " + o.folder + "\n\n" + json.dumps(rec, sort_keys=True) + "\n").encode()).stdout.decode().strip()
    # Everything the commit reaches that neither the published line (canonical objects) nor the
    # previous shadow (its own pack) already holds, into one new pack of the shadow repository.
    revs = commit + "\n" + "".join("^%s\n" % x for x in (o.published, prev) if x)
    os.makedirs(os.path.join(shadow_objs, "pack"), exist_ok=True)
    # Packed as the shadow repository's own objects, leaving out those of its kept packs (the client's newest
    # delivery, keepClientPack): an object both hold would otherwise count twice against the cap.
    penv = dict(env, GIT_OBJECT_DIRECTORY=shadow_objs,
                GIT_ALTERNATE_OBJECT_DIRECTORIES=":".join([objs, os.path.join(o.git_dir, "objects")] + alternates))
    run(["git", "-c", "core.fsync=all", "-c", "core.fsyncMethod=fsync", "pack-objects", "--revs", "--honor-pack-keep", "-q",
         os.path.join(shadow_objs, "pack", "pack")], env=penv, inp=revs.encode())
    sg = shadow_git(o, base_env, safe)
    sg("-c", "core.fsync=all", "update-ref", "-m", "shadow " + taken, o.shadow_ref, commit, *([prev] if prev else []))
    report.update(commit=commit, unchanged=False, taken=taken)
    return report


class Waiting(Exception):
    """A job needs objects the service does not have (ruling F8): nothing was changed; the folder waits
    for its next request."""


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
    restore = o.mode == "restore"
    if not restore:
        run([o.fov, "-o", "lowerdir=%s" % masked_lowers(o, o.old_lowers), view])
    try:
        env = dict(base_env, GIT_DIR=o.git_dir, GIT_WORK_TREE=view, GIT_OBJECT_DIRECTORY=objs,
                   GIT_ALTERNATE_OBJECT_DIRECTORIES=":".join([os.path.join(o.git_dir, "objects")] + alternates))
        if not restore:
            safe = safepath.nosymfollow(view) + safe  # git walks the view; no link followed on it
        g = lambda *args, **kw: run(safe + list(args), env=env, **kw)
        if restore:
            # The lost folder's state as its shadow recorded it: HEAD, index and working tree.
            s = read_shadow(o, base_env, safe)
            o.old_base = o.old_base or s["base"]
            head, i_tree, w_tree = s["head"], s["index_tree"], s["w_tree"]
            head_tree = g("rev-parse", head + "^{tree}").stdout.decode().strip()
        else:
            gone = missing_reachable(safe, env, [view_ref(o.git_dir, "HEAD")], o.old_base or o.new_base)
            if not gone and o.mode == "rechain":
                gone = ["index entries " + ", ".join(q[:3]) for q in [recover_index_blobs(safe, env, view, "")] if q]
            if gone:
                raise Waiting(waiting_reason("objects of HEAD or the index (%s)" % ", ".join(gone[:3])))
            head = g("rev-parse", "--verify", "HEAD^{commit}").stdout.decode().strip()
            head_tree = g("rev-parse", "HEAD^{tree}").stdout.decode().strip()
        p = {"mode": o.mode, "head_before": head, "base": o.new_base}
        if restore:
            p.update(shadow=s["commit"], shadow_taken=s["taken"], modes=s["modes"])
        if o.mode in ("rechain", "restore"):
            if not restore:
                # I: the agent's index; W: its working tree (index + add -A). Both on top of HEAD.
                i_tree, w_tree = index_and_tree(o, env, safe)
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
        # What the mount shows before the apply: the working tree (rechain, materialize), or the
        # new base alone over the lost folder's empty upper (restore).
        shown = g("rev-parse", o.new_base + "^{tree}").stdout.decode().strip() if restore else w_tree
        diff = g("diff-tree", "-r", "-z", "--no-renames", shown, t_tree).stdout.decode().split("\0")
        entries = []
        for k in range(0, len(diff) - 1, 2):
            omode, nmode, _, nsha, st = diff[k].lstrip(":").split(" ")
            entries.append({"path": diff[k + 1], "old_mode": omode, "mode": nmode, "blob": nsha, "status": st})
        gitlinks = [l.split("\t", 1)[1] for l in g("ls-tree", "-r", "-z", t_tree).stdout.decode().split("\0")
                    if l.startswith("160000 ")]
        p.update(head=m, T_tree=t_tree, index_tree=ip_tree, entries=entries, gitlinks=gitlinks)
        # Ruling F1: a client symlink step 5 would have to pass is refused here, before the plan exists,
        # so the rechain rolls back and the folder stays as it was (apply checks again as it writes).
        safepath.check_puts(o.upper, [(e["path"], "120000" in (e["old_mode"], e["mode"])) for e in entries
                                      if "160000" not in (e["old_mode"], e["mode"])])
    finally:
        if not restore:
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
    # Step 5's files are written on the raw upper with the fork's whiteout and copy-up semantics, every
    # path component opened without following a symlink (ruling F1, folder_safepath): through the
    # mount, a symlink the client left in an ignored directory took the write outside the folder.
    env = dict(base_env, GIT_DIR=o.git_dir, GIT_ALTERNATE_OBJECT_DIRECTORIES=":".join([objs] + alternates))
    g = lambda *args, **kw: run(safe + list(args), env=env, **kw)
    lowers_new = o.new_lowers.split(":")
    written, deleted, skipped = [], [], []
    for n, e in enumerate(p["entries"]):
        path = e["path"]
        if "160000" in (e["old_mode"], e["mode"]):
            skipped.append(path)  # a submodule's checkout comes from the lower
            continue
        was_link = "120000" in (e["old_mode"], e["mode"])  # the plan's own link there (a rerun finds it written)
        if e["status"] == "D":
            safepath.put(o.upper, lowers_new, path, "absent", was_link=was_link)
            deleted.append(path)
        else:
            data = g("cat-file", "blob", e["blob"]).stdout
            if e["mode"] == "120000":
                safepath.put(o.upper, lowers_new, path, "symlink", data, was_link=was_link)
            else:
                safepath.put(o.upper, lowers_new, path, "file", data, 0o755 if e["mode"] == "100755" else 0o644,
                             was_link=was_link)
            written.append(path)
        if n == len(p["entries"]) // 2:
            kill_point(o, "folder-applying")
    # restore: the exact permission bits the shadow recorded (a tree keeps only 644/755).
    for path, mode in sorted(p.get("modes", {}).items()):
        safepath.chmod_shown(o.upper, lowers_new, path, int(mode, 8))
    run([o.fov, "-o", "lowerdir=%s,upperdir=%s,workdir=%s" % (o.new_lowers, o.upper, o.work), mnt])
    try:
        env["GIT_WORK_TREE"] = mnt
        safe = safepath.nosymfollow(mnt) + safe  # check-ignore reads .gitignore files on the mount
        g = lambda *args, **kw: run(safe + list(args), env=env, **kw)
        # The new commits and blobs into the folder's own repository (the agent's git needs them).
        dest = os.path.join(o.git_dir, "objects")
        for srcdir in [objs] + ([o.extra_objects] if o.extra_objects else []):
            for root, _, files in os.walk(srcdir):
                rel = os.path.relpath(root, srcdir)
                if rel == "info" or rel.startswith("info/") or "incoming-" in rel:
                    continue
                # The client can write its repository through the git mount: a symlink on the way is refused.
                dfd = safepath.open_dir(o.git_dir, os.path.normpath(os.path.join("objects", rel)),
                                        create=lambda pfd, name, _prefix: os.mkdir(name, dir_fd=pfd))
                try:
                    for fn in files:
                        if safepath.lstat_at(dfd, fn) is not None:
                            continue
                        with open(os.path.join(root, fn), "rb") as src:
                            t = os.open(fn + ".tmp", os.O_WRONLY | os.O_CREAT | os.O_TRUNC | os.O_NOFOLLOW | os.O_CLOEXEC,
                                        0o444, dir_fd=dfd)
                            with os.fdopen(t, "wb") as dst:
                                shutil.copyfileobj(src, dst)
                        os.rename(fn + ".tmp", fn, src_dir_fd=dfd, dst_dir_fd=dfd)
                finally:
                    os.close(dfd)
        env["GIT_ALTERNATE_OBJECT_DIRECTORIES"] = ":".join(alternates)
        g("update-ref", "--no-deref", "-m", "folder %s onto %s" % (o.mode, o.new_base), "HEAD", p["head"])
        g("read-tree", p["index_tree"])
        # Ignored files of the upper (step 6), decided by the merged tree's rules, per repository:
        # a path inside a submodule follows the submodule's own rules.
        ignored = ignored_upper(o, env, base_env, safe, p["gitlinks"], mnt) if o.mode != "restore" else []
    finally:
        run(["fusermount3", "-u", mnt])
    kill_point(o, "folder-written")
    # Step 6 on the unmounted upper.
    ignored = sorted(set(ignored))
    deleted_build, deleted_bytes, dropped_same, touched = [], 0, [], []
    now = time.time()
    if o.mode == "rechain":
        for q in build_outputs(ignored, o.build_dirs, o.ignored_work):
            deleted_bytes += safepath.lstat(o.upper, q).st_size
            safepath.remove(o.upper, q)
            deleted_build.append(q)
        # Ruling F2: the lower counts only where the merged view shows it, i.e. no opaque directory,
        # whiteout or non-directory of the upper on the way hides it.
        for q in upper_files(o.upper):
            low = safepath.lower_shown(o.upper, lowers_new, q)
            if low is not None and safepath.same_as_lower(o.upper, q, low):
                safepath.remove(o.upper, q)
                dropped_same.append(q)
    skip = set(ignored)
    for q in upper_files(o.upper):
        if q in skip:
            continue
        safepath.utime(o.upper, q, (now, now))
        touched.append(q)
    kill_point(o, "folder-applied")
    return dict(written=written, deleted=deleted, skipped_gitlinks=skipped, deleted_build_outputs=deleted_build,
                deleted_build_bytes=deleted_bytes,
                dropped_same_as_new_lower=dropped_same, touched=touched)


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--mode", choices=("rechain", "materialize", "shadow", "restore"), required=True)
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
    a.add_argument("--build-dirs", default="", help="colon list of the project's build paths inside the tree "
                   "(folder.build_dirs and the cache volumes inside it): a rechain deletes only ignored files there; "
                   "a shadow and the reaper count ignored files elsewhere as work")
    a.add_argument("--kill-at", default="")
    a.add_argument("--shadow-repo", default="", help="shadow, restore: the folder's private shadow repository")
    a.add_argument("--shadow-ref", default="", help="shadow, restore: refs/overlayfs-pipeline/shadow/<folder-id>")
    a.add_argument("--folder", default="", help="shadow: the folder's id")
    a.add_argument("--published", default="", help="shadow: the published tip (its objects are not copied)")
    a.add_argument("--ignored-work", default="", help="colon list of globs (tree-relative) of ignored files that are "
                   "work even under a build path: never deleted by a rechain, stored by a shadow")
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
    if o.mode == "shadow":
        try:
            report = take_shadow(o, alternates, base_env, safe)
        except safepath.Refused as e:
            sys.stderr.write("folder_rechain: %s; engine git follows no gitdir the client placed (ruling F3)\n" % e)
            sys.exit(2)
        report["seconds"] = round(time.monotonic() - t0, 3)
        shutil.rmtree(o.scratch, ignore_errors=True)
        print(json.dumps(report, indent=1))
        return
    resumed = os.path.exists(os.path.join(o.plan, "plan.json"))
    if resumed:
        with open(os.path.join(o.plan, "plan.json")) as f:
            p = json.load(f)
    else:
        try:
            p = plan(o, alternates, base_env, safe, o.plan)
        except Waiting as w:
            shutil.rmtree(o.plan + ".tmp", ignore_errors=True)
            shutil.rmtree(o.scratch, ignore_errors=True)
            print(json.dumps({"mode": o.mode, "waiting": str(w)}, indent=1))
            return
        except safepath.Refused as e:
            sys.stderr.write("folder_rechain: %s; a service-side write never follows a link the client placed (ruling F1)\n" % e)
            sys.exit(2)
    kill_point(o, "folder-planned")
    report = dict(p, resumed=resumed)
    report.pop("entries")
    try:
        report.update(apply(o, p, alternates, base_env, safe, o.plan))
    except safepath.Refused as e:
        sys.stderr.write("folder_rechain: %s; a service-side write never follows a link the client placed (ruling F1)\n" % e)
        sys.exit(2)
    report["seconds"] = round(time.monotonic() - t0, 3)
    shutil.rmtree(o.scratch, ignore_errors=True)
    print(json.dumps(report, indent=1))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Service side of `folder adopt` after the old upper is extracted (design/one-folder.md A6, C5, D1).

Run by `build-snapshotter folder-job` (op adopt, folder_adopt.go folderAdoptJob) as the service user in
the folder's job unit, before the folder is mounted for the first time. The folder's repository was just
built by the engine (buildFolderRepo: HEAD = G, the nearest snapshot ancestor of the old base B), the
client's objects are in it, the submodule commits in its modules/<path>. With the client's state
(state.json: HEAD, branch, branches, the index tree I, the working-tree commit W, the stash):

1. set the refs: branches, HEAD (attached to the branch when the worktree was), refs/stash with one reflog
   entry per stash entry (oldest first), every submodule's HEAD and index;
2. set the index to I (the staged changes stay staged, the unstaged ones unstaged);
3. in a private read-only view (lowerdir = upper:lowers) compute the working tree the view shows (I plus
   `add -A`); write into the upper, on the raw upper and never through a link the client placed
   (folder_safepath, ruling F1), every path where it differs from W: the old upper was written over B's
   tree, the folder's lowers show G's (a gitlink that differs refuses: its checkout comes from the lowers);
4. the rechain's step 6 (D1) on the unmounted upper: delete the ignored files under the build directories
   (the agent's build outputs: rebuilt once, at the project's build path), delete every file byte-identical
   to what the lowers show there, set mtime = now on the remaining non-ignored files (the old mtimes may be
   older than the warm objects in the lowers);
5. check: the view's working tree equals W and the index equals I; otherwise exit 2 (the adopt is undone).

Prints one JSON object; exit 2 on a failure.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tarfile
import time

import folder_safepath as safepath
from folder_rechain import build_outputs, ignored_upper, run, unmount_quietly, upper_files


def kill_point(o, point):
    """Test builds only: Go passes --kill-at from BUILD_SNAPSHOTTER_TEST_KILL_AT (journal-points, family
    folder-adopt); the job dies here as a SIGKILL would end it."""
    if o.kill_at == point:
        os.kill(os.getpid(), 9)


def read_state(path):
    with tarfile.open(path) as t:
        f = t.extractfile("state.json")
        if f is None:
            sys.stderr.write("folder_adopt: %s has no state.json\n" % path)
            sys.exit(2)
        return json.load(f)


def view_tree(o, env, safe, i_tree, view):
    """The tree of the working tree a read-only view of upper:lowers shows: I plus `add -A`, through a
    temporary index (tracked changes and untracked files, ignored ones left out). git walks the view
    where the kernel follows no symlink (folder_safepath.nosymfollow)."""
    safe = safepath.nosymfollow(view) + safe
    idx = os.path.join(o.scratch, "index")
    if os.path.exists(idx):
        os.unlink(idx)
    ienv = dict(env, GIT_INDEX_FILE=idx, GIT_WORK_TREE=view)
    run(safe + ["read-tree", i_tree], env=ienv)
    run(safe + ["add", "-A"], env=ienv)
    return run(safe + ["write-tree"], env=ienv).stdout.decode().strip()


def mount_view(o, view):
    """A read-only view of the folder (upper over its lowers) with the same `.git` mask as the other
    jobs (folder_safepath.gitfile_mask, rulings F3 and F10): every `<sub>/.git` resolves inside the
    folder's repository, one below a build directory is hidden, any other refuses the adopt. The
    upper's tar carries no `.git` (extractUpperTar drops them); the mask holds for what remains."""
    os.makedirs(view, exist_ok=True)
    try:
        mask = safepath.gitfile_mask(o.upper, o.git_dir, o.scratch, o.build_dirs)
    except safepath.Refused as e:
        sys.stderr.write("folder_adopt: %s; engine git follows no gitdir the client placed (ruling F3)\n" % e)
        sys.exit(2)
    run([o.fov, "-o", "lowerdir=%s" % ":".join(([mask] if mask else []) + [o.upper, o.lowers]), view])


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--upper", required=True)
    a.add_argument("--work", required=True)
    a.add_argument("--lowers", required=True, help="colon list, top first")
    a.add_argument("--git-dir", required=True, help="the folder's repository (built by this job)")
    a.add_argument("--hooks-dir", required=True)
    a.add_argument("--store", required=True, help="the canonical repository's objects directory")
    a.add_argument("--extra-objects", default="", help="the objects the client sent (sent.git)")
    a.add_argument("--state", required=True, help="the client's git state tar (state.json)")
    a.add_argument("--scratch", required=True)
    a.add_argument("--fov", required=True)
    a.add_argument("--build-dirs", default="")
    a.add_argument("--ignored-work", default="")
    a.add_argument("--extracted", default="0", help="members of the upper's tar the job extracted (reported)")
    a.add_argument("--kill-at", default="")
    o = a.parse_args()
    t0 = time.monotonic()
    view = os.path.join(o.scratch, "view")
    unmount_quietly(view)
    shutil.rmtree(o.scratch, ignore_errors=True)
    os.makedirs(o.scratch)
    s = read_state(o.state)
    alternates = [o.store] + ([o.extra_objects] if o.extra_objects else [])
    base_env = dict(os.environ, GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL="/dev/null", GIT_CONFIG_SYSTEM="/dev/null",
                    GIT_AUTHOR_NAME="overlayfs-pipeline", GIT_AUTHOR_EMAIL="overlayfs-pipeline@localhost",
                    GIT_COMMITTER_NAME="overlayfs-pipeline", GIT_COMMITTER_EMAIL="overlayfs-pipeline@localhost")
    base_env.pop("GIT_WORK_TREE", None)
    safe = ["git", "-c", "core.hooksPath=" + o.hooks_dir, "-c", "core.fsmonitor=false", "-c", "safe.directory=*"]
    env = dict(base_env, GIT_DIR=o.git_dir, GIT_ALTERNATE_OBJECT_DIRECTORIES=":".join(alternates))
    g = lambda *args, **kw: run(safe + list(args), env=env, **kw)

    # 1. refs
    for ref, oid in sorted((s.get("branches") or {}).items()):
        g("update-ref", "-m", "folder adopt", ref, oid)
    if s.get("branch"):
        g("update-ref", "-m", "folder adopt", s["branch"], s["head"])
        g("symbolic-ref", "HEAD", s["branch"])
    else:
        g("update-ref", "--no-deref", "-m", "folder adopt", "HEAD", s["head"])
    for e in s.get("stash") or []:
        g("update-ref", "--create-reflog", "-m", e["message"] or "folder adopt: stash", "refs/stash", e["oid"])
    subs = []
    for m in s.get("submodules") or []:
        mod = os.path.join(o.git_dir, "modules", m["path"])
        menv = dict(base_env, GIT_DIR=mod)
        run(safe + ["update-ref", "--no-deref", "-m", "folder adopt", "HEAD", m["head"]], env=menv)
        run(safe + ["read-tree", "HEAD"], env=menv)
        subs.append(m["path"])
    # 2. the index
    g("read-tree", s["index_tree"])

    # 3. the view against W
    mount_view(o, view)
    try:
        shown = view_tree(o, env, safe, s["index_tree"], view)
    finally:
        run(["fusermount3", "-u", view])
    diff = g("diff-tree", "-r", "-z", "--no-renames", shown, s["work_tree"]).stdout.decode().split("\0")
    entries = []
    for k in range(0, len(diff) - 1, 2):
        omode, nmode, _, nsha, st = diff[k].lstrip(":").split(" ")
        entries.append({"path": diff[k + 1], "old_mode": omode, "mode": nmode, "blob": nsha, "status": st})
    gl = [e["path"] for e in entries if "160000" in (e["old_mode"], e["mode"])]
    if gl:
        sys.stderr.write("folder_adopt: the submodule checkouts %s differ between the folder's lowers and the worktree's base %s "
                         "beyond what the worktree's upper holds; the folder cannot show them (its submodule checkouts come from "
                         "the lowers); nothing is adopted\n" % (gl, s["base"]))
        sys.exit(2)
    lowers = o.lowers.split(":")
    try:
        safepath.check_puts(o.upper, [(e["path"], "120000" in (e["old_mode"], e["mode"])) for e in entries])
        written, deleted = [], []
        for e in entries:
            was_link = "120000" in (e["old_mode"], e["mode"])
            if e["status"] == "D":
                safepath.put(o.upper, lowers, e["path"], "absent", was_link=was_link)
                deleted.append(e["path"])
                continue
            data = g("cat-file", "blob", e["blob"]).stdout
            if e["mode"] == "120000":
                safepath.put(o.upper, lowers, e["path"], "symlink", data, was_link=was_link)
            else:
                safepath.put(o.upper, lowers, e["path"], "file", data, 0o755 if e["mode"] == "100755" else 0o644,
                             was_link=was_link)
            written.append(e["path"])
    except safepath.Refused as ex:
        sys.stderr.write("folder_adopt: %s; a service-side write never follows a link the client placed (ruling F1)\n" % ex)
        sys.exit(2)
    kill_point(o, "folder-adopt-written")

    # 4. step 6 of the rechain (D1), on the unmounted upper; the ignore rules are the view's.
    gitlinks = [l.split("\t", 1)[1] for l in g("ls-tree", "-r", "-z", s["work_tree"]).stdout.decode().split("\0")
                if l.startswith("160000 ")]
    mount_view(o, view)
    try:
        ignored = ignored_upper(argparse.Namespace(upper=o.upper, git_dir=o.git_dir),
                                dict(env, GIT_WORK_TREE=view), base_env, safepath.nosymfollow(view) + safe, gitlinks, view)
    finally:
        run(["fusermount3", "-u", view])
    deleted_build, deleted_bytes, dropped_same, touched = [], 0, [], 0
    for q in build_outputs(ignored, o.build_dirs, o.ignored_work):
        deleted_bytes += safepath.lstat(o.upper, q).st_size
        safepath.remove(o.upper, q)
        deleted_build.append(q)
    # A build directory the agent created in the old worktree is opaque in its upper (the old lowers had
    # none); emptied of its outputs, it would still hide the warm outputs of the folder's lowers and turn
    # the one rebuild into a full one. An empty directory under the build directories goes, so the
    # lowers' outputs show and only what the adopted sources (mtime = now, below) change is rebuilt.
    build_dirs = [d for d in o.build_dirs.split(":") if d]
    opened = []
    for dirpath, _, _ in os.walk(o.upper, topdown=False):
        rel = os.path.relpath(dirpath, o.upper)
        if rel == "." or not any(rel == b or rel.startswith(b + "/") for b in build_dirs):
            continue
        fd = safepath.open_dir(o.upper, rel)
        try:
            names = os.listdir(fd)
        finally:
            os.close(fd)
        if set(names) <= {safepath.OPAQUE_SENTINEL}:
            safepath.remove(o.upper, rel)
            opened.append(rel)
    for q in upper_files(o.upper):
        low = safepath.lower_shown(o.upper, lowers, q)
        if low is not None and safepath.same_as_lower(o.upper, q, low):
            safepath.remove(o.upper, q)
            dropped_same.append(q)
    now = time.time()
    skip = set(ignored)
    for q in upper_files(o.upper):
        if q not in skip:
            safepath.utime(o.upper, q, (now, now))
            touched += 1
    kill_point(o, "folder-adopt-applied")

    # 5. the check
    mount_view(o, view)
    try:
        final = view_tree(o, env, safe, s["index_tree"], view)
    finally:
        run(["fusermount3", "-u", view])
    index = g("write-tree").stdout.decode().strip()
    head = g("rev-parse", "--verify", "HEAD^{commit}").stdout.decode().strip()
    if final != s["work_tree"] or index != s["index_tree"] or head != s["head"]:
        sys.stderr.write("folder_adopt: check failed: the folder shows working tree %s (the worktree's: %s), index %s (%s), "
                         "HEAD %s (%s); nothing is adopted\n" % (final, s["work_tree"], index, s["index_tree"], head, s["head"]))
        sys.exit(2)
    shutil.rmtree(o.scratch, ignore_errors=True)
    print(json.dumps({"mode": "adopt", "worktree": s.get("worktree"), "head": head, "branch": s.get("branch") or "",
                      "index_tree": index, "work_tree": final, "written": written, "deleted": deleted,
                      "deleted_build_outputs": deleted_build, "deleted_build_bytes": deleted_bytes,
                      "dropped_same_as_lower": dropped_same, "touched": touched, "build_dirs_opened": opened, "ignored_kept": sorted(set(ignored) - set(deleted_build)),
                      "stash": len(s.get("stash") or []), "submodules": subs, "extracted": int(o.extracted),
                      "seconds": round(time.monotonic() - t0, 3)}, indent=1))


if __name__ == "__main__":
    main()

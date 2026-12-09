#!/usr/bin/env python3
"""The git state of a folder that a tree cannot hold, for its shadow and its reaper (design/one-folder.md
A5; ruling F4 after the independent review of folder-all2).

Run by `build-snapshotter folder-job` (shadow) right after folder_rechain.py --mode shadow, as the service,
on the folder's GIT VIEW (--git-dir: the service-owned copy of the repository's state, folder_gitview.go;
never the repository the client writes) and a private read-only view of the folder's tree
(lowerdir = upper:lowers). The review measured three kinds of work the shadow's "clean" (index and working
tree equal HEAD) missed, each of which the old worktree reaper counts (worktree.py unfinished_work and
submodule_checkout_work): a stash entry, an edit hidden by skip-worktree, an edit inside a submodule.

Work (any one keeps the folder from the reaper), as the old reaper counts it:
- a stash entry (refs/stash and its reflog);
- an edit hidden by assume-unchanged or skip-worktree (the file differs from its index entry);
- an operation in progress (merge, rebase, cherry-pick, revert, bisect, sequencer);
- a note (refs/notes/*);
- a commit that HEAD, a branch, a tag or HEAD's reflog reaches and the published line does not (the shadow
  repository is removed with the folder, so only the published line is durable);
- per checked-out submodule (recursively): a repository missing, a HEAD other than the recorded gitlink,
  a changed or untracked file, a stash, a note.

Stored in the shadow repository, under refs/overlayfs-pipeline/gitstate/<folder>: a commit whose tree holds
the hidden edits (path -> the file's content) and whose parents are every stash entry, every commit of
HEAD's reflog, the notes refs' tips and each submodule's HEAD and working tree (a commit of the tree its
`add -A` gives, parent its HEAD); its message records which parent is what. Objects go into one new pack
(those of the published line and of the previous state left out).

Prints one JSON object: {"work": [reasons], "commit": oid or "", "unchanged": bool}; exit 2 on a failure.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys

import folder_safepath as safepath
from folder_rechain import missing_reachable, view_ref, view_refs, view_reflog, waiting_reason

BUSY = ("MERGE_HEAD", "rebase-merge", "rebase-apply", "CHERRY_PICK_HEAD", "REVERT_HEAD", "BISECT_LOG", "sequencer")


def run(cmd, env, inp=None, check=True, cwd="/"):
    p = subprocess.run(cmd, env=env, input=inp, capture_output=True, cwd=cwd)
    if check and p.returncode != 0:
        sys.stderr.write("folder_gitstate: %s failed rc=%d\n%s\n" % (cmd, p.returncode, p.stderr.decode(errors="replace")))
        sys.exit(2)
    return p


def out(p):
    return p.stdout.decode(errors="replace")


class Repo:
    """git on one repository of the view (GIT_DIR) with a work tree (a directory of the tree view)."""

    def __init__(self, o, gitdir, worktree, alternates, view=None):
        self.gitdir, self.worktree = gitdir, worktree
        self.env = dict(o.base_env, GIT_DIR=gitdir, GIT_WORK_TREE=worktree, GIT_OBJECT_DIRECTORY=o.objs,
                        GIT_ALTERNATE_OBJECT_DIRECTORIES=":".join(alternates))
        # A work tree inside the folder's VIEW: git runs where the kernel follows no symlink on the
        # view (folder_safepath.nosymfollow; ruling F1 for reads).
        self.safe = (safepath.nosymfollow(view) if view else []) + o.safe

    def git(self, *args, inp=None, check=True, env=None):
        return run(self.safe + list(args), dict(self.env, **(env or {})), inp=inp, check=check)

    def rev(self, spec):
        p = self.git("rev-parse", "--verify", "-q", spec, check=False)
        return out(p).strip() if p.returncode == 0 else ""

    def stash(self):
        """Every stash entry (the reflog of refs/stash; the ref alone when it has none)."""
        oids = out(self.git("reflog", "show", "--format=%H", "refs/stash", "--", check=False)).split()
        tip = self.rev("refs/stash")
        return list(dict.fromkeys(oids + ([tip] if tip else [])))

    def notes(self):
        return [l.split()[0] for l in out(self.git("for-each-ref", "--format=%(objectname)", "refs/notes")).split("\n") if l]

    def busy(self):
        return [n for n in BUSY if os.path.lexists(os.path.join(self.gitdir, n))]


def hidden_edits(r, view, base_path=""):
    """[(path, mode, content)] of index entries flagged assume-unchanged or skip-worktree whose file in
    the work tree differs from the index's blob. Each file is read from VIEW with every component
    opened without following a symlink (folder_safepath.read_file): a link the client put on the way
    (the review: `a -> <another folder>` under a skip-worktree a/b.txt) refuses the job, naming it."""
    stage = {}
    for l in out(r.git("ls-files", "-s", "-z")).split("\0"):
        if "\t" in l:
            meta, path = l.split("\t", 1)
            stage[path] = meta.split()
    found = []
    for e in out(r.git("ls-files", "-v", "-z")).split("\0"):
        if len(e) > 2 and (e[0].islower() or e[0] == "S"):
            path = e[2:]
            if path not in stage:
                continue
            data = safepath.read_file(view, os.path.join(base_path, path) if base_path else path)
            if data is None:
                continue
            blob = out(r.git("hash-object", "--no-filters", "--stdin", inp=data)).strip()
            if blob != stage[path][1]:
                found.append((os.path.join(base_path, path) if base_path else path, stage[path][0], data))
    return found


RECHAIN_SUBJECT = "folder rechain onto "


def patch_ids(r, commits):
    """{patch-id: commit} of COMMITS (non-merge commits; `git patch-id --verbatim`: whitespace changes the program, ruling F9 amendment N2)."""
    if not commits:
        return {}
    diff = r.git("diff-tree", "-p", "--no-renames", "--stdin", inp=("\n".join(commits) + "\n").encode(), check=False).stdout
    ids = out(r.git("patch-id", "--verbatim", inp=diff, check=False))
    return {l.split()[0]: l.split()[1] for l in ids.split("\n") if len(l.split()) == 2}


def landed(r, commit, published, published_tree, published_ids):
    """Ruling F9: COMMIT counts as landed when it is patch-equivalent to a commit of the published line
    (the train re-commits a candidate under a new id, overlay-land.sh prepare: commit-tree of the merge
    with the base as parent), or when its change against its first parent is already contained in the
    published tip (the train's own test: merge-tree --merge-base=<parent> <tip> <commit> gives the tip's
    tree; it also covers a rechain merge whose first parent landed)."""
    pid = patch_ids(r, [commit])
    if any(k in published_ids for k in pid):
        return True
    parent = r.rev(commit + "^1")
    if not parent or not published_tree:
        return False
    mt = r.git("merge-tree", "--write-tree", "--merge-base=" + parent, published, commit, check=False)
    return mt.returncode == 0 and out(mt).split("\n")[0].strip() == published_tree


def own_commits(r, tips, published):
    """The first commit TIPS reach that the published line does not and that is the folder's own work, or "".
    A rechain's merge (folder_rechain.py: subject "folder rechain onto <N>", parents H and N) whose tree is
    N's tree and whose H is not the folder's own adds nothing of the folder's: the engine recreates it.
    A commit that landed (patch-equivalent to a published commit, or its change already in the published
    tip: ruling F9) is not the folder's own work either."""
    if not tips:
        return ""
    p = r.git("rev-list", "--reverse", "--topo-order", "--format=%T %P%n%s", "--stdin",
              inp=("\n".join(tips + (["^" + published] if published else [])) + "\n").encode(), check=False)
    if p.returncode != 0:
        return "?"
    lines = out(p).split("\n")
    own = set()
    first = ""
    published_tree = r.rev(published + "^{tree}") if published else ""
    published_ids = None
    for k in range(0, len(lines) - 2, 3):
        oid = lines[k].split()[1]
        tree, *parents = lines[k + 1].split()
        subject = lines[k + 2]
        recreatable = (subject.startswith(RECHAIN_SUBJECT) and len(parents) == 2 and parents[0] not in own
                       and r.rev(parents[1] + "^{tree}") == tree)
        if recreatable:
            continue
        if published:
            if published_ids is None:
                # The published line's commits the folder's tips do not reach (back to their merge bases).
                side = out(r.git("rev-list", "--no-merges", "--stdin", inp=("\n".join([published] + ["^" + t for t in tips]) + "\n").encode(),
                                 check=False)).split()
                published_ids = patch_ids(r, side)
            if landed(r, oid, published, published_tree, published_ids):
                continue
        own.add(oid)
        first = first or oid
    return first


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--git-dir", required=True, help="the folder's git view (service-owned)")
    a.add_argument("--upper", required=True)
    a.add_argument("--lowers", required=True, help="colon list, top first")
    a.add_argument("--fov", required=True)
    a.add_argument("--store", required=True, help="the canonical repository's objects directory")
    a.add_argument("--extra-objects", default="")
    a.add_argument("--published", default="", help="the published tip: what it reaches is durable")
    a.add_argument("--shadow-repo", required=True)
    a.add_argument("--folder", required=True)
    a.add_argument("--hooks-dir", required=True)
    a.add_argument("--scratch", required=True)
    a.add_argument("--build-dirs", default="", help="colon list of the declared build and cache paths: a nested "
                   "`.git` below one is hidden from the walk (ruling F10)")
    o = a.parse_args()
    subprocess.run(["fusermount3", "-u", "-z", os.path.join(o.scratch, "view")], capture_output=True)
    shutil.rmtree(o.scratch, ignore_errors=True)
    o.objs = os.path.join(o.scratch, "objects")
    os.makedirs(os.path.join(o.objs, "info"))
    view = os.path.join(o.scratch, "view")
    os.makedirs(view)
    o.base_env = dict(os.environ, GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL="/dev/null", GIT_CONFIG_SYSTEM="/dev/null",
                      GIT_NO_LAZY_FETCH="1", GIT_NO_REPLACE_OBJECTS="1", GIT_OPTIONAL_LOCKS="0",
                      GIT_AUTHOR_NAME="overlayfs-pipeline", GIT_AUTHOR_EMAIL="overlayfs-pipeline@localhost",
                      GIT_COMMITTER_NAME="overlayfs-pipeline", GIT_COMMITTER_EMAIL="overlayfs-pipeline@localhost")
    o.safe = ["git", "-c", "core.hooksPath=" + o.hooks_dir, "-c", "core.fsmonitor=false", "-c", "safe.directory=*",
              "-c", "protocol.allow=never"]
    shadow_objs = os.path.join(o.shadow_repo, "objects")
    common = [shadow_objs, o.store] + ([o.extra_objects] if o.extra_objects else [])
    ref = "refs/overlayfs-pipeline/gitstate/" + o.folder
    work, parents, roles, edits = [], [], [], []
    alternates = [os.path.join(o.git_dir, "objects")] + common
    # Every `<sub>/.git` of the upper resolves inside the git view, never where the client points it
    # (folder_safepath.gitfile_mask; ruling F3).
    try:
        mask = safepath.gitfile_mask(o.upper, o.git_dir, o.scratch, o.build_dirs)
    except safepath.Refused as e:
        sys.stderr.write("folder_gitstate: %s; engine git follows no gitdir the client placed (ruling F3)\n" % e)
        sys.exit(2)
    run([o.fov, "-o", "lowerdir=%s" % ":".join(([mask] if mask else []) + [o.upper, o.lowers]), view], o.base_env)
    try:
        return gitstate(o, view, ref, shadow_objs, work, parents, roles, edits, alternates)
    except safepath.Refused as e:
        sys.stderr.write("folder_gitstate: %s; the engine reads no file through a link the client placed (ruling F1)\n" % e)
        sys.exit(2)
    finally:
        run(["fusermount3", "-u", view], o.base_env, check=False)
        shutil.rmtree(o.scratch, ignore_errors=True)


def gitstate(o, view, ref, shadow_objs, work, parents, roles, edits, alternates):
    top = Repo(o, o.git_dir, view, alternates, view)
    # Ruling F8: every object the state names must be in the service's repositories (the view's own
    # objects borrow only from the shadow repository and the canonical objects); otherwise the folder
    # waits for its next request, whose pack delivers them. Read from the view's files: git skips a ref
    # whose object is missing.
    tips = ([view_ref(o.git_dir, "HEAD"), view_ref(o.git_dir, "refs/stash")] + view_reflog(o.git_dir, "refs/stash")
            + view_reflog(o.git_dir, "HEAD") + list(view_refs(o.git_dir, ["refs/heads", "refs/tags", "refs/notes"]).values()))
    gone = missing_reachable(top.safe, top.env, tips, o.published)
    if gone:
        print(json.dumps({"waiting": waiting_reason("objects of HEAD, its reflog, the branches, tags, notes or stash (%s)"
                                                    % ", ".join(gone[:3]))}))
        return
    head = top.rev("HEAD^{commit}")
    for oid in top.stash():
        parents.append(oid)
        roles.append("stash")
    if top.stash():
        work.append("%d stash entries" % len(top.stash()))
    busy = top.busy()
    if busy:
        work.append("an operation in progress (%s)" % ", ".join(busy))
    notes = top.notes()
    if notes:
        work.append("notes (refs/notes)")
        parents += notes
        roles += ["notes"] * len(notes)
    hidden = hidden_edits(top, view)
    if hidden:
        work.append("%d edits hidden by assume-unchanged or skip-worktree, e.g. %s" % (len(hidden), [h[0] for h in hidden[:3]]))
        edits += hidden
    # Commits only the folder reaches: HEAD, branches, tags, HEAD's reflog, against the published line.
    reflog = out(top.git("reflog", "show", "--format=%H", "HEAD", "--", check=False)).split()
    for oid in dict.fromkeys(reflog):
        if oid != head:
            parents.append(oid)
            roles.append("reflog")
    tips = [head] if head else []
    tips += out(top.git("for-each-ref", "--format=%(objectname)", "refs/heads", "refs/tags")).split()
    tips += reflog
    tips = [t for t in dict.fromkeys(tips) if t]
    mine = own_commits(top, tips, o.published)
    if mine:
        work.append("commit %s is not on the published line (HEAD, a branch, a tag or HEAD's reflog reaches it)" % mine[:12])
    # Checked-out submodules, recursively: GIT_DIR=<view>/modules/<path>, work tree <tree view>/<path>.
    todo = [("", top)]
    while todo:
        prefix, sup = todo.pop()
        for l in out(sup.git("ls-files", "-s", "-z")).split("\0"):
            if not (l.startswith("160000 ") and "\t" in l):
                continue
            gitlink, path = l.split()[1], l.split("\t", 1)[1]
            rel = os.path.join(prefix, path) if prefix else path
            wt = os.path.join(view, rel)
            # Opened without following a link: a submodule path the client replaced by a link
            # (the review: `sub -> <a directory holding a .git>`) refuses the job, naming it.
            try:
                os.close(safepath.open_dir(view, rel))
            except FileNotFoundError:
                continue  # never checked out
            if safepath.lstat(view, os.path.join(rel, ".git")) is None:
                continue  # never checked out
            gd = os.path.join(sup.gitdir, "modules", path)
            if not os.path.isfile(os.path.join(gd, "HEAD")):
                work.append("the submodule %s is checked out but its repository is not in the folder's" % rel)
                continue
            sub = Repo(o, gd, wt, [os.path.join(gd, "objects")] + alternates, view)
            # A submodule's objects come only from the lowers' copies and the shadow repository (ruling
            # F8; the channel's pack carries the folder repository's objects, not a submodule's): a
            # submodule commit the service has not got counts as work, it is not read in place.
            sgone = missing_reachable(sub.safe, sub.env, [view_ref(gd, "HEAD")], "")
            if sgone:
                work.append("the submodule %s has commits the service has not received (%s)" % (rel, ", ".join(sgone[:3])))
                continue
            shead = sub.rev("HEAD^{commit}")
            if shead != gitlink:
                work.append("the submodule %s is at %s, not at its recorded %s" % (rel, shead[:12] or "no commit", gitlink[:12]))
            st = out(sub.git("status", "--porcelain", "--untracked-files=all", "--ignore-submodules=all", check=False))
            if st.strip():
                work.append("%d changed or untracked paths in the submodule %s" % (len(st.splitlines()), rel))
            if sub.stash():
                work.append("a stash in the submodule %s" % rel)
                parents += sub.stash()
                roles += ["stash:" + rel] * len(sub.stash())
            if sub.notes():
                work.append("notes in the submodule %s" % rel)
            if sub.busy():
                work.append("an operation in progress in the submodule %s (%s)" % (rel, ", ".join(sub.busy())))
            sh = hidden_edits(sub, view, rel)
            if sh:
                work.append("%d hidden edits in the submodule %s" % (len(sh), rel))
                edits += sh
            if shead:
                # Its working tree (tracked changes and untracked files) as a commit on its HEAD.
                idx = os.path.join(o.scratch, "index-" + str(len(parents)))
                src = os.path.join(gd, "index")
                if os.path.exists(src):
                    shutil.copyfile(src, idx)
                ienv = {"GIT_INDEX_FILE": idx}
                if not os.path.exists(src):
                    sub.git("read-tree", "HEAD", env=ienv)
                sub.git("add", "-A", env=ienv)
                wtree = out(sub.git("write-tree", env=ienv)).strip()
                w = out(sub.git("commit-tree", wtree, "-p", shead, "-m", "folder gitstate: submodule " + rel)).strip()
                parents.append(w)
                roles.append("submodule:" + rel)
                alternates.append(os.path.join(gd, "objects"))
            todo.append((rel, sub))
    # The hidden edits' contents as one tree.
    top = Repo(o, o.git_dir, view, alternates, view)
    idx = os.path.join(o.scratch, "index-edits")
    ienv = {"GIT_INDEX_FILE": idx}
    for path, mode, data in edits:
        blob = out(top.git("hash-object", "-w", "--no-filters", "--stdin", inp=data)).strip()
        top.git("update-index", "--add", "--cacheinfo", "%s,%s,%s" % (mode, blob, path), env=ienv)
    tree = out(top.git("write-tree", env=ienv)).strip() if edits else out(top.git("mktree", inp=b"")).strip()
    rec = {"folder": o.folder, "head": head, "parents": [{"oid": p, "role": r} for p, r in zip(parents, roles)],
           "work": work}
    sg = Repo(o, o.shadow_repo, "/", alternates)
    sg.env.pop("GIT_WORK_TREE")
    prev = sg.rev(ref)
    if prev:
        body = out(sg.git("cat-file", "commit", prev, check=False))
        try:
            prec = json.loads(body.split("\n\n", 1)[1])
        except (IndexError, ValueError):
            prec = None
        ptree = sg.rev(prev + "^{tree}")
        if prec == rec and ptree == tree:
            print(json.dumps({"work": work, "commit": prev, "unchanged": True}))
            return
    argv = ["commit-tree", tree]
    for x in dict.fromkeys(parents):
        argv += ["-p", x]
    commit = out(sg.git(*argv, inp=(json.dumps(rec, sort_keys=True) + "\n").encode())).strip()
    revs = commit + "\n" + "".join("^%s\n" % x for x in (o.published, prev) if x)
    os.makedirs(os.path.join(shadow_objs, "pack"), exist_ok=True)
    # As the shadow repository's own objects, leaving out those of its kept packs (the client's newest
    # delivery): an object both hold would otherwise count twice against the cap.
    sg.git("-c", "core.fsync=all", "-c", "core.fsyncMethod=fsync", "pack-objects", "--revs", "--honor-pack-keep", "-q",
           os.path.join(shadow_objs, "pack", "pack"), inp=revs.encode(),
           env={"GIT_OBJECT_DIRECTORY": shadow_objs, "GIT_ALTERNATE_OBJECT_DIRECTORIES": ":".join([o.objs] + alternates)})
    sg.git("-c", "core.fsync=all", "update-ref", "-m", "gitstate", ref, commit, *([prev] if prev else []))
    print(json.dumps({"work": work, "commit": commit, "unchanged": False}))


if __name__ == "__main__":
    main()

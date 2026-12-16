#!/usr/bin/env python3
"""Create the folderShadowJob differential fixtures.

Both recorders invoke this program.  It owns all repository construction so Go
and C++ consume identical folderRecord JSON, lower and upper trees.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess

DATE = "2026-01-01T00:00:00Z"
CASES = (
    "clean", "dirty-index", "dirty-worktree", "untracked", "ignored", "stash", "notes", "submodule", "cap-exceeded",
    "hidden-index-edit", "own-work", "stash-work", "notes-work", "submodule-dirty",
)


def git(cwd, *args, input=None, work_tree=None):
    env = os.environ.copy()
    for key in list(env):
        if key.startswith("GIT_"):
            del env[key]
    env.update({
        "GIT_CONFIG_GLOBAL": "/dev/null", "GIT_CONFIG_SYSTEM": "/dev/null", "GIT_CONFIG_NOSYSTEM": "1",
        "GIT_AUTHOR_NAME": "overlayfs-pipeline", "GIT_AUTHOR_EMAIL": "overlayfs-pipeline@localhost",
        "GIT_COMMITTER_NAME": "overlayfs-pipeline", "GIT_COMMITTER_EMAIL": "overlayfs-pipeline@localhost",
        "GIT_AUTHOR_DATE": DATE, "GIT_COMMITTER_DATE": DATE,
    })
    if work_tree is not None:
        env["GIT_WORK_TREE"] = str(work_tree)
    return subprocess.run(["git", "-C", str(cwd), *args], input=input, text=True, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, env=env, check=True).stdout.strip()


def write(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(data)


def fixture(root, case):
    d = root / case
    work, canon, repo = d / "work", d / "p" / "canon.git", d / "p" / "folders" / "f.git"
    lower, upper, hooks = d / "lower", d / "p" / "folders" / "f" / "upper", d / "hooks"
    sub_source = None
    for p in (work, lower, upper, hooks, repo.parent):
        p.mkdir(parents=True, exist_ok=True)
    git(work, "init", "-q", "-b", "main")
    write(work / ".gitignore", "*.o\n")
    write(work / "tracked.txt", "base\n")
    git(work, "add", "-A")
    git(work, "commit", "-qm", "base")
    base = git(work, "rev-parse", "HEAD")
    git(canon.parent, "init", "-q", "--bare", str(canon))
    git(work, "push", "-q", str(canon), "HEAD:refs/heads/published")
    published = git(work, "rev-parse", "HEAD")

    if case in ("stash", "stash-work"):
        write(work / "tracked.txt", "stash\n")
        git(work, "stash", "push", "-qm", "fixture stash")
    elif case in ("notes", "notes-work"):
        git(work, "notes", "add", "-m", "fixture note", base)
    elif case == "own-work":
        write(work / "own.txt", "private commit\n")
        git(work, "add", "own.txt")
        git(work, "commit", "-qm", "private work")
    elif case in ("submodule", "submodule-dirty"):
        sub = d / "subsrc"
        sub_source = sub
        sub.mkdir()
        git(sub, "init", "-q", "-b", "main")
        write(sub / "sub.txt", f"{case}\n")
        git(sub, "add", "-A")
        git(sub, "commit", "-qm", "sub")
        subhead = git(sub, "rev-parse", "HEAD")
        git(work, "update-index", "--add", "--cacheinfo", f"160000,{subhead},sub")
        git(work, "commit", "-qm", "submodule")
        base = git(work, "rev-parse", "HEAD")
        git(work, "push", "-q", str(canon), f"{base}:refs/heads/published")
        published = base
        module = work / ".git" / "modules" / "sub"
        module.mkdir(parents=True)
        git(module, "init", "-q", "--bare")
        git(module, "fetch", "-q", str(sub), subhead)

    if case in ("own-work", "stash-work", "notes-work"):
        shutil.rmtree(canon / "objects")
        shutil.copytree(work / ".git" / "objects", canon / "objects", symlinks=True)
    shutil.copytree(work / ".git", repo, symlinks=True)
    if sub_source is not None:
        shutil.rmtree(repo / "modules" / "sub")
        shutil.copytree(sub_source / ".git", repo / "modules" / "sub", symlinks=True)
    subprocess.run(["git", f"--git-dir={repo}", "config", "core.bare", "false"], check=True)
    archive = subprocess.run(["git", "-C", str(work), "archive", base], stdout=subprocess.PIPE, check=True).stdout
    subprocess.run(["tar", "-x", "-C", str(lower)], input=archive, check=True)
    if sub_source is not None:
        shutil.copytree(sub_source / ".git" / "objects", canon / "objects", dirs_exist_ok=True, symlinks=True)

    if case == "dirty-index":
        blob = git(repo, "hash-object", "-w", "--stdin", input="index\n")
        git(repo, "update-index", "--add", "--cacheinfo", f"100644,{blob},tracked.txt")
    elif case == "hidden-index-edit":
        git(repo, "update-index", "--assume-unchanged", "tracked.txt", work_tree=lower)
        write(upper / "tracked.txt", "hidden edit\n")
    elif case == "submodule-dirty":
        write(upper / "sub" / ".git", "gitdir: ../../.git/modules/sub\n")
        write(upper / "sub" / "sub.txt", "changed submodule\n")
    elif case == "dirty-worktree":
        write(upper / "tracked.txt", "worktree\n")
    elif case == "untracked":
        write(upper / "new.txt", "new\n")
    elif case == "ignored":
        write(upper / "build.o", "object\n")
    elif case == "cap-exceeded":
        write(upper / "large.txt", "x" * 4096)

    record = {
        "id": "f", "project": "p", "owner_uid": os.getuid(), "owner_gid": os.getgid(), "kind": "git",
        "generation": "", "lowers": [str(lower)], "view": "", "views": 0, "mount": "", "parent": "",
        "path_in_container": "", "store": str(upper.parent), "max_upper_bytes": 1 if case == "cap-exceeded" else 67108864,
        "trash_max_bytes": 0, "created": "", "build_dirs": [], "ignored_work": [],
        "pending": {"op": "shadow", "base": published},
        "git": {"base": base, "gen_commit": "", "head": base, "repo": str(repo), "repo_parent": str(repo.parent),
                "repo_mount": "", "empty_hooks": str(hooks), "canonical": str(canon), "rechains": 0},
    }
    (d / "folderRecord.json").write_text(json.dumps(record, sort_keys=True) + "\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("root", type=Path)
    args = ap.parse_args()
    shutil.rmtree(args.root, ignore_errors=True)
    args.root.mkdir(parents=True)
    for case in CASES:
        fixture(args.root, case)

if __name__ == "__main__":
    main()

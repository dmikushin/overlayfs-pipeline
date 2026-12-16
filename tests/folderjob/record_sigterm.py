#!/usr/bin/env python3
"""Compare Go and C++ folder-job SIGTERM behavior in parallel transient scopes."""
import argparse
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time
import uuid

ROOT = Path(__file__).resolve().parents[2]
FOLDER_JOB_GRACE = 3.0
FOLDER_JOB_CANCEL_BOUND = 5.0


def run(command, *, cwd=None, env=None):
    return subprocess.run(command, cwd=cwd, env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True)


def wait_for(path, process):
    deadline = time.monotonic() + 30
    while not path.exists():
        if process.poll() is not None:
            raise RuntimeError(f"scope command exited before {path.name}")
        if time.monotonic() >= deadline:
            raise RuntimeError(f"fixture did not create {path}")
        time.sleep(0.01)


def read_text(path):
    try:
        return path.read_text()
    except OSError as error:
        return f"<read {path}: {error}>"


def make_fixture(work):
    state, folders, root, projects = work / "state", work / "state/folders", work / "root", work / "projects"
    control, store = work / "run/svc/control.sock", work / "root/folders/fj"
    repo, source, hooks, shadow = work / "private/folders/fj.git", work / "source", work / "hooks", work / "private/shadows/fj.git"
    for directory in (folders, root, projects, control.parent, store / "upper", store / "work", store / "trash", hooks, shadow, source):
        directory.mkdir(parents=True, exist_ok=True)
    run(["git", "init", "-q", str(source)])
    run(["git", "-C", str(source), "config", "user.email", "folderjob@example"])
    run(["git", "-C", str(source), "config", "user.name", "folderjob"])
    (source / "file").write_text("fixture\n")
    run(["git", "-C", str(source), "add", "file"])
    run(["git", "-C", str(source), "commit", "-q", "-m", "fixture"])
    run(["git", "clone", "-q", "--bare", str(source), str(repo)])
    run(["git", "--git-dir", str(repo), "pack-refs", "--all"])
    base = run(["git", "--git-dir", str(repo), "rev-parse", "HEAD"]).stdout.strip()
    lower, started, children, term_stamp, killed_stamp = work / "lower", work / "started", work / "children", work / "term.ns", work / "killed.ns"
    lower.mkdir()
    fuse = work / "fuse"
    fuse.write_text("#!/bin/sh\nset -eu\ntrap '' TERM INT\n"
                    f"child_file={children}\nterm_stamp={term_stamp}\nkilled_stamp={killed_stamp}\n"
                    f"python3 -c 'import signal,time; signal.signal(signal.SIGTERM, lambda *_: open({str(term_stamp)!r}, \"w\").write(str(time.time_ns()))); signal.signal(signal.SIGINT, signal.SIG_IGN); time.sleep(600)' & child=$!\n"
                    "printf '%s\\n' \"$child\" > \"$child_file\"\n"
                    f"touch {started}\nwait \"$child\" || true\ndate +%s%N > \"$killed_stamp\"\n")
    fuse.chmod(0o700)
    record = {"id": "fj", "project": "p", "owner_uid": os.getuid(), "owner_gid": os.getgid(), "kind": "git",
              "generation": "p.1.git-fixture", "lowers": [str(lower)], "view": "folder-fj", "views": 1,
              "mount": str(work / "mount"), "parent": str(work / "mount-parent"), "path_in_container": "/workspace",
              "store": str(store), "max_upper_bytes": 1048576, "trash_max_bytes": 1048576, "created": "2026-12-11T00:00:00Z",
              "pending": {"op": "rechain", "base": base, "new_lowers": [str(lower)]},
              "git": {"base": base, "gen_commit": base, "head": base, "repo": str(repo), "repo_parent": str(work / "repo-parent"),
                      "repo_mount": str(work / "repo-mount"), "empty_hooks": str(hooks), "canonical": str(repo), "rechains": 0}}
    (folders / "fj.json").write_text(json.dumps(record, indent=1) + "\n")
    (projects / "p.json").write_text(json.dumps({"file": f"version: 1\nproject: p\npath: {work}/project-tree\n", "epoch": 1, "down": False}) + "\n")
    config = {"root": str(root), "socket": str(control), "state": str(state), "view": str(work / "view"), "control": str(control),
              "projects": str(projects), "fuse_overlayfs": str(fuse), "project_paths": [str(work)], "log_max_bytes": 4096, "log_keep": 1,
              "checkpoint_depth": 2, "user_quota": "off", "maintenance_every": 1, "lock_timeout_seconds": 1, "publication_wait_seconds": 1,
              "max_clients": 1, "sweep_timeout_seconds": 1, "reap_interval_seconds": 1, "request_timeout_seconds": 1, "cleanup_timeout_seconds": 1}
    config_path = work / "config.json"; config_path.write_text(json.dumps(config) + "\n")
    return config_path, started, children, term_stamp, killed_stamp


def record(side, binary, root):
    work = root / side
    config, started, children, term_stamp, killed_stamp = make_fixture(work)
    pidfile, wrapper_stamp = work / "job.pid", work / "term-wrapper.ns"
    unit = f"folderjob-sigterm-{uuid.uuid4().hex[:12]}"
    wrapper = ["sh", "-c", f"trap 'date +%s%N > {wrapper_stamp}; kill -TERM \"$child\"; wait \"$child\"; exit $?' TERM; printf '%s\\n' \"$$$$\" > \"$1\"; shift; \"$@\" & child=$!; wait \"$child\"", "sh", str(pidfile), str(binary), "folder-job", "-config", str(config), "-id", "fj"]
    command = ["systemd-run", "--user", "--scope", "--quiet", f"--unit={unit}", "-p", "Delegate=yes", *wrapper]
    process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=os.environ.copy())
    try:
        wait_for(pidfile, process); wait_for(started, process)
        job_pid = int(pidfile.read_text().strip())
        child_pid = int(children.read_text().strip())
        os.kill(job_pid, signal.SIGTERM)
        stdout, stderr = process.communicate()
        term_ns = int(wrapper_stamp.read_text().strip())
        killed_ns = int(killed_stamp.read_text().strip())
        return {"side": side, "exit": process.returncode, "stdout": stdout, "stderr": stderr, "term_ns": term_ns, "killed_ns": killed_ns,
                "kill_after_grace": killed_ns - term_ns >= int(FOLDER_JOB_GRACE * 1e9),
                "within_bound": killed_ns - term_ns <= int(FOLDER_JOB_CANCEL_BOUND * 1e9), "child_gone": not Path(f"/proc/{child_pid}").exists()}
    finally:
        if process.poll() is None:
            os.kill(int(pidfile.read_text().strip()), signal.SIGKILL)
            process.communicate()


def normalize(value):
    return {"exit": value["exit"], "stderr": re.sub(r"time=[^ ]+", "time=<time>", value["stderr"]),
            "kill_after_grace": value["kill_after_grace"], "within_bound": value["within_bound"], "child_gone": value["child_gone"]}


def main():
    parser = argparse.ArgumentParser(); parser.add_argument("--both", action="store_true"); parser.add_argument("--go", type=Path); parser.add_argument("--cpp", type=Path); parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if not args.both or not args.go or not args.cpp: raise SystemExit("--both --go --cpp are required")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    scratch = Path(os.environ["OVERLAYFS_PIPELINE_SCRATCH"])
    with tempfile.TemporaryDirectory(prefix="folderjob-sigterm-", dir=scratch) as raw:
        root = Path(raw); results, failures = {}, []
        def one(side, binary):
            try: results[side] = record(side, binary, root)
            except Exception as error: failures.append(f"{side}: {error}")
        threads = [threading.Thread(target=one, args=("go", args.go)), threading.Thread(target=one, args=("cpp", args.cpp))]
        for thread in threads: thread.start()
        for thread in threads: thread.join()
        args.output.write_text(json.dumps(results, indent=2) + "\n")
        if failures: raise SystemExit("; ".join(failures))
        if normalize(results["go"]) != normalize(results["cpp"]): raise SystemExit("folder-job SIGTERM record differs from Go")
        for side, value in results.items():
            if not value["kill_after_grace"] or not value["within_bound"] or not value["child_gone"]: raise SystemExit(f"{side}: signal ordering or bound failed")

if __name__ == "__main__": main()

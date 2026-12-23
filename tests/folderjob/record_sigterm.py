#!/usr/bin/env python3
"""Record Go and C++ folder-job SIGTERM behaviour in delegated transient scopes.

Each case is a real `folder-job -id fj` rechain.  Its configured FUSE executable
is a fixture program that starts a TERM-ignoring child and grandchild, then stays
alive.  The job therefore has real descendants when the recorder sends SIGTERM.
The recorder creates only its own systemd --user --scope and signals only the
job PID written by its scope wrapper.

The output JSON has measured exit status, stderr, elapsed signal-to-exit time,
and the fixture PIDs' post-exit /proc existence.  The records for Go and C++
are comparable after volatile PIDs and paths are normalized by `compare`.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import uuid

ROOT = Path(__file__).resolve().parents[2]
# The fixture children ignore SIGTERM, so a cancelled folder job must hold
# them for folderJobGrace (3 s) before SIGKILL; exiting earlier skips that
# window.
LOWER_BOUND_SECONDS = 3.0
# A cancelled folder job exits after folderJobCancelBound (5 s). Under host
# load both implementations stretch by scheduling delay, so the C++ elapsed
# time is bounded against the Go elapsed time measured in the same test run
# with this margin for one side being scheduled later than the other.
CPP_MARGIN_SECONDS = 3.0
# Only the 90 s TimeoutStopSec regression of issue #111 exceeds this ceiling.
ABSOLUTE_CEILING_SECONDS = 45.0


def run(command, *, cwd=None, env=None):
    return subprocess.run(command, cwd=cwd, env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True)


def wait_for(path, process):
    deadline = time.monotonic() + 120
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


def scope_procs(pid):
    cgroup = read_text(Path(f"/proc/{pid}/cgroup"))
    for line in cgroup.splitlines():
        if line.startswith("0::"):
            return read_text(Path("/sys/fs/cgroup") / line[3:].lstrip("/") / "cgroup.procs")
    return "<no cgroup v2 line>"


def scope_processes(pid):
    raw = scope_procs(pid)
    rows = []
    for word in raw.split():
        if not word.isdecimal():
            continue
        proc = Path("/proc") / word
        rows.append({"pid": int(word), "cmdline": read_text(proc / "cmdline").replace("\0", " "),
                     "stat": read_text(proc / "stat")})
    return rows


def make_fixture(work):
    state = work / "state"
    folders = state / "folders"
    root = work / "root"
    projects = work / "projects"
    control = work / "run" / "svc" / "control.sock"
    store = root / "folders" / "fj"
    repo = work / "private" / "folders" / "fj.git"
    source = work / "source"
    empty_hooks = work / "hooks"
    shadow = work / "private" / "shadows" / "fj.git"
    for directory in (folders, root, projects, control.parent, store / "upper", store / "work", store / "trash", empty_hooks, shadow, source):
        directory.mkdir(parents=True, exist_ok=True)
    run(["git", "init", "-q", str(source)])
    run(["git", "-C", str(source), "config", "user.email", "folderjob@example"])
    run(["git", "-C", str(source), "config", "user.name", "folderjob"])
    (source / "file").write_text("fixture\n")
    run(["git", "-C", str(source), "add", "file"])
    run(["git", "-C", str(source), "commit", "-q", "-m", "fixture"])
    run(["git", "clone", "-q", "--bare", str(source), str(repo)])
    # C++ build_git_view copies packed-refs (the Go implementation copies loose
    # refs too), so pack the fixture's branch to keep both rechain paths on the
    # common mount operation that the recorder measures.
    run(["git", "--git-dir", str(repo), "pack-refs", "--all"])
    base = run(["git", "--git-dir", str(repo), "rev-parse", "HEAD"]).stdout.strip()
    lower = work / "lower"
    lower.mkdir()
    started = work / "started"
    invoked = work / "fuse-invoked"
    children = work / "children"
    fuse = work / "fuse"
    # The job signals all descendants in arbitrary order.  The outer fuse
    # process execs sleep, so its death never depends on its children's; the
    # inner shell reports a killed wait to /dev/null instead of the job's
    # captured stderr.  The exit status and diagnostics therefore do not vary
    # with which descendant SIGKILL reaches first.
    fuse.write_text("#!/bin/sh\n"
                    "set -eu\n"
                    "trap '' TERM INT\n"
                    f"touch {invoked}\n"
                    f"child_file={children}\n"
                    "( trap '' TERM INT; ( trap '' TERM INT; exec sleep 600 ) & grand=$!; printf '%s\\n' \"$grand\" > \"$child_file\"; wait \"$grand\" ) 2>/dev/null & child=$!\n"
                    "while [ ! -s \"$child_file\" ]; do sleep 0.01; done\n"
                    "printf '%s\\n' \"$child\" >> \"$child_file\"\n"
                    f"touch {started}\n"
                    "exec sleep 600\n")
    fuse.chmod(0o700)
    record = {
        "id": "fj", "project": "p", "owner_uid": os.getuid(), "owner_gid": os.getgid(), "kind": "git",
        "generation": "p.1.git-fixture", "lowers": [str(lower)], "view": "folder-fj", "views": 1,
        "mount": str(work / "mount"), "parent": str(work / "mount-parent"), "path_in_container": "/workspace",
        "store": str(store), "max_upper_bytes": 1048576, "trash_max_bytes": 1048576,
        "created": "2026-12-11T00:00:00Z", "pending": {"op": "rechain", "base": base, "new_lowers": [str(lower)]},
        "git": {"base": base, "gen_commit": base, "head": base, "repo": str(repo),
                "repo_parent": str(work / "repo-parent"), "repo_mount": str(work / "repo-mount"),
                "empty_hooks": str(empty_hooks), "canonical": str(repo), "rechains": 0},
    }
    (folders / "fj.json").write_text(json.dumps(record, indent=1) + "\n")
    project_file = f"version: 1\nproject: p\npath: {work}/project-tree\n"
    (projects / "p.json").write_text(json.dumps({"file": project_file, "epoch": 1, "down": False}) + "\n")
    config = {"root": str(root), "socket": str(control), "state": str(state), "view": str(work / "view"),
              "control": str(control), "projects": str(projects), "fuse_overlayfs": str(fuse), "project_paths": [str(work)],
              "log_max_bytes": 4096, "log_keep": 1, "checkpoint_depth": 2, "user_quota": "off",
              "maintenance_every": 1, "lock_timeout_seconds": 1, "publication_wait_seconds": 1,
              "max_clients": 1, "sweep_timeout_seconds": 1, "reap_interval_seconds": 1,
              "request_timeout_seconds": 1, "cleanup_timeout_seconds": 1}
    config_path = work / "config.json"
    config_path.write_text(json.dumps(config) + "\n")
    # Go's rechain starts its configured FUSE process only after it builds the
    # private git view.  That view copies repository state and requires a bare
    # repository; `git init` creates a non-bare worktree whose state is rejected.
    return config_path, started, invoked, children


def process_state(pid):
    try:
        stat = Path(f"/proc/{pid}/stat").read_text()
    except OSError:
        return None
    close = stat.rfind(")")
    if close < 0:
        return "?"
    state = stat[close + 1:].split()
    return state[0] if state else "?"


def process_alive(pid):
    state = process_state(pid)
    return state is not None and state not in ("Z", "X", "x")


def record(side, binary, output, outside_scope=False):
    with tempfile.TemporaryDirectory(prefix="folderjob-sigterm-", dir=os.environ.get("OVERLAYFS_PIPELINE_SCRATCH", str(Path.home() / "scratch"))) as raw:
        work = Path(raw)
        config, started, invoked, children = make_fixture(work)
        pidfile = work / "job.pid"
        unit = f"folderjob-sigterm-{uuid.uuid4().hex[:12]}"
        wrapper = ["sh", "-c", "printf '%s\\n' \"$$\" > \"$1\"; shift; exec \"$@\"", "sh", str(pidfile),
                   str(binary), "folder-job", "-config", str(config), "-id", "fj"]
        command = wrapper if outside_scope else ["systemd-run", "--user", "--scope", "--quiet", f"--unit={unit}",
                                                   # systemd 261 turns $$ into $ in a scope's command, 257 does not.
                                                   "--expand-environment=no",
                                                   "-p", "Delegate=yes", *wrapper]
        env = os.environ | {"FOLDERJOB_STARTED": str(started), "FOLDERJOB_CHILDREN": str(children)}
        process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
        try:
            wait_for(pidfile, process)
            wait_for(started, process)
            job_pid = int(pidfile.read_text().strip())
            child_pids = [int(x) for x in children.read_text().split()]
            before = {pid: Path(f"/proc/{pid}").exists() for pid in child_pids}
            began = time.monotonic()
            os.kill(job_pid, signal.SIGTERM)
            stdout, stderr = process.communicate()
            elapsed = time.monotonic() - began
            # A child the job SIGKILLed keeps a /proc entry in state Z until it
            # is reaped, and a descendant already reparented away from the job
            # can still be finishing its exit on a loaded host.  Both are dead
            # from the job's SIGKILL; a child the job missed would stay in its
            # 600 s sleep instead.
            settle_deadline = time.monotonic() + 2.0
            while True:
                survivors = [pid for pid in child_pids if process_alive(pid)]
                if not survivors or time.monotonic() >= settle_deadline:
                    break
                time.sleep(0.01)
            payload = {"side": side, "exit": process.returncode, "elapsed_seconds": elapsed, "stdout": stdout,
                       "stderr": stderr, "children_before": before, "survivors": survivors}
        except Exception as failure:
            job_pid = int(pidfile.read_text().strip()) if pidfile.exists() else None
            diagnostic = {
                "failure": str(failure), "fuse_invoked": invoked.exists(), "job_pid": job_pid,
                "job_exit_before_cleanup": process.poll(), "folder_record": read_text(work / "state/folders/fj.json"),
                "upper_exists": (work / "root/folders/fj/upper").is_dir(), "mount_exists": (work / "mount").exists(),
                "scope_cgroup_procs": scope_procs(job_pid) if job_pid is not None else "<job pid unavailable>",
                "scope_processes": scope_processes(job_pid) if job_pid is not None else [],
            }
            if process.poll() is None and job_pid is not None:
                os.kill(job_pid, signal.SIGKILL)
            stdout, stderr = process.communicate()
            diagnostic["job_exit"] = process.returncode
            diagnostic["job_stdout"] = stdout
            diagnostic["job_stderr"] = stderr
            output.write_text(json.dumps(diagnostic, indent=2) + "\n")
            unavailable = ("Failed to connect to bus" in stderr or
                           "Failed to start transient scope unit" in stderr or
                           "Access denied" in stderr)
            if not outside_scope and unavailable:
                raise SystemExit(77)
            raise RuntimeError(f"folder-job fixture failed; see {output}")
        finally:
            if process.poll() is None:
                os.kill(int(pidfile.read_text().strip()), signal.SIGKILL)
                process.communicate()
        output.write_text(json.dumps(payload, indent=2) + "\n")
        return payload


def normalize(record):
    text = re.sub(r"time=[^ ]+", "time=<time>", record["stderr"])
    text = re.sub(r"/home/marcusmae/scratch/overlayfs-pipeline/folderjob-sigterm-[^/\\\"]+", "<work>", text)
    text = re.sub(r"/home/marcusmae/scratch/folderjob-sigterm-[^/\\\"]+", "<work>", text)
    for pid in record["children_before"]:
        text = text.replace(str(pid), "<pid>")
    return {"exit": record["exit"], "stderr": text, "children_before": sorted(record["children_before"].values()),
            "survivors": len(record["survivors"]),
            "timing_bound": LOWER_BOUND_SECONDS <= record["elapsed_seconds"] <= ABSOLUTE_CEILING_SECONDS}


def timing_failure(observed, reference=None):
    elapsed = observed["elapsed_seconds"]
    side = observed["side"]
    if elapsed < LOWER_BOUND_SECONDS:
        return f"{side} exited in {elapsed:.3f}s, before the {LOWER_BOUND_SECONDS}s cleanup window"
    if elapsed > ABSOLUTE_CEILING_SECONDS:
        return (f"{side} exited in {elapsed:.3f}s, past the {ABSOLUTE_CEILING_SECONDS}s "
                f"ceiling that catches the 90s regression")
    if reference is not None and side == "cpp":
        go_elapsed = reference["elapsed_seconds"]
        if elapsed > go_elapsed + CPP_MARGIN_SECONDS:
            return (f"cpp exited in {elapsed:.3f}s while Go measured {go_elapsed:.3f}s "
                    f"in the same run, beyond the {CPP_MARGIN_SECONDS}s margin")
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--side", choices=("go", "cpp"), required=True)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--compare", type=Path)
    parser.add_argument("--golden", type=Path)
    parser.add_argument("--outside-scope", action="store_true", help="run the fixture directly and record its pre-scope refusal")
    args = parser.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    observed = record(args.side, args.binary, args.output, args.outside_scope)
    reference_path = args.compare or args.golden
    reference = json.loads(reference_path.read_text()) if reference_path else None
    failure = timing_failure(observed, reference if args.compare else None)
    if observed["survivors"] or failure:
        states = {pid: process_state(pid) for pid in observed["survivors"]}
        detail = failure or f"{observed['side']} left surviving children {observed['survivors']} states {states}"
        raise SystemExit(f"folder-job SIGTERM record leaves children or misses Go #111 timing bounds: {detail}")
    if reference_path:
        expected = normalize(reference) if args.compare else reference
        if normalize(observed) != expected:
            raise SystemExit("folder-job SIGTERM record differs from Go golden")

if __name__ == "__main__":
    main()

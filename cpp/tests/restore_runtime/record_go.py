#!/usr/bin/env python3
"""Record Go's `restore-runtime` command body on the project fixtures.

Builds the Go workspaced of this tree and runs `restore-runtime` against a
project fixture (config, plugin serve, published bare repository, project
record, optional committed generation) for the success path and failures. The
normalized results are the golden rows cpp/tests/restore_runtime_test.cpp
compares the C++ command against.

Usage: record_go.py [OUTPUT]   (default: cpp/tests/goldens/restore_runtime_go.json)
"""
import fcntl
import json
import os
import pathlib
import re
import shutil
import signal
import stat
import subprocess
import sys
import time

here = pathlib.Path(__file__).resolve().parent
repo = here.parents[2]
default_out = repo / "cpp" / "tests" / "goldens" / "restore_runtime_go.json"
out_path = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else default_out

scratch = os.environ.get("OVERLAYFS_PIPELINE_SCRATCH")
if not scratch:
    raise SystemExit("record_go.py: OVERLAYFS_PIPELINE_SCRATCH is required")
work = pathlib.Path(scratch) / "restore-runtime-record"
work.mkdir(parents=True, exist_ok=True)
binary = work / "workspaced"
go_env = os.environ.copy()
go_env["GO111MODULE"] = "on"
subprocess.run(["go", "build", "-o", str(binary), "./cmd/workspaced"], cwd=repo, env=go_env, check=True)

fixture = pathlib.Path("/dev/shm/restore-rt-record-" + str(os.getpid()))


def run(argv, **kw):
    return subprocess.run(argv, check=True, capture_output=True, text=True, **kw)


def stop_process(proc):
    if proc.poll() is None:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()


def write_config(root):
    (root / "socket").mkdir(parents=True, exist_ok=True)
    (root / "view").mkdir(parents=True, exist_ok=True)
    config = {
        "root": str(root / "backend"),
        "socket": str(root / "socket" / "plugin.sock"),
        "state": str(root / "state"),
        "view": str(root / "view"),
        "projects": str(root / "projects"),
        "log_file": str(root / "log" / "audit.jsonl"),
        "control": str(root / "control" / "control.sock"),
        "project_paths": [str(root / "src")],
        "lock_timeout_seconds": 1,
        "sweep_timeout_seconds": 1,
        "checkpoint_depth": 2,
        "user_quota": "off",
        "maintenance_every": 1,
        "publication_wait_seconds": 1,
        "max_clients": 1,
        "reap_interval_seconds": 1,
        "request_timeout_seconds": 1,
        "cleanup_timeout_seconds": 1,
        "log_max_bytes": 4096,
        "log_keep": 1,
    }
    path = root / "config.json"
    path.write_text(json.dumps(config, separators=(",", ":")) + "\n")
    return path


def start_serve(root, config):
    log = root / "serve.log"
    err = log.open("w")
    proc = subprocess.Popen([str(binary), "serve", "-config", str(config)],
                            stdout=err, stderr=subprocess.STDOUT, cwd=str(root))
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError("serve exited: " + log.read_text())
        if "serving" in log.read_text():
            return proc, log, err
        time.sleep(0.01)
    stop_process(proc)
    raise RuntimeError("serve did not start: " + log.read_text())


def make_repo(root, published):
    bare = root / "projects" / "p.git"
    bare.parent.mkdir(parents=True, exist_ok=True)
    run(["git", "init", "-q", "--bare", str(bare)])
    if not published:
        return ""
    work_repo = root / "workrepo"
    work_repo.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env.update({
        "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@e",
        "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@e",
        "GIT_AUTHOR_DATE": "2020-01-01T00:00:00Z",
        "GIT_COMMITTER_DATE": "2020-01-01T00:00:00Z",
    })
    run(["git", "init", "-q", str(work_repo)], env=env)
    (work_repo / "hello").write_text("hello\n")
    run(["git", "-C", str(work_repo), "add", "hello"], env=env)
    run(["git", "-C", str(work_repo), "-c", "user.name=t", "-c", "user.email=t@e",
         "commit", "-q", "-m", "seed"], env=env)
    tip = run(["git", "-C", str(work_repo), "rev-parse", "HEAD"], env=env).stdout.strip()
    run(["git", "-C", str(bare), "fetch", "-q", "--no-tags", str(work_repo),
         "HEAD:refs/heads/published"], env=env)
    shutil.rmtree(work_repo)
    return tip


def write_record(root, down, kind):
    text = "version: 1\nproject: p\npath: " + str(root / "src" / "p") + "\n"
    record = {"file": text, "epoch": 1, "down": down, "kind": kind}
    projects = root / "projects"
    projects.mkdir(parents=True, exist_ok=True)
    (projects / "p.json").write_text(json.dumps(record, separators=(",", ":")) + "\n")


def path_state(path):
    try:
        st = os.lstat(path)
    except FileNotFoundError:
        return "missing"
    if stat.S_ISLNK(st.st_mode):
        return "symlink"
    if stat.S_ISDIR(st.st_mode):
        return "dir:%03o" % stat.S_IMODE(st.st_mode)
    if stat.S_ISREG(st.st_mode):
        return "file:%03o" % stat.S_IMODE(st.st_mode)
    return "other"


def norm_text(text, root):
    text = text.replace(str(root), "<root>").replace(str(binary), "<self>")
    text = re.sub(r"time=\S+", "time=<time>", text)
    text = re.sub(r'"time":"[^"]*"', '"time":"<time>"', text)
    text = re.sub(r"\b(request|invocation|pid)=[^ \n\"]+", r"\1=<\1>", text)
    text = re.sub(r'"(request|invocation)":"[^"]*"', r'"\1":"<\1>"', text)
    text = re.sub(r'"pid":\d+', '"pid":<pid>', text)
    text = re.sub(r"\b[0-9a-f]{40}\b", "<oid>", text)
    return text


def record_case(name, options):
    root = fixture
    if root.exists():
        for dirpath, dirnames, filenames in os.walk(root):
            os.chmod(dirpath, 0o755)
        shutil.rmtree(root)
    root.mkdir(parents=True)
    config = write_config(root)
    proc = log = err = None
    lock_file = None
    target = root / "src" / "p"
    try:
        cli = options.get("cli")
        if cli:
            args = [str(binary), "restore-runtime", "-config", str(config)]
            if cli == "positional":
                args += ["-project", "p", "extra"]
        else:
            proc, log, err = start_serve(root, config)
            tip = ""
            if not options.get("no_record"):
                tip = make_repo(root, options.get("published", True))
                write_record(root, options.get("down", False), options.get("kind", "git"))
            if options.get("seed"):
                seeded = subprocess.run(
                    [str(binary), "run", "-config", str(config), "-commit",
                     "p.1.git-" + tip, "--", "/bin/true"],
                    cwd=str(root), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
                if seeded.returncode != 0:
                    raise RuntimeError("seed run failed: " + seeded.stderr)
            if options.get("path") == "present":
                target.mkdir(parents=True, exist_ok=True)
                os.chmod(target, 0o700)
            elif options.get("path") == "symlink":
                (root / "elsewhere").mkdir(parents=True, exist_ok=True)
                target.parent.mkdir(parents=True, exist_ok=True)
                target.symlink_to(root / "elsewhere")
            if options.get("hold_lock"):
                locks = root / "state" / "locks"
                locks.mkdir(parents=True, exist_ok=True)
                lock_file = open(locks / "project-p.up.lock", "a+")
                fcntl.flock(lock_file.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            args = [str(binary), "restore-runtime", "-config", str(config), "-project", "p"]
        result = subprocess.run(
            args, cwd=str(root), stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        if lock_file is not None:
            fcntl.flock(lock_file.fileno(), fcntl.LOCK_UN)
            lock_file.close()
            lock_file = None
        audit = []
        log_path = root / "log" / "audit.jsonl"
        if log_path.exists():
            audit = [norm_text(line, root) for line in log_path.read_text().splitlines()
                     if '"op":"restore-runtime"' in line]
        snapshots = 0
        snaps_dir = root / "backend" / "snapshots"
        snapshot_entries = []
        if snaps_dir.is_dir():
            dirs = sorted(d for d in snaps_dir.iterdir() if d.is_dir())
            snapshots = len(dirs)
            for d in dirs:
                fs = d / "fs"
                if fs.is_dir():
                    snapshot_entries.extend(sorted(os.listdir(fs)))
        snapshot_entries.sort()
        path_entries = sorted(os.listdir(target)) if target.is_dir() and not target.is_symlink() else []
        lease_dir = root / "state" / "leases"
        leases = sorted(norm_text(name, root) for name in os.listdir(lease_dir)) if lease_dir.is_dir() else []
        return {
            "name": name,
            "exit": result.returncode,
            "stdout": norm_text(result.stdout, root),
            "stderr": norm_text(result.stderr, root),
            "audit": audit,
            "path": path_state(target),
            "path_entries": path_entries,
            "up_marker": (root / "state" / "runtime" / "p.up.json").exists(),
            "restore_state": (root / "state" / "restore" / "p.json").exists(),
            "snapshots": snapshots,
            "snapshot_entries": snapshot_entries,
            "leases": leases,
        }
    finally:
        if lock_file is not None:
            fcntl.flock(lock_file.fileno(), fcntl.LOCK_UN)
            lock_file.close()
        if proc is not None:
            stop_process(proc)
        if err is not None:
            err.close()


SCENARIOS = [
    ("success-generation-present", {"seed": True, "path": "present"}),
    ("success-generation-present-path-missing", {"seed": True, "path": "missing"}),
    ("success-missing-generation-seed", {"path": "missing"}),
    ("success-down", {"down": True, "path": "missing"}),
    ("failure-symlink-path", {"seed": True, "path": "symlink"}),
    ("failure-unknown-kind", {"kind": "bzr", "path": "missing"}),
    ("failure-project-missing", {"no_record": True, "path": "missing"}),
    ("failure-no-published-ref", {"published": False, "path": "missing"}),
    ("failure-busy-up-lock", {"seed": True, "path": "missing", "hold_lock": True}),
    ("refusal-no-project", {"cli": "no-project"}),
    ("refusal-positional", {"cli": "positional"}),
]

rows = [record_case(name, options) for name, options in SCENARIOS]
out_path.parent.mkdir(parents=True, exist_ok=True)
out_path.write_text(json.dumps(rows, indent=2) + "\n")
if fixture.exists():
    for dirpath, dirnames, filenames in os.walk(fixture):
        os.chmod(dirpath, 0o755)
    shutil.rmtree(fixture)
print(json.dumps(rows, indent=2))

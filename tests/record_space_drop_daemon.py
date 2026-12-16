#!/usr/bin/env python3
"""Record Go's post-reply dropFolder on a successful folder release.

Starts Go's workspaced daemon over a fixture with one created overlay folder
record (f1, cap 8 MiB) so startSpaceLoop books it; sends `folder -op release
-id f1`; records the release reply and the ledger's folder jobs from status
-json before and after. A PATH shim for `systemd-run` returns 0, so the release
runs its folder-job through the same hostCtl call without touching the user's
systemd manager (the same shim pattern as the other folder recorders).

Usage: record_space_drop_daemon.py [--verify] [--out PATH]
"""
import argparse
import array
import atexit
import json
import os
import pathlib
import shutil
import signal
import socket
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent
DEFAULT_OUT = REPO / "cpp" / "tests" / "goldens" / "space_drop_daemon_go.json"


def request(control, argv, fixture, work):
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(20)
    sock.connect(str(control))
    line = json.dumps({"argv": argv}).encode() + b"\n"
    fds = []
    paths = []
    for name in ("in", "out", "err"):
        path = work / ("%d-%s" % (time.time_ns(), name))
        path.write_bytes(b"")
        paths.append(path)
        fds.append(os.open(str(path), os.O_RDWR))
    sock.sendmsg([line], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", fds))])
    data = b""
    while not data.endswith(b"\n"):
        chunk = sock.recv(65536)
        if not chunk:
            break
        data += chunk
    sock.close()
    for fd in fds:
        os.close(fd)
    reply = json.loads(data) if data else {}
    stdout = paths[1].read_bytes().decode(errors="replace")
    for path in paths:
        path.unlink(missing_ok=True)
    return reply, stdout


def folder_jobs(control, fixture, work):
    reply, stdout = request(control, ["status", "-json"], fixture, work)
    if reply.get("exit") != 0:
        raise RuntimeError("status failed: %r %r" % (reply, stdout[:300]))
    space = json.loads(stdout).get("space") or {}
    jobs = []
    for job in space.get("jobs") or []:
        if job.get("Kind") != "folder":
            continue
        jobs.append({
            "Kind": job.get("Kind"),
            "Project": job.get("Project"),
            "Key": job.get("Key"),
            "Basis": job.get("Basis"),
            "Booked": job.get("Booked"),
            "Admitted": job.get("Admitted"),
        })
    jobs.sort(key=lambda j: (j.get("Key") or "", j.get("Basis") or ""))
    return jobs


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--verify", action="store_true")
    parser.add_argument("--out", default=str(DEFAULT_OUT))
    args = parser.parse_args()
    scratch = os.environ.get("OVERLAYFS_PIPELINE_SCRATCH")
    if not scratch:
        raise SystemExit("record_space_drop_daemon.py: OVERLAYFS_PIPELINE_SCRATCH is required")
    work = pathlib.Path(scratch) / "space_drop_daemon_record"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    binary = work / "workspaced"
    subprocess.run(["go", "build", "-o", str(binary), "./cmd/workspaced"], cwd=REPO,
                   env=os.environ | {"GO111MODULE": "on"}, check=True)
    fakebin = work / "fakebin"
    fakebin.mkdir()
    shim = fakebin / "systemd-run"
    shim.write_text("#!/bin/sh\nexit 0\n")
    shim.chmod(0o755)
    fixture = pathlib.Path("/dev/shm") / ("ovp-sp2drop-" + str(os.getpid()))
    shutil.rmtree(fixture, ignore_errors=True)
    fixture.mkdir(parents=True)
    atexit.register(shutil.rmtree, fixture, True)
    root = fixture / "f"
    for name in ("store", "state/folders", "view", "projects", "src/alpha", "s", "logs", "folders/f1"):
        (root / name).mkdir(parents=True)
    project_file = "version: 1\nproject: alpha\npath: " + str(root / "src" / "alpha") + "\n"
    (root / "projects" / "alpha.json").write_text(
        json.dumps({"file": project_file, "epoch": 1, "down": True}) + "\n")
    uid, gid = os.getuid(), os.getgid()
    folder = {
        "id": "f1", "project": "alpha", "owner_uid": uid, "owner_gid": gid, "kind": "overlay",
        "generation": "", "lowers": [], "view": "", "views": 0,
        "mount": str(root / "folders" / "f1" / "mount"), "parent": "",
        "path_in_container": "/w", "store": str(root / "folders" / "f1"),
        "max_upper_bytes": 8 << 20, "trash_max_bytes": 0,
        "created": "2026-12-16T00:00:00Z", "git": None,
    }
    (root / "state" / "folders" / "f1.json").write_text(json.dumps(folder) + "\n")
    cfg = {
        "root": str(root / "store"), "socket": str(root / "s" / "plugin.sock"),
        "state": str(root / "state"), "view": str(root / "view"), "projects": str(root / "projects"),
        "project_paths": [str(root)], "control": str(root / "s" / "control.sock"),
        "log_file": str(root / "logs" / "audit.jsonl"), "log_max_bytes": 1 << 20, "log_keep": 1,
        "checkpoint_depth": 2, "maintenance_every": 1, "maintenance_min_interval_seconds": 3600,
        "maintenance_interval_seconds": 3600, "lock_timeout_seconds": 5, "publication_wait_seconds": 5,
        "sweep_timeout_seconds": 5, "reap_interval_seconds": 3600, "request_timeout_seconds": 5,
        "cleanup_timeout_seconds": 1, "max_clients": 8, "user_quota": "off", "min_free_bytes": 0,
        "max_backend_bytes": 0, "readonly_plugin_timeout_seconds": 2,
    }
    cfg_path = root / "config.json"
    cfg_path.write_text(json.dumps(cfg) + "\n")
    log_path = work / "daemon.log"
    log = log_path.open("w")
    env = dict(os.environ, PATH=str(fakebin) + ":" + os.environ.get("PATH", "/usr/bin:/bin"))
    proc = subprocess.Popen([str(binary), "daemon", "-config", str(cfg_path)],
                            stdout=log, stderr=subprocess.STDOUT, env=env)
    control = root / "s" / "control.sock"
    try:
        deadline = time.time() + 30
        while time.time() < deadline:
            if (root / "s" / "control.sock.pid").exists():
                break
            if proc.poll() is not None:
                raise SystemExit("daemon exited %s\n%s" % (proc.returncode, log_path.read_text()))
            time.sleep(0.05)
        else:
            raise SystemExit("daemon did not become ready\n" + log_path.read_text())
        before = folder_jobs(control, fixture, work)
        reply, stdout = request(control, ["folder", "-op", "release", "-id", "f1"], fixture, work)
        after = []
        end = time.time() + 10
        while time.time() < end:
            after = folder_jobs(control, fixture, work)
            if not after:
                break
            time.sleep(0.05)
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        log.close()
    recording = json.dumps({
        "request": ["folder", "-op", "release", "-id", "f1"],
        "exit": reply.get("exit"),
        "stdout": stdout,
        "before_jobs": before,
        "after_jobs": after,
    }, indent=2) + "\n"
    out = pathlib.Path(args.out)
    if args.verify:
        if not out.is_file() or out.read_text() != recording:
            raise SystemExit("record_space_drop_daemon.py: Go release differs from " + str(out))
    else:
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(recording)
    return 0


if __name__ == "__main__":
    sys.exit(main())

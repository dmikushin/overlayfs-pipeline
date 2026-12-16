#!/usr/bin/env python3
"""Record Go's low-quota daemon folder-create admission refusal.

Runs Go's workspaced daemon in a private user/mount namespace whose store is a
fresh 8 MiB tmpfs (size=8m). The fixture's project alpha is down (so the runtime
gate stays out of the way) and declares no folder cap, so folderCaps gives the
default 512 MiB booking; the folder create is refused by the space ledger with
exit 75 and the measured numbers. The reply's error is recorded with the fixture
root normalized to <root> into cpp/tests/goldens/space_admission_daemon_go.json.

Usage: record_space_admission_daemon.py [--verify] [--out PATH]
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
DEFAULT_OUT = REPO / "cpp" / "tests" / "goldens" / "space_admission_daemon_go.json"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--verify", action="store_true")
    parser.add_argument("--out", default=str(DEFAULT_OUT))
    args = parser.parse_args()
    scratch = os.environ.get("OVERLAYFS_PIPELINE_SCRATCH")
    if not scratch:
        raise SystemExit("record_space_admission_daemon.py: OVERLAYFS_PIPELINE_SCRATCH is required")
    work = pathlib.Path(scratch) / "space_admission_daemon_record"
    work.mkdir(parents=True, exist_ok=True)
    binary = work / "workspaced"
    subprocess.run(["go", "build", "-o", str(binary), "./cmd/workspaced"], cwd=REPO,
                   env=os.environ | {"GO111MODULE": "on"}, check=True)
    fixture = pathlib.Path("/dev/shm") / ("ovp-sp2d-" + str(os.getpid()))
    shutil.rmtree(fixture, ignore_errors=True)
    fixture.mkdir(parents=True)
    atexit.register(shutil.rmtree, fixture, True)
    root = fixture / "f"
    for name in ("store", "state/folders", "view", "projects", "src/alpha", "s", "logs"):
        (root / name).mkdir(parents=True)
    project_file = "version: 1\nproject: alpha\npath: " + str(root / "src" / "alpha") + "\n"
    (root / "projects" / "alpha.json").write_text(
        json.dumps({"file": project_file, "epoch": 1, "down": True}) + "\n")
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
    launch = work / "start.sh"
    launch.write_text("#!/bin/sh\nset -eu\nmount -t tmpfs -o size=8m,mode=0700 tmpfs \"$1/store\"\n"
                      "exec \"$2\" daemon -config \"$3\"\n")
    launch.chmod(0o755)
    log_path = work / "daemon.log"
    log = log_path.open("w")
    proc = subprocess.Popen(["unshare", "-Ur", "-m", str(launch), str(root), str(binary), str(cfg_path)],
                            stdout=log, stderr=subprocess.STDOUT)
    control = root / "s" / "control.sock"
    request = ["folder", "-op", "create", "-project", "alpha", "-id", "f1"]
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
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(20)
        sock.connect(str(control))
        line = json.dumps({"argv": request}).encode() + b"\n"
        fds = []
        for name in ("in", "out", "err"):
            path = fixture / name
            path.write_bytes(b"")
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
        reply = json.loads(data)
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        log.close()
    normalized = reply.get("error", "").replace(str(root), "<root>")
    recording = json.dumps({
        "request": request,
        "exit": reply.get("exit"),
        "error": normalized,
    }, indent=2) + "\n"
    out = pathlib.Path(args.out)
    if args.verify:
        if not out.is_file() or out.read_text() != recording:
            raise SystemExit("record_space_admission_daemon.py: Go refusal differs from " + str(out))
    else:
        out.parent.mkdir(parents=True, exist_ok=True)
        out.write_text(recording)
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Record Go daemon start-gate socket replies for the C++ STARTGATE slice."""
import argparse
import array
import json
import os
import pathlib
import re
import shutil
import socket
import subprocess
import sys
import time

REPO = pathlib.Path(__file__).resolve().parents[2]


def put(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(data)


def config(root):
    return {
        "root": str(root / "root"), "socket": str(root / "s" / "plugin.sock"),
        "state": str(root / "state"), "view": str(root / "view"),
        "projects": str(root / "projects"), "project_paths": [str(root / "src")],
        "control": str(root / "s" / "control.sock"), "log_file": str(root / "audit.jsonl"),
        "log_max_bytes": 4096, "log_keep": 1, "checkpoint_depth": 2,
        "maintenance_every": 1, "lock_timeout_seconds": 1,
        "publication_wait_seconds": 1, "sweep_timeout_seconds": 1,
        "reap_interval_seconds": 1, "request_timeout_seconds": 5,
        "cleanup_timeout_seconds": 1, "max_clients": 2,
        "max_clients_per_uid": 2, "min_free_bytes": 0, "max_backend_bytes": 0,
        "user_quota": "off",
    }


def request(control, root):
    files = [open(root / name, "w+b") for name in ("stdin", "stdout", "stderr")]
    client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        client.connect(str(control))
        body = b'{"argv":["status"]}\n'
        fds = array.array("i", [f.fileno() for f in files])
        client.sendmsg([body], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, fds)])
        data = b""
        while not data.endswith(b"\n"):
            chunk = client.recv(4096)
            if not chunk:
                break
            data += chunk
        return {"reply": json.loads(data), "stderr": files[2].read().decode()}
    finally:
        client.close()
        for f in files:
            f.close()


def wait_socket(path, daemon):
    for _ in range(1000):
        if path.exists():
            return
        if daemon.poll() is not None:
            raise RuntimeError("Go daemon exited before binding control socket: " + str(daemon.returncode))
        time.sleep(0.005)
    raise RuntimeError("Go daemon did not bind control socket")


def normalize(value):
    if isinstance(value, dict):
        return {k: normalize(v) for k, v in value.items() if k != "request"}
    if isinstance(value, str):
        value = value.replace(str(WORK), "<work>")
        value = re.sub(r"[0-9a-f]{12}(?:\\+dirty)?", "<release>", value)
        return re.sub(r"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:.]+Z", "<time>", value)
    return value


def record_case(name, setup, repair=None):
    root = WORK / name
    shutil.rmtree(root, ignore_errors=True)
    root.mkdir(parents=True)
    for part in ("state", "s", "view", "projects", "src"):
        (root / part).mkdir()
    setup(root)
    cfg = root / "config.json"
    put(cfg, json.dumps(config(root)) + "\n")
    stderr = open(root / "daemon.stderr", "w+b")
    daemon = subprocess.Popen([str(BINARY), "daemon", "-config", str(cfg)], stdout=subprocess.DEVNULL, stderr=stderr)
    try:
        control = root / "s" / "control.sock"
        try:
            wait_socket(control, daemon)
        except RuntimeError as error:
            stderr.flush()
            stderr.seek(0)
            raise RuntimeError(str(error) + "; stderr: " + stderr.read().decode()) from error
        # The listener first exposes the scheduler-dependent "starting" text.
        # For the retry case record only Go's deterministic failed-attempt state.
        before = request(control, root)
        if repair is not None:
            for _ in range(1000):
                before = request(control, root)
                if before["reply"].get("exit") == 75 and ": store recovery:" in before["reply"].get("error", ""):
                    break
                time.sleep(0.005)
            else:
                raise RuntimeError("Go daemon did not reach deterministic not-serving state")
        after = None
        if repair is not None:
            repair(root)
            for _ in range(1000):
                after = request(root / "s" / "control.sock", root)
                if after["reply"].get("exit") == 0:
                    break
                time.sleep(0.005)
            else:
                raise RuntimeError("Go daemon did not open start gate after repair")
        daemon_stderr = stderr.read().decode()
        return {"before": before, "after": after, "daemon_stderr": daemon_stderr}
    finally:
        daemon.terminate()
        daemon.wait()
        stderr.close()


def future(root):
    put(root / "state" / "format_version", "2\n")


def broken_store(root):
    (root / "root").write_text("not a directory\n")


def repair_store(root):
    (root / "root").unlink()
    (root / "root").mkdir()


parser = argparse.ArgumentParser()
parser.add_argument("--out", type=pathlib.Path, default=REPO / "tests" / "protocol" / "startgate")
parser.add_argument("--work", type=pathlib.Path, required=True)
args = parser.parse_args()
WORK = args.work
BINARY = WORK / "workspaced"
shutil.rmtree(WORK, ignore_errors=True)
WORK.mkdir(parents=True)
try:
    subprocess.run(["go", "build", "-tags", "testhooks", "-o", str(BINARY), "./cmd/workspaced"], cwd=REPO,
                   env=os.environ | {"GO111MODULE": "on"}, check=True)
    args.out.mkdir(parents=True, exist_ok=True)
    for name, setup, repair in (("state-format", future, None), ("start-gate", broken_store, repair_store)):
        (args.out / f"{name}.json").write_text(json.dumps(normalize(record_case(name, setup, repair)), indent=2, sort_keys=True) + "\n")
finally:
    shutil.rmtree(WORK, ignore_errors=True)

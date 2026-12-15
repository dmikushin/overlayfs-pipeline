#!/usr/bin/env python3
"""Record transient-reaper logger output from Go's workspaced daemon.

The recorder builds cmd/workspaced from this checkout, makes a private fixture,
and keeps the daemon stderr and fixture root beneath --out.  It intentionally
does not attempt a C++ comparison: the resulting reaper records are the Go
oracle for cpp/tests/daemon_recovery_test.cpp.
"""
import argparse
import json
import os
import pathlib
import shutil
import signal
import subprocess
import sys
import time


def wait_for(path: pathlib.Path, proc: subprocess.Popen[str]) -> None:
    for _ in range(400):
        if path.exists():
            return
        if proc.poll() is not None:
            raise RuntimeError(f"workspaced exited {proc.returncode}")
        time.sleep(0.005)
    raise RuntimeError(f"workspaced did not create {path}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", type=pathlib.Path, required=True)
    args = parser.parse_args()
    repo = pathlib.Path(__file__).resolve().parents[1]
    out = args.out.resolve()
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    for name in ("root", "state", "view", "projects", "socket"):
        (out / name).mkdir()
    control = out / "socket" / "control.sock"
    config = {
        "root": str(out / "root"), "state": str(out / "state"),
        "view": str(out / "view"), "projects": str(out / "projects"),
        "socket": str(out / "socket" / "plugin.sock"), "control": str(control),
        "log_file": str(out / "audit.jsonl"), "log_max_bytes": 4096,
        "log_keep": 4, "checkpoint_depth": 2, "maintenance_every": 1,
        "lock_timeout_seconds": 1, "publication_wait_seconds": 1,
        "sweep_timeout_seconds": 1, "reap_interval_seconds": 1,
        "request_timeout_seconds": 1, "cleanup_timeout_seconds": 1,
        "max_clients": 1, "max_clients_per_uid": 1, "min_free_bytes": 0,
        "max_backend_bytes": 0, "user_quota": "off", "project_paths": [str(out)],
    }
    config_path = out / "config.json"
    config_path.write_text(json.dumps(config) + "\n")
    binary = out / "workspaced"
    build_env = os.environ | {"GO111MODULE": "on"}
    subprocess.run(["go", "build", "-o", str(binary), "./cmd/workspaced"], cwd=repo, env=build_env, check=True)
    with (out / "daemon.stderr").open("w") as stderr:
        proc = subprocess.Popen([str(binary), "daemon", "-config", str(config_path)], cwd=repo,
                                stdout=subprocess.DEVNULL, stderr=stderr, text=True)
        try:
            wait_for(control, proc)
            # One complete interval gives Go's initial reaper kick and its ticker
            # an opportunity to write their own `reaper: run finished` records.
            time.sleep(2)
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                proc.wait()
    print(out / "daemon.stderr")
    return 0


if __name__ == "__main__":
    sys.exit(main())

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
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        if path.exists():
            return
        if proc.poll() is not None:
            raise RuntimeError(f"workspaced exited {proc.returncode}")
        time.sleep(0.05)
    raise RuntimeError(f"workspaced did not create {path} within 60 s")


def reaper_lines(stderr: pathlib.Path) -> list[str]:
    return [line for line in stderr.read_text().splitlines() if "reaper: run finished" in line]


def wait_for_reaper_runs(stderr: pathlib.Path, proc: subprocess.Popen[str], expected: int) -> list[str]:
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        lines = reaper_lines(stderr)
        if len(lines) >= expected:
            return lines
        if proc.poll() is not None:
            raise RuntimeError(f"workspaced exited {proc.returncode} before reaper run {expected}")
        time.sleep(0.05)
    raise RuntimeError(f"workspaced did not log reaper run {expected} within 60 s")


def request_status(client: pathlib.Path, control: pathlib.Path, repo: pathlib.Path,
                   env: dict[str, str], proc: subprocess.Popen[str]) -> None:
    deadline = time.monotonic() + 60
    last = ""
    while time.monotonic() < deadline:
        request = subprocess.run(
            [str(client), "status"], cwd=repo,
            env=env | {"BUILD_SNAPSHOTTER_CONTROL": str(control)},
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True,
        )
        if request.returncode == 0:
            return
        last = request.stderr
        if proc.poll() is not None:
            raise RuntimeError(f"workspaced exited {proc.returncode}: {last}")
        time.sleep(0.05)
    raise RuntimeError(f"status did not succeed within 60 s: {last}")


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
    client = out / "workspace"
    build_env = os.environ | {"GO111MODULE": "on"}
    subprocess.run(["go", "build", "-o", str(binary), "./cmd/workspaced"], cwd=repo, env=build_env, check=True)
    subprocess.run(["go", "build", "-o", str(client), "./cmd/workspace"], cwd=repo, env=build_env, check=True)
    with (out / "daemon.stderr").open("w") as stderr:
        proc = subprocess.Popen([str(binary), "daemon", "-config", str(config_path)], cwd=repo,
                                stdout=subprocess.DEVNULL, stderr=stderr, text=True)
        try:
            wait_for(control, proc)
            # The start kick and ticker are two of Go's three triggers.  The
            # control request supplies the third after the first run completes.
            inj = repo / "inject"
            def sh(op, name):
                r = subprocess.run([str(inj), str(out / "root"), op, name], capture_output=True, text=True)
                return r.stdout.strip()
            start = wait_for_reaper_runs(out / "daemon.stderr", proc, 1)
            print("run1", start[0][-60:])
            print("add_b", sh("add", "ckpt-" + "b" * 32))
            request_status(client, control, repo, build_env, proc)
            mid = wait_for_reaper_runs(out / "daemon.stderr", proc, 3)
            print("stat_b_after3", sh("stat", "ckpt-" + "b" * 32))
            print("add_c", sh("add", "arch-" + "c" * 32))
            n = len(reaper_lines(out / "daemon.stderr"))
            later = wait_for_reaper_runs(out / "daemon.stderr", proc, n + 3)
            print("stat_c_after3more", sh("stat", "arch-" + "c" * 32))
            for l in later:
                print(l.split("level=INFO")[0], l.split("pid=")[-1])
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                proc.wait()
    print(out / "reaper.json")
    print(out / "daemon.stderr")
    return 0


if __name__ == "__main__":
    sys.exit(main())

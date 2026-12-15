#!/usr/bin/env python3
"""Record Go's transient-reaper scenario as tests/protocol/reaper.golden."""
import argparse
import json
import os
import pathlib
import re
import shutil
import signal
import subprocess
import sys
import time


START = "build-" + "a" * 32
REQUEST = "ckpt-" + "b" * 32
INTERVAL = "arch-" + "c" * 32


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
    return [line for line in stderr.read_text().splitlines() if "msg=\"reaper:" in line]


def wait_for_removal(stderr: pathlib.Path, proc: subprocess.Popen[str], name: str) -> None:
    deadline = time.monotonic() + 60
    needle = f'snapshot={name}'
    while time.monotonic() < deadline:
        if needle in stderr.read_text():
            return
        if proc.poll() is not None:
            raise RuntimeError(f"workspaced exited {proc.returncode} before removing {name}")
        time.sleep(0.05)
    raise RuntimeError(f"workspaced did not remove {name} within 60 s")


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


def inject(helper: pathlib.Path, root: pathlib.Path, operation: str, name: str) -> None:
    result = subprocess.run([str(helper), str(root), operation, name], capture_output=True, text=True)
    if result.returncode != 0:
        raise RuntimeError(f"inject {operation} {name}: {result.stderr.strip()}")


def golden(lines: list[str]) -> str:
    records: list[str] = []
    for line in lines:
        if 'msg="reaper: removed abandoned transient snapshot"' in line:
            snapshot = re.search(r" snapshot=([^ ]+)$", line)
            if snapshot is not None:
                records.append("time=<time> level=INFO msg=reaper-removed " + snapshot.group(0).strip())
        elif 'msg="reaper: run finished"' in line and "removed=1 " in line:
            counts = re.search(r" snapshots=([0-9]+) removed=([0-9]+) seconds=([^ ]+)$", line)
            if counts is not None:
                records.append("time=<time> level=INFO msg=reaper-finished snapshots=" + counts.group(1) +
                               " removed=" + counts.group(2) + " seconds=<seconds>")
    return "\n".join(records) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", type=pathlib.Path, required=True)
    parser.add_argument("--golden", type=pathlib.Path)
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
        "max_clients": 2, "max_clients_per_uid": 2, "min_free_bytes": 0,
        "max_backend_bytes": 0, "user_quota": "off", "project_paths": [str(out)],
    }
    config_path = out / "config.json"
    config_path.write_text(json.dumps(config) + "\n")
    binary, client, helper = out / "workspaced", out / "workspace", out / "reaper_inject"
    build_env = os.environ | {"GO111MODULE": "on"}
    subprocess.run(["go", "build", "-o", str(binary), "./cmd/workspaced"], cwd=repo, env=build_env, check=True)
    subprocess.run(["go", "build", "-o", str(client), "./cmd/workspace"], cwd=repo, env=build_env, check=True)
    subprocess.run(["go", "build", "-o", str(helper), "./tests/reaper_inject.go"], cwd=repo, env=build_env, check=True)
    inject(helper, out / "root", "add", START)
    with (out / "daemon.stderr").open("w") as stderr:
        proc = subprocess.Popen([str(binary), "daemon", "-config", str(config_path)], cwd=repo,
                                stdout=subprocess.DEVNULL, stderr=stderr, text=True)
        try:
            wait_for(control, proc)
            wait_for_removal(out / "daemon.stderr", proc, START)
            inject(helper, out / "root", "add", REQUEST)
            request_status(client, control, repo, build_env, proc)
            wait_for_removal(out / "daemon.stderr", proc, REQUEST)
            # Drain the interval that can race the request kick before creating
            # the fixture whose removal proves a later interval pass.
            time.sleep(2.2)
            inject(helper, out / "root", "add", INTERVAL)
            wait_for_removal(out / "daemon.stderr", proc, INTERVAL)
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                proc.wait()
    value = golden(reaper_lines(out / "daemon.stderr"))
    if value.count("msg=reaper-removed") != 3:
        raise RuntimeError(f"unexpected reaper record sequence:\n{value}")
    golden_path = args.golden or repo / "tests" / "protocol" / "reaper.golden"
    golden_path.write_text(value)
    print(golden_path)
    print(out / "daemon.stderr")
    return 0


if __name__ == "__main__":
    sys.exit(main())

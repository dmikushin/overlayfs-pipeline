#!/usr/bin/env python3
"""Compare the real Go and C++ daemon folder-pass child via /proc."""
import argparse
import json
import os
import pathlib
import signal
import subprocess
import sys
import time


def write_config(base: pathlib.Path) -> tuple[pathlib.Path, pathlib.Path]:
    for name in ("root", "state", "view", "projects", "socket"):
        (base / name).mkdir(parents=True, exist_ok=True)
    (base / "state" / "folders").mkdir()
    # Go's runFolderPass launches because a .json record exists; tick itself
    # intentionally refuses this pre-format record, giving a deterministic log.
    (base / "state" / "folders" / "pass.json").write_text("{}\n")
    control = base / "socket" / "control.sock"
    config = base / "config.json"
    config.write_text(json.dumps({
        "root": str(base / "root"), "state": str(base / "state"), "view": str(base / "view"),
        "projects": str(base / "projects"), "socket": str(base / "socket" / "plugin.sock"),
        "control": str(control), "log_file": str(base / "audit.jsonl"), "log_max_bytes": 4096,
        "log_keep": 2, "checkpoint_depth": 2, "maintenance_every": 1, "lock_timeout_seconds": 1,
        "publication_wait_seconds": 1, "sweep_timeout_seconds": 1, "reap_interval_seconds": 60,
        "request_timeout_seconds": 1, "cleanup_timeout_seconds": 1, "max_clients": 2,
        "max_clients_per_uid": 2, "min_free_bytes": 0, "max_backend_bytes": 0, "user_quota": "off",
        "project_paths": [str(base)]}) + "\n")
    return config, control


def child_snapshot(daemon: int) -> list[dict]:
    out = []
    for item in pathlib.Path("/proc").iterdir():
        if not item.name.isdigit(): continue
        try:
            status = (item / "status").read_text()
            ppid = int(next(x.split()[1] for x in status.splitlines() if x.startswith("PPid:")))
            if ppid != daemon: continue
            cmd = (item / "cmdline").read_bytes().rstrip(b"\0").decode().split("\0")
            if len(cmd) > 1 and cmd[1] == "folder":
                env = (item / "environ").read_bytes().decode().split("\0")
                out.append({"argv": cmd[1:], "test_env": next((x for x in env if x.startswith("FOLDER_PASS_TEST_ENV=")), "absent")})
        except (FileNotFoundError, PermissionError, StopIteration):
            pass
    return out


def run(label: str, binary: pathlib.Path, out: pathlib.Path, repo: pathlib.Path) -> dict:
    base = out / label
    if base.exists():
        import shutil
        shutil.rmtree(base)
    config, control = write_config(base)
    stderr_path = base / "daemon.stderr"
    with stderr_path.open("wb") as stderr:
        proc = subprocess.Popen([str(binary), "daemon", "-config", str(config)], cwd=repo,
                                stdout=subprocess.DEVNULL, stderr=stderr,
                                env=os.environ | {"FOLDER_PASS_TEST_ENV": "kept"})
        seen = []
        # This host's real Go daemon first performs store startup before it starts
        # maintenance; a measured cold start is about 6 seconds.
        deadline = time.monotonic() + 15
        try:
            while time.monotonic() < deadline:
                seen += child_snapshot(proc.pid)
                log = stderr_path.read_text() if stderr_path.exists() else ""
                if control.exists() and "folder pass failed; retried next period" in log:
                    break
                if proc.poll() is not None: raise RuntimeError(f"{label} daemon exited {proc.returncode}: {log}")
                time.sleep(.01)
            else: raise RuntimeError(f"{label} folder pass did not finish within 6 seconds")
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                proc.wait()
    logs = [line for line in stderr_path.read_text().splitlines() if "folder pass failed; retried next period" in line]
    return {"children": seen, "logs": logs}


def normalize(value: dict) -> dict:
    # Paths, timestamps, request and daemon identities are per-run values.
    import re
    return {"children": value["children"], "logs": [
        re.sub(r"time=[^ ]+|invocation=[^ ]+|pid=[0-9]+|request=[0-9a-f]+|/[^ ]+/(go|cpp)/", "<volatile>", line)
        for line in value["logs"]]}


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--repo", type=pathlib.Path, required=True)
    p.add_argument("--cpp", type=pathlib.Path, required=True)
    p.add_argument("--out", type=pathlib.Path, required=True)
    a = p.parse_args(); a.out.mkdir(parents=True, exist_ok=True)
    go = a.out / "workspaced-go"
    subprocess.run(["go", "build", "-o", str(go), "./cmd/workspaced"], cwd=a.repo,
                   env=os.environ | {"GO111MODULE": "on"}, check=True)
    result = {"go": run("go", go, a.out, a.repo), "cpp": run("cpp", a.cpp, a.out, a.repo)}
    (a.out / "result.json").write_text(json.dumps(result, sort_keys=True) + "\n")
    if normalize(result["go"]) != normalize(result["cpp"]): raise RuntimeError(json.dumps(result, indent=2))
    return 0

if __name__ == "__main__": sys.exit(main())

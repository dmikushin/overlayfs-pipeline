#!/usr/bin/env python3
"""Record Go workspaced remove request-child behavior into deterministic goldens.

The recorder builds cmd/workspaced from this checkout, creates one fresh snapshot
store per case, serves that store with the Go plugin, and runs the operator form
with BUILD_SNAPSHOTTER_REQUEST set exactly as the C++ request child receives it.
Volatile slog time/invocation/pid and fixture paths are folded before recording.
"""

import argparse
import fcntl
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

REQUEST = "0123456789ab"
ROOT = Path(__file__).resolve().parents[1]


def fold(text: str, fixture: Path) -> str:
    text = text.replace(str(fixture), "<fixture>")
    text = re.sub(r"held by pids [0-9]+", "held by pids <holder-pid>", text)
    for key, replacement in (("time=", "time=<time>"), ("invocation=", "invocation=<invocation>"), ("pid=", "pid=<pid>")):
        start = 0
        while (at := text.find(key, start)) >= 0:
            end = text.find(" ", at)
            if end < 0:
                end = len(text)
            text = text[:at] + replacement + text[end:]
            start = at + len(replacement)
    return text


def config(fixture: Path) -> dict:
    return {
        "root": str(fixture / "root"), "socket": str(fixture / "run" / "plugin.sock"),
        "state": str(fixture / "state"), "view": str(fixture / "view"),
        "log_file": str(fixture / "audit.jsonl"), "projects": str(fixture / "projects"),
        "project_paths": [str(fixture / "src")], "control": str(fixture / "run" / "control.sock"),
        "lock_timeout_seconds": 1, "sweep_timeout_seconds": 60, "log_max_bytes": 4096,
        "log_keep": 1, "checkpoint_depth": 2, "user_quota": "off", "maintenance_every": 1,
        "publication_wait_seconds": 1, "max_clients": 1, "reap_interval_seconds": 1,
        "request_timeout_seconds": 5, "cleanup_timeout_seconds": 2,
    }


def write_fixture(fixture: Path, name: str, lease: bool) -> Path:
    cfg = config(fixture)
    for path in (fixture / "root" / "snapshots" / "1" / "fs", fixture / "root" / "snapshots" / "1" / "work",
                 fixture / "state", fixture / "run", fixture / "view", fixture / "projects", fixture / "src"):
        path.mkdir(parents=True, exist_ok=True)
    (fixture / "root" / "metadata.db").write_text(json.dumps({"version": 1, "next": 1, "snaps": [{
        "id": "1", "name": name, "parent": "", "kind": "committed", "size": 0, "inodes": 0,
        "created": 0, "updated": 0,
    }]}) + "\n")
    (fixture / "state" / "format_version").write_text("1\n")
    (fixture / "config.json").write_text(json.dumps(cfg) + "\n")
    if lease:
        leases = fixture / "state" / "leases"
        leases.mkdir()
        (leases / f"{name}.lease").write_text("")
    return fixture / "config.json"


def state(fixture: Path, name: str) -> dict:
    doc = json.loads((fixture / "root" / "metadata.db").read_text())
    lease = fixture / "state" / "leases" / f"{name}.lease"
    audit = fixture / "audit.jsonl"
    records = []
    if audit.exists():
        for line in audit.read_text().splitlines():
            record = json.loads(line)
            if record.get("request") != REQUEST:
                continue
            # Keep pid numeric while masking its volatile value: a string pid is
            # a different slog JSON record and must fail the C++ comparison.
            for key, replacement in (("time", "<time>"), ("invocation", "<invocation>"), ("pid", 0)):
                if key in record:
                    record[key] = replacement
            records.append(json.dumps(record, separators=(",", ":")) + "\n")
    return {
        "snapshots": sorted(x["name"] for x in doc["snaps"]),
        "lease_exists": lease.exists(),
        "audit": fold("".join(records), fixture),
    }


def start_serve(binary: Path, cfg: Path, fixture: Path) -> subprocess.Popen:
    log = open(fixture / "serve.log", "wb")
    process = subprocess.Popen([binary, "serve", "-config", cfg], stdout=log, stderr=subprocess.STDOUT)
    socket = config(fixture)["socket"]
    for _ in range(100):
        if os.path.exists(socket):
            return process
        if process.poll() is not None:
            raise RuntimeError((fixture / "serve.log").read_text())
        time.sleep(0.01)
    raise RuntimeError("Go serve did not create plugin socket")


def stop(process: subprocess.Popen) -> None:
    process.terminate()
    process.wait()


def command(binary: Path, cfg: Path, argv: list[str], fixture: Path, env_cfg: Path | None = None) -> dict:
    env = {"PATH": "/usr/bin:/bin", "BUILD_SNAPSHOTTER_REQUEST": REQUEST,
           "BUILD_SNAPSHOTTER_CONFIG": str(env_cfg if env_cfg is not None else cfg)}
    result = subprocess.run([binary, "remove", *argv], env=env, text=True, capture_output=True)
    return {"exit": result.returncode, "stdout": fold(result.stdout, fixture), "stderr": fold(result.stderr, fixture)}


def record_case(binary: Path, output: Path, case: str) -> None:
    with tempfile.TemporaryDirectory(prefix="rmcmd-go-", dir=output.parent) as temp:
        fixture = Path(temp)
        name = "free"
        lease = case == "leased"
        cfg = write_fixture(fixture, name, lease)
        held = None
        serve = None
        try:
            if lease:
                held = open(fixture / "state" / "leases" / "free.lease", "r+")
                fcntl.flock(held, fcntl.LOCK_SH | fcntl.LOCK_NB)
            if case not in {"bad-flags", "help", "config-override"}:
                serve = start_serve(binary, cfg, fixture)
            args = {
                "dry-run": ["free"], "apply": ["-apply", "free"], "leased": ["-apply", "free"],
                "unknown": ["missing"], "bad-flags": ["-bad", "free"],
                "positional-after-flag": ["free", "-apply"], "help": ["-h"],
                "apply-false": ["-apply=false", "free"], "double-apply": ["--apply", "free"],
                "config-override": ["-config", str(fixture / "missing-config.json"), "free"],
                "apply-invalid": ["-apply=maybe", "free"], "double-unknown": ["--bad", "free"],
                "double-help": ["--h"], "apply-true": ["-apply=TRUE", "free"],
                "apply-zero": ["-apply=0", "free"], "stop-after-positional": ["free", "--bad"],
            }[case]
            result = command(binary, cfg, args, fixture)
            result["state"] = state(fixture, name)
        finally:
            if serve is not None:
                stop(serve)
            if held is not None:
                held.close()
        (output / f"{case}.json").write_text(json.dumps(result, indent=2, sort_keys=True) + "\n")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", type=Path, default=ROOT / "tests" / "goldens" / "remove")
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    scratch = Path(os.environ.get("OVERLAYFS_PIPELINE_SCRATCH", str(ROOT / ".scratch"))) / "rmcmd-recorder"
    scratch.mkdir(parents=True, exist_ok=True)
    binary = scratch / "workspaced"
    subprocess.run(["go", "build", "-o", binary, "./cmd/workspaced"], cwd=ROOT, env={**os.environ, "GO111MODULE": "on"}, check=True)
    for case in ("dry-run", "apply", "leased", "unknown", "bad-flags", "positional-after-flag", "help",
                 "apply-false", "double-apply", "config-override", "apply-invalid", "double-unknown",
                 "double-help", "apply-true", "apply-zero", "stop-after-positional"):
        record_case(binary, args.output, case)


if __name__ == "__main__":
    main()

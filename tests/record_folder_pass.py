#!/usr/bin/env python3
"""Record daemon folder-pass execs through strace, not timing-sensitive procfs.

Go has a fixed 60-second folderTickPeriod; it exposes no folder-interval config
knob.  This recorder therefore captures its immediate start pass.  The C++
FolderPass unit deterministically captures the periodic wait and the coalesced
non-ls-reply kick without waiting for that real 60-second period.
"""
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


def config(base):
    for part in ("root", "state/folders", "view", "projects", "socket", "src"):
        (base / part).mkdir(parents=True, exist_ok=True)
    (base / "state/folders/pass.json").write_text("{}\n")
    path = base / "config.json"
    path.write_text(json.dumps({
        "root": str(base / "root"), "state": str(base / "state"), "view": str(base / "view"),
        "projects": str(base / "projects"), "project_paths": [str(base / "src")],
        "socket": str(base / "socket/plugin.sock"), "control": str(base / "socket/control.sock"),
        "log_file": str(base / "audit.jsonl"), "log_max_bytes": 4096, "log_keep": 2,
        "checkpoint_depth": 2, "maintenance_every": 1, "lock_timeout_seconds": 1,
        "publication_wait_seconds": 1, "sweep_timeout_seconds": 1, "reap_interval_seconds": 60,
        "request_timeout_seconds": 1, "cleanup_timeout_seconds": 1, "max_clients": 2,
        "max_clients_per_uid": 2, "min_free_bytes": 0, "max_backend_bytes": 0,
        "user_quota": "off"}) + "\n")
    return path


def daemon_pid(binary):
    for entry in pathlib.Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        try:
            if (entry / "cmdline").read_bytes().rstrip(b"\0").decode().split("\0")[:1] == [str(binary)]:
                return int(entry.name)
        except (FileNotFoundError, PermissionError, UnicodeDecodeError):
            pass
    return None


def record(label, binary, output, repo):
    base = output / label
    shutil.rmtree(base, ignore_errors=True)
    base.mkdir(parents=True)
    cfg = config(base)
    trace, log = base / "execve.strace", base / "daemon.stderr"
    command = [str(binary), "daemon", "-config", str(cfg)] if label == "go" else [
        str(binary), "--control", str(base / "socket/control.sock"), "--config", str(cfg)]
    with log.open("wb") as err:
        traced = subprocess.Popen(["systemd-run", "--user", "--scope", "--quiet", "--property=Delegate=yes",
                                   "strace", "-f", "-e", "trace=execve", "-s", "4096", "-v", "-o", str(trace), *command],
                                  cwd=repo, stdout=subprocess.DEVNULL, stderr=err,
                                  env=os.environ | {"FOLDER_PASS_TEST_ENV": "kept"})
        deadline = time.monotonic() + 5
        daemon = None
        while time.monotonic() < deadline:
            daemon = daemon_pid(binary)
            if daemon is not None and trace.exists() and '"folder", "-config"' in trace.read_text(errors="replace"):
                break
            if traced.poll() is not None:
                raise RuntimeError(f"{label} tracer exited {traced.returncode}")
            time.sleep(.01)
        if daemon is None:
            raise RuntimeError(f"{label} daemon did not start in 5 seconds")
        if not trace.exists() or '"folder", "-config"' not in trace.read_text(errors="replace"):
            os.kill(daemon, signal.SIGTERM)
            traced.wait()
            raise RuntimeError(f"{label} start pass not traced in 5 seconds")
        os.kill(daemon, signal.SIGTERM)
        traced.wait()
    calls = []
    pattern = re.compile(r'execve\("[^"]+", \[(.*?)\], \[(.*?)\]\) = ', re.S)
    for argv, env in pattern.findall(trace.read_text()):
        words = re.findall(r'"((?:\\.|[^"\\])*)"', argv)
        if words[1:] == ["folder", "-config", str(cfg), "-op", "tick"]:
            pairs = re.findall(r'"((?:\\.|[^"\\])*)"', env)
            calls.append({"argv": words[1:], "env": sorted(pairs)})
    if not calls:
        raise RuntimeError(f"{label} trace has no folder tick exec")
    lines = [line for line in log.read_text().splitlines() if "folder pass failed; retried next period" in line]
    return {"trigger": "start", "order": 0, "argv": calls[0]["argv"], "env": calls[0]["env"], "logs": lines}


def stable(value):
    value = json.loads(json.dumps(value))
    value["argv"][2] = "<config>"
    value["env"] = sorted(item.split("=", 1)[0] for item in value["env"])
    value["logs"] = ["folder pass failed; retried next period" for _ in value["logs"]]
    return value


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--repo", type=pathlib.Path, required=True)
    p.add_argument("--cpp", type=pathlib.Path, required=True)
    p.add_argument("--out", type=pathlib.Path, required=True)
    p.add_argument("--golden", type=pathlib.Path, required=True)
    a = p.parse_args(); a.out.mkdir(parents=True, exist_ok=True)
    go = a.out / "workspaced-go"
    subprocess.run(["go", "build", "-o", str(go), "./cmd/workspaced"], cwd=a.repo,
                   env=os.environ | {"GO111MODULE": "on"}, check=True)
    result = {"go": record("go", go, a.out, a.repo), "cpp": record("cpp", a.cpp, a.out, a.repo)}
    expected = stable(result["go"])
    if stable(result["cpp"]) != expected:
        raise RuntimeError(json.dumps({"go": expected, "cpp": stable(result["cpp"])}, indent=2))
    a.golden.write_text(json.dumps(expected, indent=2, sort_keys=True) + "\n")


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Record Go folder request-child refusals on a socket-free fixture."""
import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess


def clean(text: str) -> str:
    return re.sub(r"time=[^ ]+", "time=<time>", text)


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", type=pathlib.Path, required=True)
    parser.add_argument("--golden", type=pathlib.Path, required=True)
    args = parser.parse_args()
    repo = pathlib.Path(__file__).resolve().parents[1]
    out = args.out.resolve()
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    state = out / "state"
    state.mkdir()
    (state / "format_version").write_text("1\n")
    config = out / "config.json"
    config.write_text(json.dumps({"root": str(out / "root"), "state": str(state), "view": str(out / "view"), "projects": str(out / "projects"), "socket": str(out / "socket"), "control": str(out / "control.sock"), "log_file": str(out / "audit.jsonl"), "log_max_bytes": 4096, "log_keep": 1, "checkpoint_depth": 2, "maintenance_every": 1, "lock_timeout_seconds": 1, "publication_wait_seconds": 1, "sweep_timeout_seconds": 1, "reap_interval_seconds": 1, "request_timeout_seconds": 1, "cleanup_timeout_seconds": 1, "max_clients": 1, "user_quota": "off", "project_paths": ["/source"]}) + "\n")
    binary = out / "workspaced"
    env = os.environ | {"GO111MODULE": "on"}
    subprocess.run(["go", "build", "-o", str(binary), "./cmd/workspaced"], cwd=repo, env=env, check=True)
    projects = out / "projects"
    projects.mkdir()
    (projects / "p.json").write_text(json.dumps({"file": "version: 1\nproject: p\npath: /source/p\n", "epoch": 1, "down": False, "kind": "overlay"}) + "\n")
    folder_dir = state / "folders"
    folder_dir.mkdir()
    record = {"project": "p", "owner_gid": os.getegid(), "kind": "overlay", "generation": "", "lowers": [], "view": "", "views": 0, "mount": "", "parent": "", "path_in_container": "", "store": "", "max_upper_bytes": 0, "trash_max_bytes": 0, "created": "", "git": None}
    (folder_dir / "leased.json").write_text(json.dumps(record | {"id": "leased", "owner_uid": os.geteuid()}) + "\n")
    (folder_dir / "foreign.json").write_text(json.dumps(record | {"id": "foreign", "owner_uid": os.geteuid() + 1}) + "\n")
    cases = {
        "status-missing": ["-op", "status", "-id", "missing"],
        "lease-no-pid": ["-op", "lease", "-id", "missing"],
        "lease-acquire": ["-op", "lease", "-id", "leased", "-pid", str(os.getpid()), "-label", "go-holder"],
        "lease-missing-holder": ["-op", "lease", "-id", "leased", "-pid", "999999999"],
        "unlease-missing": ["-op", "unlease", "-id", "missing"],
        "unlease-live": ["-op", "unlease", "-id", "leased", "-pid", str(os.getpid())],
        "create-bad-id": ["-op", "create", "-project", "p", "-id", "Bad_Name"],
        "create-exists": ["-op", "create", "-project", "p", "-id", "leased"],
        "release-missing": ["-op", "release", "-id", "missing"],
        "release-wrong-owner": ["-op", "release", "-id", "foreign"],
        "release-live-lease": ["-op", "release", "-id", "leased"],
        "recover-empty": ["-op", "recover"],
        "recover-peer-refused": ["-op", "recover", "-id", "peer"],
        "undelete-missing-id": ["-op", "undelete"],
        "undelete-bad-path": ["-op", "undelete", "-id", "missing", "/absolute"],
        "undelete-missing": ["-op", "undelete", "-id", "missing"],
        "undelete-wrong-owner": ["-op", "undelete", "-id", "foreign"],
        "rechain-missing": ["-op", "rechain", "-id", "missing", "-base", "a" * 40],
        "rechain-wrong-owner": ["-op", "rechain", "-id", "foreign", "-base", "a" * 40],
    }
    lines = []
    for name, command in cases.items():
        case_env = env | ({"BUILD_SNAPSHOTTER_PEER_PID": str(os.getpid()), "BUILD_SNAPSHOTTER_PEER_UID": str(os.geteuid() + 2)} if name in {"release-wrong-owner", "recover-peer-refused", "undelete-wrong-owner", "rechain-wrong-owner"} else {})
        result = subprocess.run([str(binary), "folder", "-config", str(config), *command], cwd=repo, env=case_env, text=True, capture_output=True)
        lines.append(f"[{name}]\nexit={result.returncode}\nstdout={result.stdout!r}\nstderr={clean(result.stderr)!r}\n")
    args.golden.write_text("\n".join(lines))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Record Go folder request-child refusals on a socket-free fixture."""
import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess


def clean(text: str, fixture: pathlib.Path | None = None) -> str:
    if fixture:
        text = text.replace(str(fixture), "<fixture>")
    text = re.sub(r"time=[^ ]+", "time=<time>", text)
    text = re.sub(r'"time":"[^"]+"', '"time":"<time>"', text)
    text = re.sub(r"\b(?:request|invocation)=[0-9a-f]+", lambda m: m.group(0).split("=", 1)[0] + "=<id>", text)
    text = re.sub(r'"(?:request|invocation)":"[0-9a-f]+"', lambda m: '"' + m.group(0).split('"', 2)[1] + '":"<id>"', text)
    text = re.sub(r"\b(?:pid|holder_pid|holder_uid|by_pid)=[0-9]+", lambda m: m.group(0).split("=", 1)[0] + "=<pid>", text)
    text = re.sub(r'"(?:pid|holder_pid|holder_uid|by_pid|start)":-?[0-9]+', lambda m: '"' + m.group(0).split('"', 2)[1] + '":<pid>', text)
    text = re.sub(r'"renewed":"[^"]+"', '"renewed":"<time>"', text)
    text = re.sub(r"\bpid [0-9]+", "pid <pid>", text)
    text = re.sub(r"\(uid [0-9]+", "(uid <pid>", text)
    text = re.sub(r"uid [0-9]+\)", "uid <pid>)", text)
    text = re.sub(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d+)?Z", "<time>", text)
    return text


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", type=pathlib.Path, required=True)
    parser.add_argument("--golden", type=pathlib.Path, required=True)
    parser.add_argument("--binary", type=pathlib.Path)
    parser.add_argument("--expected", type=pathlib.Path)
    args = parser.parse_args()
    repo = pathlib.Path(__file__).resolve().parents[1]
    out = args.out.resolve()
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    env = os.environ | {"GO111MODULE": "on"}
    if args.binary:
        binary = args.binary.resolve()
    else:
        binary = out / "workspaced"
        subprocess.run(["go", "build", "-o", str(binary), "./cmd/workspaced"], cwd=repo, env=env, check=True)

    # Every invocation receives its own state and audit file.  None of these
    # cases reaches folderRelease's systemd remove unit: each fails or returns
    # before that hand-off in Go.
    pid = str(os.getpid())
    cases = [
        ("status-missing", ["-op", "status", "-id", "missing"], {}, False),
        ("pid-not-int", ["-op", "lease", "-id", "leased", "-pid", "abc"], {}, False),
        ("pid-trailing", ["-op", "lease", "-id", "leased", "-pid", "12abc"], {}, False),
        ("json-bad-bool", ["-op", "ls", "-json=maybe"], {}, False),
        ("unknown-flag", ["-op", "lease", "-id", "leased", "-bogus", "1"], {}, False),
        ("lease-missing-id", ["-op", "lease", "-pid", pid], {}, False),
        ("unknown-op", ["-op", "frobnicate", "-id", "leased"], {}, False),
        ("unknown-op-peer", ["-op", "shadow", "-id", "leased"], {"BUILD_SNAPSHOTTER_PEER_PID": pid, "BUILD_SNAPSHOTTER_PEER_UID": str(os.geteuid())}, False),
        ("empty-id-status", ["-op", "status", "-id", ""], {}, False),
        ("id-dotdot", ["-op", "lease", "-id", "../x", "-pid", pid], {}, False),
        ("id-slash-unlease", ["-op", "unlease", "-id", "a/b"], {}, False),
        ("rechain-empty-id", ["-op", "rechain", "-base", "a" * 40], {}, False),
        ("lease-other-uid", ["-op", "lease", "-id", "leased", "-pid", pid], {"BUILD_SNAPSHOTTER_PEER_PID": pid, "BUILD_SNAPSHOTTER_PEER_UID": str(os.geteuid() + 1)}, False),
        ("lease-holder-not-callers", ["-op", "lease", "-id", "foreign", "-pid", "1"], {"BUILD_SNAPSHOTTER_PEER_PID": pid, "BUILD_SNAPSHOTTER_PEER_UID": str(os.geteuid() + 1)}, False),
        ("lease-conflict", ["-op", "lease", "-id", "leased", "-pid", "1", "-label", "x"], {}, True),
        ("lease-renew", ["-op", "lease", "-id", "leased", "-pid", pid], {}, True),
        ("lease-fresh-nolabel", ["-op", "lease", "-id", "leased", "-pid", pid], {}, False),
        ("lease-json", ["-op", "lease", "-id", "leased", "-pid", pid, "-json"], {}, False),
        ("unlease-none", ["-op", "unlease", "-id", "leased"], {}, False),
        ("unlease-wrong-pid-peer", ["-op", "unlease", "-id", "leased", "-pid", "1"], {"BUILD_SNAPSHOTTER_PEER_PID": pid, "BUILD_SNAPSHOTTER_PEER_UID": str(os.geteuid())}, True),
        ("peer-uid-without-pid", ["-op", "lease", "-id", "foreign", "-pid", pid], {"BUILD_SNAPSHOTTER_PEER_UID": str(os.geteuid() + 2)}, False),
        ("undelete-dotdot", ["-op", "undelete", "-id", "leased", "a/../b"], {}, False),
        ("positional-ls", ["-op", "ls", "extra"], {}, False),
        ("release-foreign-leasecheck-order", ["-op", "release", "-id", "foreign"], {"BUILD_SNAPSHOTTER_PEER_PID": pid, "BUILD_SNAPSHOTTER_PEER_UID": str(os.geteuid() + 2)}, False),
    ]
    lines = []
    for name, command, extra_env, with_lease in cases:
        case = out / name
        state = case / "state"
        folder_dir = state / "folders"
        folder_dir.mkdir(parents=True)
        (state / "format_version").write_text("1\n")
        projects = case / "projects"
        projects.mkdir()
        config = case / "config.json"
        config.write_text(json.dumps({"root": str(case / "root"), "state": str(state), "view": str(case / "view"), "projects": str(projects), "socket": str(case / "socket"), "control": str(case / "control.sock"), "log_file": str(case / "audit.jsonl"), "log_max_bytes": 4096, "log_keep": 1, "checkpoint_depth": 2, "maintenance_every": 1, "lock_timeout_seconds": 1, "publication_wait_seconds": 1, "sweep_timeout_seconds": 1, "reap_interval_seconds": 1, "request_timeout_seconds": 1, "cleanup_timeout_seconds": 1, "max_clients": 1, "user_quota": "off", "project_paths": ["/source"]}) + "\n")
        (projects / "p.json").write_text(json.dumps({"file": "version: 1\nproject: p\npath: /source/p\n", "epoch": 1, "down": False, "kind": "overlay"}) + "\n")
        record = {"project": "p", "owner_gid": os.getegid(), "kind": "overlay", "generation": "", "lowers": [], "view": "", "views": 0, "mount": "", "parent": "", "path_in_container": "", "store": "", "max_upper_bytes": 0, "trash_max_bytes": 0, "created": "", "git": None}
        lease = {"pid": os.getpid(), "start": int(open(f"/proc/{pid}/stat").read().rsplit(")", 1)[1].split()[19]), "uid": os.geteuid(), "label": "h", "at": "2026-12-16T00:00:00Z", "renewed": __import__("time").time_ns()}
        (folder_dir / "leased.json").write_text(json.dumps(record | {"id": "leased", "owner_uid": os.geteuid()} | ({"lease": lease} if with_lease else {})) + "\n")
        (folder_dir / "foreign.json").write_text(json.dumps(record | {"id": "foreign", "owner_uid": os.geteuid() + 1}) + "\n")
        result = subprocess.run([str(binary), "folder", "-config", str(config), *command], cwd=repo, env=env | extra_env, text=True, capture_output=True)
        audit = (case / "audit.jsonl").read_text() if (case / "audit.jsonl").exists() else ""
        lines.append(f"[{name}]\nexit={result.returncode}\nstdout={clean(result.stdout, case)!r}\nstderr={clean(result.stderr, case)!r}\naudit={clean(audit, case)!r}\n")
    recorded = "\n".join(lines)
    args.golden.write_text(recorded)
    if args.expected is not None:
        expected = args.expected.read_text()
        if recorded != expected:
            for number, (got, want) in enumerate(zip(recorded.splitlines(), expected.splitlines()), 1):
                if got != want:
                    raise SystemExit(f"folderops differs at line {number}: got {got!r}; want {want!r}")
            raise SystemExit(f"folderops line count differs: got {len(recorded.splitlines())}; want {len(expected.splitlines())}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

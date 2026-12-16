#!/usr/bin/env python3
"""Record or verify Go's operator/request dispatch matrix without a daemon."""
import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess


def normalize(text, root):
    """Remove values that Go deliberately creates afresh for each process."""
    text = text.replace(str(root), "<root>")
    text = re.sub(r"time=[^ ]+", "time=<time>", text)
    text = re.sub(r'"time":"[^"]+"', '"time":"<time>"', text)
    text = re.sub(r"(?:request|invocation|pid)=[^ ]+", lambda match: match.group(0).split("=", 1)[0] + "=<value>", text)
    text = re.sub(r'"(?:request|invocation|pid)":(?:"[^"]+"|[0-9]+)', lambda match: '"' + match.group(0).split('"', 2)[1] + '":"<value>"', text)
    # The state-format sentence carries the build commit. The recorder and the
    # C++ test binary cannot share a commit after this golden is committed.
    return re.sub(r"\([0-9a-f]{12}(?:\+dirty)? reads format ", "(<release> reads format ", text)

parser = argparse.ArgumentParser()
parser.add_argument("--verify", action="store_true", help="fail unless current Go output equals golden")
cli_args = parser.parse_args()

repo = pathlib.Path(__file__).resolve().parents[2]
out = pathlib.Path(__file__).with_name("dispatch-matrix.json")
root = pathlib.Path("/home/marcusmae/scratch/overlayfs-pipeline/dispatch3/goflag-record")
commands = ["history", "pause", "resume", "generation", "project", "status", "ps", "list", "head", "config", "logs", "explain", "pin", "remove", "sweep"]
valid = {
    "history": [], "pause": ["-reason", "recorded"], "resume": [], "generation": [], "project": [],
    "status": [], "ps": [], "list": [], "head": [], "config": [], "logs": [],
    "explain": [], "pin": ["recorded"], "remove": ["recorded"], "sweep": [],
}
cases = [("bad-flag", ["-bad"], None, False), ("help", ["-h"], None, False),
         ("missing-config", valid, None, True), ("unreadable-format", valid, "directory", False),
         ("future-format", valid, "999", False), ("valid", valid, "1", False)]
shutil.rmtree(root, ignore_errors=True)
root.mkdir(parents=True)
for name in ("root", "state", "view", "projects", "src"):
    (root / name).mkdir()
cfg = root / "config.json"
cfg.write_text(json.dumps({"root":str(root / "root"),"socket":str(root / "s" / "plugin.sock"),"state":str(root / "state"),"view":str(root / "view"),"log_file":str(root / "audit.jsonl"),"log_max_bytes":4096,"log_keep":1,"projects":str(root / "projects"),"project_paths":[str(root / "src")],"control":str(root / "s" / "control.sock"),"checkpoint_depth":2,"maintenance_every":1,"lock_timeout_seconds":1,"publication_wait_seconds":1,"sweep_timeout_seconds":1,"reap_interval_seconds":1,"cleanup_timeout_seconds":1,"request_timeout_seconds":1,"max_clients":1,"max_clients_per_uid":1,"user_quota":"off"}) + "\n")
bin = root / "workspaced"
subprocess.run(["go", "build", "-tags", "testhooks", "-o", str(bin), "./cmd/workspaced"], cwd=repo, env=os.environ | {"GO111MODULE":"on"}, check=True)
rows = []
for number, command in enumerate(commands):
    command_cases = [("unknown-command", [], None, True)] if command == "history" else cases
    for label, args_spec, format_spec, without_config in command_cases:
        args = args_spec[command] if isinstance(args_spec, dict) else args_spec
        format_path = root / "state" / "format_version"
        if format_path.is_dir():
            format_path.rmdir()
        format_path.unlink(missing_ok=True)
        if format_spec == "directory":
            format_path.mkdir()
        elif format_spec:
            format_path.write_text(format_spec + "\n")
        env = os.environ | {"BUILD_SNAPSHOTTER_PEER_UID":str(os.getuid()), "BUILD_SNAPSHOTTER_PEER_PID":str(os.getpid()),
                            "BUILD_SNAPSHOTTER_CONTROL":str(root / "missing-control.sock")}
        # The matrix's missing-config rows must not inherit an operator's
        # service configuration or contact an externally configured daemon.
        env.pop("BUILD_SNAPSHOTTER_CONFIG", None)
        if not without_config:
            env["BUILD_SNAPSHOTTER_CONFIG"] = str(cfg)
        run = subprocess.run([str(bin), command, *args], text=True, capture_output=True, env=env)
        rows.append({"argv":[command, *args], "case":label, "format":format_spec or "none", "config":not without_config,
                     "exit":run.returncode, "stdout":normalize(run.stdout, root), "stderr":normalize(run.stderr, root)})
recording = json.dumps(rows, indent=2) + "\n"
if cli_args.verify:
    if not out.is_file() or out.read_text() != recording:
        raise SystemExit("record_dispatch_matrix.py: Go dispatch output differs from tests/protocol/dispatch-matrix.json")
else:
    out.write_text(recording)
shutil.rmtree(root)

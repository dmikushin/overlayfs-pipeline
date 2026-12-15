#!/usr/bin/env python3
"""Record Go's operator/request dispatch matrix without contacting the daemon."""
import json, os, pathlib, shutil, subprocess

repo = pathlib.Path(__file__).resolve().parents[2]
out = pathlib.Path(__file__).with_name("goflag.json")
root = pathlib.Path("/home/marcusmae/scratch/wst/goflag-record")
commands = ["pause", "resume", "generation", "project", "status", "ps", "list", "head", "config", "logs", "explain", "pin", "remove", "sweep"]
valid = {
    "pause": ["-reason", "recorded"], "resume": [], "generation": [], "project": [],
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
    for label, args_spec, format_spec, without_config in cases:
        args = args_spec[command] if isinstance(args_spec, dict) else args_spec
        format_path = root / "state" / "format_version"
        if format_path.is_dir():
            format_path.rmdir()
        format_path.unlink(missing_ok=True)
        if format_spec == "directory":
            format_path.mkdir()
        elif format_spec:
            format_path.write_text(format_spec + "\n")
        env = os.environ | {"BUILD_SNAPSHOTTER_PEER_UID":str(os.getuid()), "BUILD_SNAPSHOTTER_PEER_PID":str(os.getpid())}
        if not without_config:
            env["BUILD_SNAPSHOTTER_CONFIG"] = str(cfg)
        run = subprocess.run([str(bin), command, *args], text=True, capture_output=True, env=env)
        rows.append({"argv":[command, *args], "case":label, "format":format_spec or "none", "config":not without_config,
                     "exit":run.returncode, "stdout":run.stdout, "stderr":run.stderr})
out.write_text(json.dumps(rows, indent=2) + "\n")
shutil.rmtree(root)

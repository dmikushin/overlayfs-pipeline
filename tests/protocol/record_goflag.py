#!/usr/bin/env python3
"""Record Go request-child flag/argument refusals that never dial a socket."""
import json, os, pathlib, shutil, subprocess

repo = pathlib.Path(__file__).resolve().parents[2]
out = pathlib.Path(__file__).with_name("goflag.json")
root = pathlib.Path("/home/marcusmae/scratch/wst/goflag-record")
cases = [(command, args) for command, sets in {
    "sweep": [["-h"], ["-h=1"], ["-x"], ["---x"], ["-apply=yes"], ["-config"]],
    "config": [["-h"], ["-h=1"], ["-x"], ["---x"], ["-project"], ["--", "x"], ["x", "-project", "y"], ["-"]],
    "logs": [["-h"], ["-h=1"], ["-x"], ["---x"], ["-full-argv=yes"], ["-project"], ["--", "x"], ["x", "-project", "y"], ["-"]],
    "status": [["-h"], ["-h=1"], ["-x"], ["---x"], ["--", "x"], ["x", "--json"], ["-"]],
    "list": [["-h"], ["-h=1"], ["-x"], ["---x"], ["--", "x"], ["x", "--usage"], ["-"]],
    "head": [["-h"], ["-h=1"], ["-x"], ["---x"], ["--", "x"], ["x", "-config", "y"], ["-"]],
    "ps": [["-h"], ["-h=1"], ["-x"], ["---x"], ["--", "x"], ["x", "-config", "y"], ["-"]],
    "remove": [["-h"], ["-h=1"], ["-x"], ["---x"], ["-apply=yes"]],
    "explain": [["-h"], ["-h=1"], ["-x"], ["---x"], ["-full-argv=yes"], ["--", "x"], ["x", "-full-argv"], ["-"]],
    "archive": [["-h"], ["-h=1"], ["-x"], ["---x"], ["-o"]],
    "restore": [["-h"], ["-h=1"], ["-x"], ["---x"], ["-i"]],
}.items() for args in sets]
shutil.rmtree(root, ignore_errors=True); root.mkdir(parents=True)
for name in ("root", "state", "view", "projects", "src"): (root/name).mkdir()
cfg = root/"config.json"
cfg.write_text(json.dumps({"root":str(root/"root"),"socket":str(root/"s"/"plugin.sock"),"state":str(root/"state"),"view":str(root/"view"),"log_file":str(root/"audit.jsonl"),"log_max_bytes":4096,"log_keep":1,"projects":str(root/"projects"),"project_paths":[str(root/"src")],"control":str(root/"s"/"control.sock"),"checkpoint_depth":2,"maintenance_every":1,"lock_timeout_seconds":1,"publication_wait_seconds":1,"sweep_timeout_seconds":1,"reap_interval_seconds":1,"cleanup_timeout_seconds":1,"request_timeout_seconds":1,"max_clients":1,"max_clients_per_uid":1,"user_quota":"off"})+"\n")
bin=root/"workspaced"
subprocess.run(["go","build","-tags","testhooks","-o",str(bin),"./cmd/workspaced"], cwd=repo, env=os.environ|{"GO111MODULE":"on"}, check=True)
rows=[]
for number, (command, args) in enumerate(cases):
    audit=root/"audit.jsonl"; audit.unlink(missing_ok=True)
    request=f"{number:012x}"
    env=os.environ|{"BUILD_SNAPSHOTTER_CONFIG":str(cfg),"BUILD_SNAPSHOTTER_REQUEST":request,"BUILD_SNAPSHOTTER_PEER_UID":str(os.getuid()),"BUILD_SNAPSHOTTER_PEER_PID":str(os.getpid())}
    run=subprocess.run([str(bin),command,"-config",str(cfg),*args],text=True,capture_output=True,env=env)
    if "plugin socket " in run.stderr:
        raise RuntimeError(f"{command} {args}: dialled socket\n{run.stderr}")
    rows.append({"argv":[command,*args],"exit":run.returncode,"stdout":run.stdout,"stderr":run.stderr,"audit":audit.read_text() if audit.exists() else ""})
out.write_text(json.dumps(rows,indent=2)+"\n")
shutil.rmtree(root)

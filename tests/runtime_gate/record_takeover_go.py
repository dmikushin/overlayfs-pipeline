#!/usr/bin/env python3
"""Record Go's restore takeover key: an up request's project file names the
project whose restore is running; strictMountOwners returns that parsed name
and takeOverRestore cancels the restore of it.

The fixture is the missing-generation one with restore_timeout_seconds=30 and
the config replaced by a FIFO, so the restore stays blocked. The up request
carries its project file on fd 3 and the client closes at once (it is not
waiting for the up child). Records the normalized daemon stderr and audit
lines that name the takeover.

Usage: record_takeover_go.py [--verify] [OUTPUT]   (default OUTPUT: takeover.golden.json)
"""
import array
import atexit
import json
import os
import pathlib
import re
import shutil
import signal
import socket
import subprocess
import sys
import time

here = pathlib.Path(__file__).resolve().parent
default_out = here / "takeover.golden.json"
argv = sys.argv[1:]
verify = "--verify" in argv
argv = [a for a in argv if a != "--verify"]
out = pathlib.Path(argv[0]) if argv else default_out

repo = here.parents[1]
scratch = os.environ.get("OVERLAYFS_PIPELINE_SCRATCH")
if not scratch:
    raise SystemExit("record_takeover_go.py: OVERLAYFS_PIPELINE_SCRATCH is required")
work = pathlib.Path(scratch) / "runtime-gate-record"
work.mkdir(parents=True, exist_ok=True)
fixture_base = pathlib.Path("/dev/shm") / ("ovp-rgtk-" + str(os.getpid()))
shutil.rmtree(fixture_base, ignore_errors=True)
fixture_base.mkdir(parents=True)
atexit.register(shutil.rmtree, fixture_base, True)


def norm_text(text, root, binary):
    text = text.replace(str(binary), "<self>").replace(str(root), "<root>")
    text = re.sub(r"time=[^ ]+", "time=<time>", text)
    text = re.sub(r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?(?:Z|[+-]\d{2}:\d{2})", "<time>", text)
    text = re.sub(r"\b(pid|request|invocation)=[^ \n]+", lambda m: m.group(1) + "=<" + m.group(1) + ">", text)
    text = re.sub(r'"(pid|request|invocation|ref|child|peer_pid|daemon_pid|time|since|next|created)":(?:"[^"]*"|\d+)',
                  lambda m: '"' + m.group(1) + '":<' + m.group(1) + ">", text)
    return text


def record_json(root, restart_no):
    text = ("version: 1\nproject: missing\npath: " + str(root / "src" / "missing") + "\n" +
            ("restart: no\n" if restart_no else ""))
    body = json.dumps({"file": text, "epoch": 1, "down": False, "kind": "git"}, separators=(",", ":")) + "\n"
    (root / "p" / "projects" / "missing.json").write_text(body)


def open_request(sock_path, words, extra=None):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(30)
    s.connect(str(sock_path))
    files = [os.open(str(tag / f"{n}-{time.time_ns()}"), os.O_CREAT | os.O_RDWR, 0o600) for n in ("in", "out", "err")]
    for name, body in (extra or []):
        path = tag / f"{name}-{time.time_ns()}"
        path.write_text(body)
        files.append(os.open(str(path), os.O_RDONLY))
    s.sendmsg([json.dumps({"argv": words}).encode() + b"\n"],
              [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", files))])
    return s, files


def request(sock_path, words):
    s, files = open_request(sock_path, words)
    data = b""
    while not data.endswith(b"\n"):
        chunk = s.recv(65536)
        if not chunk:
            break
        data += chunk
    s.close()
    for fd in files:
        os.close(fd)
    return json.loads(data)


def main():
    env = dict(os.environ)
    binary = work / "workspaced"
    subprocess.run(["go", "build", "-tags", "testhooks", "-o", str(binary), "./cmd/workspaced"],
                   cwd=repo, env=env | {"GO111MODULE": "on"}, check=True)
    root = fixture_base / "fixture"
    root.mkdir()
    p = root / "p"
    (p / "s").mkdir(parents=True)
    global tag
    tag = p / "tag"
    tag.mkdir()
    subprocess.run([str(binary), "init", "-config", str(p / "config.json"), "-root", str(p / "root"),
                    "-socket", str(p / "s/plugin.sock"), "-state", str(p / "state"), "-view", str(p / "view"),
                    "-projects", str(p / "projects"), "-project-path", str(root / "src"),
                    "-control", str(p / "s/control.sock"), "-log-file", str(p / "audit.jsonl"),
                    "-user-quota", "off", "-min-free-bytes", "0", "-request-timeout", "20",
                    "-cleanup-timeout", "1", "-readonly-plugin-timeout", "20", "-restore-timeout", "30",
                    "-reap-interval", "3600", "-maintenance-interval", "3600", "-maintenance-min-interval", "3600",
                    "-max-clients", "4", "-max-clients-per-uid", "4", "-read-only-clients", "1"], env=env, check=True)
    (root / "src" / "missing").mkdir(parents=True)
    repo_dir = p / "projects" / "missing.git"
    subprocess.run(["git", "init", "-q", "--bare", str(repo_dir)], check=True)
    tree = subprocess.run(["git", "-C", str(repo_dir), "hash-object", "-t", "tree", "/dev/null"],
                          capture_output=True, text=True, check=True).stdout.strip()
    commit = subprocess.run(["git", "-C", str(repo_dir), "-c", "user.name=t", "-c", "user.email=t@e",
                             "commit-tree", tree, "-m", "seed"], capture_output=True, text=True, check=True).stdout.strip()
    subprocess.run(["git", "-C", str(repo_dir), "update-ref", "refs/heads/published", commit], check=True)
    record_json(root, restart_no=True)
    log_path = p / "daemon.log"
    log = open(log_path, "wb")
    d = subprocess.Popen([str(binary), "daemon", "-config", str(p / "config.json")], stdout=log, stderr=log, env=env)
    restore_pids = []
    try:
        sock = p / "s" / "control.sock"
        for _ in range(400):
            if sock.exists():
                try:
                    if request(sock, ["status"]).get("exit") == 0:
                        break
                except Exception:
                    pass
            time.sleep(0.05)
        audit_path = p / "audit.jsonl"
        audit_mark = 0
        for _ in range(200):
            data = audit_path.read_bytes() if audit_path.exists() else b""
            marker = b'"msg":"client request finished"'
            pos = data.rfind(marker)
            if pos >= 0:
                end = data.find(b"\n", pos)
                if end >= 0:
                    audit_mark = end + 1
                    break
            time.sleep(0.05)
        cfg = p / "config.json"
        cfg.unlink()
        os.mkfifo(cfg)
        record_json(root, restart_no=False)
        r1 = request(sock, ["folder", "-op", "create", "-project", "missing"])
        for _ in range(400):
            state = p / "state" / "runtime" / "missing.json"
            if state.exists() and '"restoring"' in state.read_text(errors="replace"):
                break
            time.sleep(0.05)
        for name in os.listdir("/proc"):
            if not name.isdigit():
                continue
            try:
                cl = open(f"/proc/{name}/cmdline", "rb").read().split(b"\0")
                if b"restore-runtime" in cl and any(str(root).encode() in part for part in cl):
                    restore_pids.append(int(name))
            except OSError:
                pass
        project_file = "version: 1\nproject: missing\npath: " + str(root / "src" / "missing") + "\n"
        s, files = open_request(sock, ["up", "-file-fd", "3"], extra=[("projfile", project_file)])
        s.close()
        for fd in files:
            os.close(fd)
        for _ in range(400):
            if "up takes over" in log_path.read_text(errors="replace"):
                break
            time.sleep(0.05)
    finally:
        d.send_signal(signal.SIGTERM)
        try:
            d.wait(timeout=10)
        except subprocess.TimeoutExpired:
            d.kill()
            d.wait()
        log.close()
        for pid in restore_pids:
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        try:
            fd = os.open(str(cfg), os.O_WRONLY | os.O_NONBLOCK)
            os.write(fd, b"x")
            os.close(fd)
        except OSError:
            pass

    def wanted(line):
        return "up takes over" in line

    rows = {}
    rows["steps_first"] = {"exit": r1.get("exit"), "error": norm_text(r1.get("error", ""), root, binary)}
    rows["daemon_log"] = [norm_text(l, root, binary) for l in log_path.read_text(errors="replace").splitlines() if wanted(l)]
    rows["audit"] = [norm_text(l, root, binary)
                     for l in audit_path.read_bytes()[audit_mark:].decode(errors="replace").splitlines() if wanted(l)]
    text = json.dumps(rows, indent=1) + "\n"
    if verify:
        if not out.is_file() or out.read_text() != text:
            raise SystemExit("record_takeover_go.py: Go output differs from " + str(out))
    else:
        out.write_text(text)
        print(out)


main()

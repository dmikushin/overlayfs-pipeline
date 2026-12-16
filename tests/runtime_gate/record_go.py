#!/usr/bin/env python3
"""Record Go's runtime-gate state machine on the missing-generation fixture.

Builds a testhooks workspaced, starts Go's daemon over a fixture project whose
generation is missing, and records:
  - the three gated requests: while the restore starts, while it runs, after
    it failed (the restore blocks on a FIFO config, then fails on invalid
    config bytes);
  - the argv and environment of the restore's request supervisor and of the
    restore-runtime process the daemon launched;
  - the daemon's restore log lines, its audit records, and the persisted
    restore series.

The normalized result is the golden the C++ test compares against. Values
normalized: paths (fixture root, daemon executable), times, pids and ids.
Usage: record_go.py [--verify] [OUTPUT]   (default OUTPUT: go.golden.json)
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
default_out = here / "go.golden.json"
argv = sys.argv[1:]
verify = "--verify" in argv
argv = [a for a in argv if a != "--verify"]
out = pathlib.Path(argv[0]) if argv else default_out

repo = here.parents[1]
scratch = os.environ.get("OVERLAYFS_PIPELINE_SCRATCH")
if not scratch:
    raise SystemExit("record_go.py: OVERLAYFS_PIPELINE_SCRATCH is required")
# /dev/shm: the fixture's store fsyncs stalled the scratch disk for seconds
# under parallel load (see cpp/run-tests.sh's TMPDIR note); the tree is small
# and removed at exit.
work = pathlib.Path(scratch) / "runtime-gate-record"
work.mkdir(parents=True, exist_ok=True)
fixture_base = pathlib.Path("/dev/shm") / ("ovp-rg-" + str(os.getpid()))
shutil.rmtree(fixture_base, ignore_errors=True)
fixture_base.mkdir(parents=True)
atexit.register(shutil.rmtree, fixture_base, True)


def norm_text(text, root, binary):
    text = text.replace(str(binary), "<self>").replace(str(root), "<root>")
    text = re.sub(r'"peer_cmdline":\{[^}]*\}', '"peer_cmdline":<peer_cmdline>', text)
    text = re.sub(r"time=[^ ]+", "time=<time>", text)
    text = re.sub(r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?(?:Z|[+-]\d{2}:\d{2})", "<time>", text)
    text = re.sub(r"\b(pid|request|invocation)=[^ \n]+", lambda m: m.group(1) + "=<" + m.group(1) + ">", text)
    text = re.sub(r'"(pid|request|invocation|ref|child|peer_pid|daemon_pid|time|since|next|created)":(?:"[^"]*"|\d+)',
                  lambda m: '"' + m.group(1) + '":<' + m.group(1) + ">", text)
    return text


def norm_env(entry, root, binary):
    key, sep, _ = entry.partition("=")
    if sep and key in ("PATH", "HOME"):
        return key + "=<" + key + ">"
    if sep and key == "BUILD_SNAPSHOTTER_PEER_UID":
        return key + "=<uid>"
    return norm_text(entry, root, binary)


def record_json(root, restart_no):
    text = ("version: 1\nproject: missing\npath: " + str(root / "src" / "missing") + "\n" +
            ("restart: no\n" if restart_no else ""))
    body = json.dumps({"file": text, "epoch": 1, "down": False, "kind": "git"}, separators=(",", ":")) + "\n"
    (root / "p" / "projects" / "missing.json").write_text(body)


def request(sock_path, words, taggedir):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(30)
    s.connect(str(sock_path))
    line = json.dumps({"argv": words}).encode() + b"\n"
    files = []
    for name in ("in", "out", "err"):
        files.append(os.open(str(taggedir / f"{name}-{time.time_ns()}"), os.O_CREAT | os.O_RDWR, 0o600))
    s.sendmsg([line], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", files))])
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


def find_restore_procs(root):
    found = []
    for name in os.listdir("/proc"):
        if not name.isdigit():
            continue
        try:
            raw = open(f"/proc/{name}/cmdline", "rb").read()
            cl = [x.decode(errors="replace") for x in raw.split(b"\0") if x]
            if "restore-runtime" not in cl or not any(str(root) in arg for arg in cl):
                continue
            raw_env = open(f"/proc/{name}/environ", "rb").read()
            env = sorted(x.decode(errors="replace") for x in raw_env.split(b"\0") if x)
            found.append((cl, env))
        except OSError:
            pass
    return found


def main():
    binary = work / "workspaced"
    subprocess.run(["go", "build", "-tags", "testhooks", "-o", str(binary), "./cmd/workspaced"],
                   cwd=repo, env=os.environ | {"GO111MODULE": "on"}, check=True)
    root = fixture_base / "fixture"
    root.mkdir()
    p = root / "p"
    p.mkdir()
    (p / "s").mkdir()
    init_args = [str(binary), "init", "-config", str(p / "config.json"), "-root", str(p / "root"),
                 "-socket", str(p / "s/plugin.sock"), "-state", str(p / "state"), "-view", str(p / "view"),
                 "-projects", str(p / "projects"), "-project-path", str(root / "src"),
                 "-control", str(p / "s/control.sock"), "-log-file", str(p / "audit.jsonl"),
                 "-user-quota", "off", "-min-free-bytes", "0", "-request-timeout", "20",
                 "-cleanup-timeout", "1", "-readonly-plugin-timeout", "20", "-reap-interval", "3600",
                 "-maintenance-interval", "3600", "-maintenance-min-interval", "3600", "-max-clients", "4",
                 "-max-clients-per-uid", "4", "-read-only-clients", "1"]
    subprocess.run(init_args, check=True)
    (root / "src" / "missing").mkdir(parents=True)
    repo_dir = p / "projects" / "missing.git"
    subprocess.run(["git", "init", "-q", "--bare", str(repo_dir)], check=True)
    subprocess.run(["git", "-C", str(repo_dir), "config", "core.fsync", "reference,loose-object,pack"], check=True)
    tree = subprocess.run(["git", "-C", str(repo_dir), "hash-object", "-t", "tree", "/dev/null"],
                          capture_output=True, text=True, check=True).stdout.strip()
    commit = subprocess.run(["git", "-C", str(repo_dir), "-c", "user.name=t", "-c", "user.email=t@e",
                             "commit-tree", tree, "-m", "seed"], capture_output=True, text=True, check=True).stdout.strip()
    subprocess.run(["git", "-C", str(repo_dir), "update-ref", "refs/heads/published", commit], check=True)
    record_json(root, restart_no=True)

    log = open(p / "daemon.log", "wb")
    env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "HOME": os.environ.get("HOME", "/home/marcusmae")}
    daemon = subprocess.Popen([str(binary), "daemon", "-config", str(p / "config.json")],
                              stdout=log, stderr=log, env=env)
    restore_pids = []
    try:
        taggedir = p / "tag"
        taggedir.mkdir()
        for _ in range(800):
            if "daemon listening" in (p / "daemon.log").read_text(errors="replace"):
                break
            time.sleep(0.05)
        sock = p / "s" / "control.sock"
        ready = False
        for _ in range(120):
            if sock.exists():
                try:
                    rep = request(sock, ["status"], taggedir)
                    if rep.get("exit") == 0:
                        ready = True
                        break
                except Exception:
                    pass
            time.sleep(0.05)
        if not ready:
            raise SystemExit("record_go.py: the Go daemon did not serve")
        audit_path = p / "audit.jsonl"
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
        else:
            raise SystemExit("record_go.py: no status audit record before the requests")
        cfg = p / "config.json"
        cfg.unlink()
        os.mkfifo(cfg)
        record_json(root, restart_no=False)

        words = ["folder", "-op", "create", "-project", "missing"]
        r1 = request(sock, words, taggedir)
        procs = []
        for _ in range(200):
            procs = find_restore_procs(root)
            if any(len(cl) > 1 and cl[1] == "restore-runtime" for cl, _ in procs):
                break
            time.sleep(0.02)
        for pid_dir in os.listdir("/proc"):
            if not pid_dir.isdigit():
                continue
            try:
                cl = open(f"/proc/{pid_dir}/cmdline", "rb").read().split(b"\0")
                if b"restore-runtime" in cl and any(str(root).encode() in part for part in cl):
                    restore_pids.append(int(pid_dir))
            except OSError:
                pass
        r2 = request(sock, words, taggedir)
        with open(cfg, "w") as f:
            f.write("not json\n")
        runtime_state = p / "state" / "runtime" / "missing.json"
        for _ in range(300):
            if runtime_state.exists() and '"restoring-failed"' in runtime_state.read_text(errors="replace"):
                break
            time.sleep(0.05)
        r3 = request(sock, words, taggedir)
        restore_state = (p / "state" / "restore" / "missing.json").read_text()
    finally:
        daemon.send_signal(signal.SIGTERM)
        try:
            daemon.wait(timeout=5)
        except subprocess.TimeoutExpired:
            daemon.kill()
            daemon.wait()
        log.close()
        for pid in restore_pids:
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass

    supervisor = None
    restorer = None
    for cl, proc_env in procs:
        if "BUILD_SNAPSHOTTER_SUPERVISOR_INIT=1" in proc_env:
            continue
        scl = [norm_text(x, root, binary) for x in cl]
        senv = sorted(norm_env(x, root, binary) for x in proc_env)
        if len(cl) > 1 and cl[1] == "request-supervisor" and supervisor is None:
            supervisor = {"argv": scl, "env": senv}
        if len(cl) > 1 and cl[1] == "restore-runtime" and restorer is None:
            restorer = {"argv": scl, "env": senv}
    steps = []
    for label, rep in zip(("first", "second", "third"), (r1, r2, r3)):
        steps.append({"name": label, "exit": rep.get("exit"), "error": norm_text(rep.get("error", ""), root, binary)})
    loglines = []
    for line in (p / "daemon.log").read_text(errors="replace").splitlines():
        if any(k in line for k in ["restoring the project's runtime", "restore output", "restore failed; retried later",
                                   "project runtime restored", "restore state resumed", "runtime state not shown",
                                   "up takes over"]):
            loglines.append(norm_text(line, root, binary))
    audit = []
    for line in audit_path.read_bytes()[audit_mark:].decode(errors="replace").splitlines():
        if not line.strip():
            continue
        if '"msg":"reaper:' in line or '"msg":"daemon stopping"' in line or '"msg":"daemon stopped"' in line:
            continue
        audit.append(norm_text(line, root, binary))
    summary = {
        "steps": steps,
        "supervisor": supervisor,
        "restorer": restorer,
        "loglines": loglines,
        "audit": audit,
        "restore_state": norm_text(restore_state, root, binary),
    }
    text = json.dumps(summary, indent=1) + "\n"
    if verify:
        if not out.is_file() or out.read_text() != text:
            raise SystemExit("record_go.py: Go output differs from " + str(out))
    else:
        out.write_text(text)
        print(out)


main()

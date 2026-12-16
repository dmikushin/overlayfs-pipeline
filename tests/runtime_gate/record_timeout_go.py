#!/usr/bin/env python3
"""Record Go's restore TIMEOUT case and its time formats.

Builds a testhooks workspaced, runs the missing-generation fixture with
restore_timeout_seconds=2 and the config replaced by a FIFO nobody writes, so
the restore-runtime blocks in config load until the supervisor SIGTERMs it at
the deadline. Records:
  - the gated requests' exit codes and refusal texts (the timeout error text
    has no trailing newline);
  - the persisted restore series state/restore/missing.json (Go's RFC3339Nano
    time.Time text in the local zone);
  - the daemon's stderr lines for the restore and the refusals (Go's
    MultiHandler writes them to stderr as well as the audit log);
  - the audit records over the same window;
  - Go's own time formats for fixed instants (timefmt_record), and the
    restoreRecord JSON for a fixed local time pair.

Run it with the timezone the C++ test uses (TZ=Europe/Berlin).
Usage: record_timeout_go.py [--verify] [OUTPUT]   (default OUTPUT: timeout.golden.json)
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
default_out = here / "timeout.golden.json"
argv = sys.argv[1:]
verify = "--verify" in argv
argv = [a for a in argv if a != "--verify"]
out = pathlib.Path(argv[0]) if argv else default_out

repo = here.parents[1]
scratch = os.environ.get("OVERLAYFS_PIPELINE_SCRATCH")
if not scratch:
    raise SystemExit("record_timeout_go.py: OVERLAYFS_PIPELINE_SCRATCH is required")
work = pathlib.Path(scratch) / "runtime-gate-record"
work.mkdir(parents=True, exist_ok=True)
fixture_base = pathlib.Path("/dev/shm") / ("ovp-rgt-" + str(os.getpid()))
shutil.rmtree(fixture_base, ignore_errors=True)
fixture_base.mkdir(parents=True)
atexit.register(shutil.rmtree, fixture_base, True)

TZ = "Europe/Berlin"


def norm_text(text, root, binary):
    text = text.replace(str(binary), "<self>").replace(str(root), "<root>")
    text = re.sub(r'"peer_cmdline":\{[^}]*\}', '"peer_cmdline":<peer_cmdline>', text)
    text = re.sub(r"time=[^ ]+", "time=<time>", text)
    text = re.sub(r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d+)?(?:Z|[+-]\d{2}:\d{2})", "<time>", text)
    text = re.sub(r"\b(pid|request|invocation|peer_pid|daemon_pid|child)=[^ \n]+",
                  lambda m: m.group(1) + "=<" + m.group(1) + ">", text)
    text = re.sub(r"\bpeer_cmdline\.(command|args|ref)=[^ \n]+",
                  lambda m: "peer_cmdline." + m.group(1) + "=<" + m.group(1) + ">", text)
    text = re.sub(r"\bargv\.ref=[^ \n]+", "argv.ref=<ref>", text)
    text = re.sub(r'"(pid|request|invocation|ref|child|peer_pid|daemon_pid|time|since|next|created)":(?:"[^"]*"|\d+)',
                  lambda m: '"' + m.group(1) + '":<' + m.group(1) + ">", text)
    return text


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


def record_formats(env):
    proc = subprocess.run(["go", "run", "./tests/runtime_gate/timefmt_record"], cwd=repo, env=env,
                          capture_output=True, text=True, check=True)
    return json.loads(proc.stdout)


def main():
    env = dict(os.environ)
    env["TZ"] = TZ
    binary = work / "workspaced"
    subprocess.run(["go", "build", "-tags", "testhooks", "-o", str(binary), "./cmd/workspaced"],
                   cwd=repo, env=env | {"GO111MODULE": "on"}, check=True)
    formats = record_formats(env)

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
                 "-cleanup-timeout", "1", "-readonly-plugin-timeout", "20", "-restore-timeout", "2", "-reap-interval", "3600",
                 "-maintenance-interval", "3600", "-maintenance-min-interval", "3600", "-max-clients", "4",
                 "-max-clients-per-uid", "4", "-read-only-clients", "1"]
    subprocess.run(init_args, env=env, check=True)
    (root / "src" / "missing").mkdir(parents=True)
    repo_dir = p / "projects" / "missing.git"
    subprocess.run(["git", "init", "-q", "--bare", str(repo_dir)], check=True)
    tree = subprocess.run(["git", "-C", str(repo_dir), "hash-object", "-t", "tree", "/dev/null"],
                          capture_output=True, text=True, check=True).stdout.strip()
    commit = subprocess.run(["git", "-C", str(repo_dir), "-c", "user.name=t", "-c", "user.email=t@e",
                             "commit-tree", tree, "-m", "seed"], capture_output=True, text=True, check=True).stdout.strip()
    subprocess.run(["git", "-C", str(repo_dir), "update-ref", "refs/heads/published", commit], check=True)
    cfg = p / "config.json"
    good_cfg = cfg.read_text()

    def start_daemon(logname):
        log = open(p / logname, "wb")
        d = subprocess.Popen([str(binary), "daemon", "-config", str(cfg)], stdout=log, stderr=log, env=env)
        sock = p / "s" / "control.sock"
        for _ in range(400):
            if sock.exists():
                try:
                    if request(sock, ["status"], p / "tag").get("exit") == 0:
                        return d, log
                except Exception:
                    pass
            time.sleep(0.05)
        raise SystemExit("recorder: daemon did not serve: " + (p / logname).read_text(errors="replace"))

    def stop(d, log):
        d.send_signal(signal.SIGTERM)
        try:
            d.wait(timeout=10)
        except subprocess.TimeoutExpired:
            d.kill()
            d.wait()
        log.close()

    record_json(root, restart_no=True)
    (p / "tag").mkdir()
    words = ["folder", "-op", "create", "-project", "missing"]
    d, log = start_daemon("daemon1.log")
    try:
        # Mark the audit log after the readiness status request.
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
        else:
            raise SystemExit("recorder: no status audit record before the requests")
        cfg.unlink()
        os.mkfifo(cfg)
        record_json(root, restart_no=False)
        sock = p / "s" / "control.sock"
        r1 = request(sock, words, p / "tag")
        runtime_state = p / "state" / "runtime" / "missing.json"
        for _ in range(400):
            if runtime_state.exists() and '"restoring-failed"' in runtime_state.read_text(errors="replace"):
                break
            time.sleep(0.05)
        r2 = request(sock, words, p / "tag")
        restore_state1 = (p / "state" / "restore" / "missing.json").read_text()
    finally:
        stop(d, log)
    # Unblock any restore-runtime still parked on the FIFO, then restore a real config.
    try:
        fd = os.open(str(cfg), os.O_WRONLY | os.O_NONBLOCK)
        os.write(fd, b"x")
        os.close(fd)
    except OSError:
        pass
    time.sleep(0.3)
    os.unlink(cfg)
    cfg.write_text(good_cfg)
    d, log = start_daemon("daemon2.log")
    try:
        r3 = request(p / "s" / "control.sock", words, p / "tag")
    finally:
        stop(d, log)
    restore_state2 = (p / "state" / "restore" / "missing.json").read_text()

    # A hung project load: the record is a FIFO nobody writes. Go's
    # boundedFS refuses the gate after request_timeout_seconds with the op
    # and the time waited instead of hanging.
    hroot = fixture_base / "hung"
    hp = hroot / "p"
    (hp / "s").mkdir(parents=True)
    (hp / "projects").mkdir(parents=True)
    (hp / "tag").mkdir()
    htag = hp / "tag"
    subprocess.run([str(binary), "init", "-config", str(hp / "config.json"), "-root", str(hp / "root"),
                    "-socket", str(hp / "s/plugin.sock"), "-state", str(hp / "state"), "-view", str(hp / "view"),
                    "-projects", str(hp / "projects"), "-project-path", str(hroot / "src"),
                    "-control", str(hp / "s/control.sock"), "-log-file", str(hp / "audit.jsonl"),
                    "-user-quota", "off", "-min-free-bytes", "0", "-request-timeout", "1",
                    "-cleanup-timeout", "1", "-readonly-plugin-timeout", "20", "-restore-timeout", "30",
                    "-reap-interval", "3600", "-maintenance-interval", "3600", "-maintenance-min-interval", "3600",
                    "-max-clients", "4", "-max-clients-per-uid", "4", "-read-only-clients", "1"], env=env, check=True)
    (hroot / "src").mkdir()
    hung_record = hp / "projects" / "hungload.json"
    hlog_path = hp / "daemon.log"
    hlog = open(hlog_path, "wb")
    hd = subprocess.Popen([str(binary), "daemon", "-config", str(hp / "config.json")], stdout=hlog, stderr=hlog, env=env)
    try:
        hsock = hp / "s" / "control.sock"
        for _ in range(400):
            if hsock.exists():
                try:
                    if request(hsock, ["status"], htag).get("exit") == 0:
                        break
                except Exception:
                    pass
            time.sleep(0.05)
        os.mkfifo(hung_record)
        hrep = request(hsock, ["folder", "-op", "create", "-project", "hungload"], htag)
    finally:
        hd.send_signal(signal.SIGTERM)
        try:
            hd.wait(timeout=10)
        except subprocess.TimeoutExpired:
            hd.kill()
            hd.wait()
        hlog.close()
        try:
            fd = os.open(str(hung_record), os.O_WRONLY | os.O_NONBLOCK)
            os.write(fd, b"x")
            os.close(fd)
        except OSError:
            pass
    hung_error = norm_text(hrep.get("error", ""), hroot, binary)
    hung_error = re.sub(r"has not returned for [^ ]+", "has not returned for <duration>", hung_error)
    hung_project_load = {"exit": hrep.get("exit"), "error": hung_error}

    keys = ["restor", "resumed", "store lost", "up takes over"]

    def lines_of(path, offset=0):
        raw = path.read_bytes()[offset:].decode(errors="replace")
        found = []
        for line in raw.splitlines():
            if not any(k in line for k in keys):
                continue
            if '"msg":"reaper:' in line or '"msg":"daemon stopping"' in line or '"msg":"daemon stopped"' in line:
                continue
            found.append(norm_text(line, root, binary))
        return found

    steps = []
    for label, rep in zip(("first", "second", "third"), (r1, r2, r3)):
        steps.append({"name": label, "exit": rep.get("exit"),
                      "error": norm_text(rep.get("error", ""), root, binary)})

    def json_time_ok(s):
        return bool(re.fullmatch(r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(?:\.\d*[1-9])?[+-]\d{2}:\d{2}", s))

    def millis_time_ok(s):
        return bool(re.fullmatch(r"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{3}[+-]\d{2}:\d{2}", s))

    state_rec = json.loads(restore_state1)
    daemon1_raw = (p / "daemon1.log").read_text(errors="replace").splitlines()
    daemon2_raw = (p / "daemon2.log").read_text(errors="replace").splitlines()
    audit_raw = audit_path.read_bytes()[audit_mark:].decode(errors="replace").splitlines()
    failed_line = next(l for l in daemon1_raw if "restore failed; retried later" in l)
    text_next = re.search(r"\bnext=(\S+)", failed_line).group(1)
    resumed_line = next(l for l in daemon2_raw if "restore state resumed" in l)
    resumed_text_next = re.search(r"\bnext=(\S+)", resumed_line).group(1)
    audit_records = [json.loads(l) for l in audit_raw if l.strip()]
    failed_audit = next(r for r in audit_records if r.get("msg") == "restore failed; retried later")
    resumed_audit = next(r for r in audit_records if r.get("msg") == "restore state resumed")
    time_forms = {
        "local_zone": state_rec["since"][-6:],
        "state_since_rfc3339nano_local": json_time_ok(state_rec["since"]),
        "state_next_rfc3339nano_local": json_time_ok(state_rec["next"]),
        "audit_next_rfc3339nano_local": json_time_ok(failed_audit["next"]),
        "text_next_millis_local": millis_time_ok(text_next),
        "text_next_equals_audit_next": text_next == failed_audit["next"],
        "resumed_text_next_millis_local": millis_time_ok(resumed_text_next),
        "resumed_audit_next_rfc3339nano_local": json_time_ok(resumed_audit["next"]),
    }
    summary = {
        "steps": steps,
        "restore_state1": norm_text(restore_state1, root, binary),
        "restore_state2": norm_text(restore_state2, root, binary),
        "daemon1_log": lines_of(p / "daemon1.log"),
        "daemon2_log": lines_of(p / "daemon2.log"),
        "audit": lines_of(audit_path, audit_mark),
        "time_forms": time_forms,
        "formats": formats,
        "hung_project_load": hung_project_load,
    }
    text = json.dumps(summary, indent=1) + "\n"
    if verify:
        if not out.is_file() or out.read_text() != text:
            raise SystemExit("record_timeout_go.py: Go output differs from " + str(out))
    else:
        out.write_text(text)
        print(out)


main()

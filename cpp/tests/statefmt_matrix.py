#!/usr/bin/env python3
"""Record and verify Go/C++ daemon state-format refusal behaviour.

The script owns every daemon PID it starts.  Each socket and process wait uses
select/poll deadlines; on a failed daemon wait it terminates only that PID.
"""
import argparse
import base64
import json
import os
import re
import select
import shutil
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import time

REQUESTS = [["status"], ["sweep"], ["up"]]
CASES = ("future", "unreadable", "hung", "absent", "current")


def norm_text(text, root, exact):
    if root:
        text = text.replace(root, "<fixture>")
    # The daemon runs in the caller's cgroup; the session scope name is the
    # caller's (tmux-spawn-<uuid>.scope), not the daemon's behaviour.
    text = re.sub(r"/app\.slice/[^:\s]+\.scope", "/app.slice/<scope>.scope", text)
    text = re.sub(r"time=[^ ]+", "time=<time>", text)
    text = re.sub(r"pid=[^ ]+", "pid=<pid>", text)
    text = re.sub(r"(?:invocation|request)=[^ ]+", lambda m: m.group(0).split("=")[0] + "=<id>", text)
    if not exact:
        # A committed golden was recorded on a clean tree; the live release
        # id carries "+dirty" when the tree is modified (identity.go:42-44).
        # Normalise the id and its optional suffix on both sides.
        text = re.sub(r"[0-9a-f]{12}(?:\+dirty)?", "<release>", text)
    text = re.sub(r"pids [0-9,]+", "pids <pids>", text)
    text = re.sub(r"has not returned for [0-9.]+s", "has not returned for <elapsed>", text)
    text = re.sub(r'"ref":"[0-9a-f]+"', '"ref":"<ref>"', text)
    text = re.sub(r"argv\.ref=[0-9a-f]+", "argv.ref=<ref>", text)
    return text


VOLATILE = {"time", "pid", "invocation", "request", "ref"}


def scrub(value):
    if isinstance(value, dict):
        return {key: "<" + key + ">" if key in VOLATILE else scrub(item) for key, item in value.items()}
    if isinstance(value, list):
        return [scrub(item) for item in value]
    return value


def audit_lines(text):
    return [scrub(json.loads(line)) for line in text.splitlines() if line]


def norm(value, root, exact):
    if isinstance(value, str):
        return norm_text(value, root, exact)
    if isinstance(value, list):
        return [norm(item, root, exact) for item in value]
    if isinstance(value, dict):
        return {key: norm(item, root, exact) for key, item in value.items()}
    return value


def read_file(path):
    try:
        with open(path, "rb") as f:
            return f.read().decode(errors="replace")
    except FileNotFoundError:
        return ""


# The daemon's own readiness records: Go logs "daemon listening" once it
# serves and "daemon listening (refusing every request)" when it refuses at
# start; both daemons log "control socket open; refusing requests until the
# start completes" right after binding. A daemon is ready when its socket
# appears or one of these lines is in its log.
READY_LOG_LINES = (
    'msg="daemon listening (refusing every request)"',
    'msg="control socket open; refusing requests until the start completes"',
    'msg="daemon listening"',
)


def wait_path(path, proc, seconds):
    end = time.monotonic() + seconds
    log = getattr(proc, "_log", None)
    while time.monotonic() < end:
        if proc.poll() is not None:
            raise RuntimeError("daemon exited before listener: " + (read_file(log) if log else ""))
        if os.path.exists(path):
            return
        if log and any(line in read_file(log) for line in READY_LOG_LINES):
            return
        time.sleep(.005)
    raise RuntimeError("daemon did not become ready within bound; log:\n" + (read_file(log) if log else ""))


def request(sockpath, argv):
    client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    end = time.monotonic() + 2
    while True:
        try:
            client.connect(sockpath)
            break
        except ConnectionRefusedError:
            if time.monotonic() >= end:
                raise
            time.sleep(.005)
    fds = []
    try:
        for name in ("stdin", "stdout", "stderr"):
            fds.append(os.open(os.devnull, os.O_RDWR | os.O_CLOEXEC))
        rights = __import__("array").array("i", fds)
        client.sendmsg([json.dumps({"argv": argv}).encode() + b"\n"], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, rights)])
        ready, _, _ = select.select([client], [], [], 5)
        if not ready:
            return {"exit": -1, "error": "reply deadline"}
        raw = client.recv(65536)
        try:
            return json.loads(raw)
        except json.JSONDecodeError:
            return {"exit": -1, "error": raw.decode(errors="replace")}
    finally:
        client.close()
        for fd in fds:
            os.close(fd)


def stop(proc):
    if proc.poll() is None:
        os.kill(proc.pid, signal.SIGTERM)
        end = time.monotonic() + 2
        while time.monotonic() < end:
            if proc.poll() is not None:
                return
            time.sleep(.005)
        os.kill(proc.pid, signal.SIGKILL)
    proc.wait()


def config_args(root):
    return ["init", "-config", root + "/config.json", "-root", root + "/root", "-socket", root + "/plugin.sock",
            "-state", root + "/state", "-view", root + "/view", "-projects", root + "/projects", "-project-path", root,
            "-control", root + "/control.sock", "-log-file", root + "/audit.jsonl", "-user-quota", "off",
            "-min-free-bytes", "0", "-request-timeout", "1", "-cleanup-timeout", "1", "-readonly-plugin-timeout", "5",
            "-reap-interval", "3600", "-maintenance-interval", "3600", "-maintenance-min-interval", "3600",
            "-max-clients", "4", "-max-clients-per-uid", "4", "-read-only-clients", "1"]


def fixture(go, root, case):
    built = subprocess.run([go, *config_args(root)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    if built.returncode:
        raise RuntimeError("Go init failed: " + built.stderr)
    format_path = root + "/state/format_version"
    if case == "future":
        open(format_path, "w").write("999\n")
    elif case == "unreadable":
        os.unlink(format_path)
        os.mkdir(format_path, 0o700)
    elif case == "hung":
        os.unlink(format_path)
        os.mkfifo(format_path, 0o600)
    elif case == "absent":
        os.unlink(format_path)


def run_daemon(program, kind, root, case):
    log = root + "/daemon.log"
    argv = [program, "daemon", "-config", root + "/config.json"] if kind == "go" else [program, "--control", root + "/control.sock", "--config", root + "/config.json", "--request-timeout-seconds", "1"]
    with open(log, "wb") as output:
        proc = subprocess.Popen(argv, stdout=output, stderr=output)
    proc._log = log
    sock = root + "/control.sock"
    try:
        try:
            # Generous: under load the state writes before listen have stalled
            # for 8 s and beyond; the daemon's own readiness is the signal.
            wait_path(sock, proc, 120)
        except RuntimeError as error:
            raise RuntimeError(kind + " " + case + ": " + str(error)) from None
        replies = []
        for count, request_argv in enumerate(REQUESTS, 1):
            replies.append(request(sock, request_argv))
            if replies[-1].get("exit") == 75 and case not in ("absent", "current"):
                # Each refusal is logged by its own worker after the reply;
                # wait for this one so the next request cannot overtake it.
                end = time.monotonic() + 3
                while read_file(log).count("client request refused: state format") < count:
                    if time.monotonic() >= end:
                        raise RuntimeError(kind + " " + case + ": refusal record missing:\n" + read_file(log))
                    time.sleep(.005)
        # Go's audit writer drains asynchronously. Let both writers flush the
        # final refusal before sending the daemon its stop signal.
        time.sleep(.2)
    finally:
        stop(proc)
    disk = {}
    for leaf in ("format_version", "daemon.json", "format_migrations.log"):
        path = root + "/state/" + leaf
        if os.path.isfile(path):
            disk[leaf] = read_file(path)
        elif os.path.exists(path):
            disk[leaf] = "<nonregular>"
    # Go's daemon defer writes "daemon stopped" on every return
    # (daemon.go:246-252), so the stop record is deterministic and compared.
    # Only "daemon stopping", logged by Go's signal goroutine, raced in one
    # hung-case run and not in the next, and is dropped.
    def stop_line(text):
        return "\"daemon stopping\"" in text
    stderr = "".join(line for line in read_file(log).splitlines(True) if not stop_line(line))
    audit = [line for line in audit_lines(read_file(root + "/audit.jsonl")) if line.get("msg") != "daemon stopping"]
    argv = audit_lines(read_file(root + "/audit-argv.jsonl"))
    if case in ("absent", "current"):
        # A served daemon's start (recovery, plugin probe, request children)
        # is outside the format step and its replies depend on how far that
        # start got (75 "starting since", a plugin timeout, or served). Keep
        # only what the format step owns: no format line in any stream, no
        # format refusal in any reply, and format_version on disk.
        def format_line(text):
            return "state format" in text or "refusing every request" in text
        stderr = "".join(line for line in stderr.splitlines(True) if format_line(line))
        audit = [line for line in audit if format_line(json.dumps(line))]
        argv = None
        disk.pop("daemon.json", None)
        replies = [{"format_refusal": "state format" in str(reply.get("error", ""))} for reply in replies]
    return {"replies": replies, "stderr": stderr, "audit": audit, "argv": argv, "disk": disk}


def run_all(go, cpp, base, kind):
    program = go if kind == "go" else cpp
    result = {}
    for case in CASES:
        root = os.path.join(base, kind, case)
        # The plugin socket lives here, and the daemon refuses a socket directory that is not 0700.
        os.makedirs(root, mode=0o700)
        fixture(go, root, case)
        result[case] = run_daemon(program, kind, root, case)
    return result


def norm_matrix(result, base, kind, exact):
    return {case: norm(result[case], os.path.join(base, kind, case), exact) for case in CASES}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--control", required=True)
    parser.add_argument("--repo", required=True)
    parser.add_argument("--golden", required=True)
    parser.add_argument("--record", action="store_true")
    parser.add_argument("--keep", action="store_true", help="keep the fixture tree and print its path")
    args = parser.parse_args()
    scratch = os.environ.get("OVERLAYFS_PIPELINE_SCRATCH")
    if not scratch or not os.path.isabs(scratch):
        raise RuntimeError("OVERLAYFS_PIPELINE_SCRATCH must be absolute")
    work = tempfile.mkdtemp(prefix="statefmt-matrix-", dir=scratch)
    try:
        go = os.path.join(work, "workspaced")
        env = dict(os.environ, GO111MODULE="on")
        built = subprocess.run(["/usr/bin/go", "build", "-o", go, "./cmd/workspaced"], cwd=args.repo, env=env,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if built.returncode:
            raise RuntimeError("Go build failed:\n" + built.stdout)
        go_raw = run_all(go, args.control, work, "go")
        go_golden = norm_matrix(go_raw, work, "go", False)
        if args.record:
            with open(args.golden, "w") as f:
                json.dump(go_golden, f, indent=2, sort_keys=True)
                f.write("\n")
        else:
            with open(args.golden) as f:
                expected = json.load(f)
            expected = norm_matrix(expected, work, "go", False)
            if go_golden != expected:
                for case in CASES:
                    if go_golden.get(case) != expected.get(case):
                        raise RuntimeError("Go matrix differs from committed golden in " + case +
                                           "\nGOLDEN=" + json.dumps(expected.get(case), indent=2, sort_keys=True) +
                                           "\nGO=" + json.dumps(go_golden.get(case), indent=2, sort_keys=True))
                raise RuntimeError("Go matrix differs from committed golden")
        cpp_raw = run_all(go, args.control, work, "cpp")
        # Live Go and live C++ run on the same tree, so their releases must
        # agree exactly, "+dirty" included; only the volatile fields are masked.
        go_exact = norm_matrix(go_raw, work, "go", True)
        cpp_exact = norm_matrix(cpp_raw, work, "cpp", True)
        if cpp_exact != go_exact:
            for case in CASES:
                if cpp_exact[case] != go_exact[case]:
                    raise RuntimeError("C++ matrix differs from live Go in " + case +
                                       "\nGO=" + json.dumps(go_exact[case], indent=2, sort_keys=True) +
                                       "\nCXX=" + json.dumps(cpp_exact[case], indent=2, sort_keys=True))
            raise RuntimeError("C++ matrix differs from live Go")
        print("StateFormat.GoCppMatrix cases=5 equal=5 diff=0")
    finally:
        if args.keep:
            print("statefmt-matrix kept " + work, file=sys.stderr)
        else:
            shutil.rmtree(work)

if __name__ == "__main__":
    main()

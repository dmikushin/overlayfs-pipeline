#!/usr/bin/env python3
"""Record the Go workspace front-end and verify wscore_client against it.

The recorder owns a Unix socket under its temporary directory, reads the exact
JSON request line the client sends, and returns one successful control reply.
It never uses a socket below /run.  `--record` runs only the Go oracle;
`--verify` runs only the C++ client and compares all observable results.
"""
import argparse
import json
import os
import re
import shutil
import socket
import subprocess
import tempfile
import threading


CASES = [
    ("empty", []),
    ("help", ["--help"]),
    ("unknown", ["frobnicate"]),
    ("status", ["status"]),
    ("status-flags", ["status", "-json"]),
    ("explain", ["explain", "0123456789ab"]),
    ("list", ["list"]),
    ("head", ["head"]),
    ("config-project", ["config", "alpha"]),
    ("config-flags", ["config", "-json", "alpha"]),
    ("service-logs-request", ["service-logs", "0123456789ab"]),
    ("service-logs-project", ["service-logs", "alpha"]),
    ("service-logs-flags", ["service-logs", "-full-argv", "alpha"]),
    ("sweep", ["sweep", "-json"]),
    ("sweep-apply", ["sweep", "-apply"]),
    ("sweep-after-dash", ["sweep", "--", "-apply"]),
    ("folder-ls", ["folder", "ls"]),
    ("folder-ls-json", ["folder", "ls", "-json"]),
    ("folder-release", ["folder", "release", "folder-123"]),
    ("folder-status", ["folder", "status", "folder-123"]),
    ("folder-create", ["folder", "create", "-project", "alpha", "-name", "folder-123"]),
    ("folder-create-json", ["folder", "create", "-project=alpha", "-name=folder-123", "-json"]),
    ("folder-lease", ["folder", "lease", "folder-123", "-pid", "42", "-label", "worker", "-json"]),
    ("folder-unlease", ["folder", "unlease", "folder-123", "-pid=42"]),
    ("folder-rechain", ["folder", "rechain", "folder-123", "-base", "HEAD", "-json"]),
    ("folder-rechain-hex", ["folder", "rechain", "folder-123", "-base", "0123456789abcdef0123456789abcdef01234567"]),
    ("folder-help", ["folder", "-h"]),
    ("folder-create-help", ["folder", "create", "-h"]),
    ("folder-status-json-after", ["folder", "status", "folder-123", "-json"]),
    ("folder-json-before-id", ["folder", "release", "-json", "folder-123"]),
    ("folder-create-dashdash", ["folder", "create", "--project", "alpha", "--name", "folder-123"]),
    ("folder-create-noname", ["folder", "create", "-project", "alpha"]),
    ("folder-lease-nopid", ["folder", "lease", "folder-123"]),
    ("folder-lease-label-equals", ["folder", "lease", "folder-123", "-pid", "42", "-label=worker"]),
    ("folder-release-two", ["folder", "release", "a", "b"]),
    ("folder-ls-extra", ["folder", "ls", "x"]),
    ("folder-rechain-nobase", ["folder", "rechain", "folder-123"]),
    ("up-file", ["up", "-f", "project.yml"]),
    ("up-file-equals", ["up", "-f=project.yml"]),
]


def normalize(text):
    text = re.sub(r"time=[^ ]+", "time=TIME", text)
    text = re.sub(r"(?:request|invocation)=[0-9a-f]+", lambda m: m.group(0).split("=")[0] + "=ID", text)
    text = re.sub(r"pid=[0-9]+", "pid=PID", text)
    return re.sub(r"\(default [0-9]+\)", "(default PID)", text)


def normalize_request(text):
    request = json.loads(text)
    argv = request.get("argv", [])
    for index, word in enumerate(argv):
        if word == "-pid" and index + 1 < len(argv):
            argv[index + 1] = "PID"
        elif re.fullmatch(r"alpha-[0-9a-f]{8}", word):
            argv[index] = "alpha-ID"
    return json.dumps(request, separators=(",", ":")) + "\n"


def receive_request(listener):
    conn, _ = listener.accept()
    try:
        line, ancillary, _, _ = conn.recvmsg(1 << 20, socket.CMSG_SPACE(16 * 4))
        for level, kind, data in ancillary:
            if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                for offset in range(0, len(data), 4):
                    fd = int.from_bytes(data[offset:offset + 4], byteorder="little", signed=True)
                    if fd >= 0:
                        os.close(fd)
        try:
            conn.sendall(b'{"exit":0}\n')
        except BrokenPipeError:
            pass
        return line
    finally:
        conn.close()


def git_fixture(root):
    repo = os.path.join(root, "repo")
    os.mkdir(repo)
    env = {"PATH": os.environ["PATH"], "GIT_CONFIG_NOSYSTEM": "1", "HOME": root,
           "GIT_AUTHOR_DATE": "2001-02-03T04:05:06+00:00", "GIT_COMMITTER_DATE": "2001-02-03T04:05:06+00:00"}
    for args in (["git", "init", "-q"], ["git", "config", "user.name", "wscli"], ["git", "config", "user.email", "wscli@example.invalid"],
                 ["git", "commit", "--allow-empty", "-qm", "initial"]):
        subprocess.run(args, cwd=repo, env=env, check=True)
    return repo


def run_case(program, cpp, name, args, root, repo):
    path = os.path.join(root, name + ".sock")
    listener = socket.socket(socket.AF_UNIX)
    listener.bind(path)
    listener.listen(1)
    env = {"PATH": os.environ["PATH"], "HOME": root, "BUILD_SNAPSHOTTER_CONTROL": path}
    with open(os.path.join(root, "project.yml"), "wb") as project:
        project.write(b"project: alpha\n")
    command = [program]
    if cpp:
        command += ["--program", "workspace", "--"]
    command += args
    try:
        received = []
        def receive():
            received.append(receive_request(listener))
        receiver = threading.Thread(target=receive)
        receiver.start()
        process = subprocess.Popen(command, cwd=repo if name == "folder-rechain" else root, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        stdout, stderr = process.communicate()
        if receiver.is_alive():
            wake = socket.socket(socket.AF_UNIX)
            wake.connect(path)
            wake.close()
        receiver.join()
        request = received[0] or None
        if request is not None:
            request = normalize_request(request.decode("utf-8", errors="surrogateescape"))
        return {"exit": process.returncode, "stdout": normalize(stdout.decode("utf-8", errors="surrogateescape")),
                "stderr": normalize(stderr.decode("utf-8", errors="surrogateescape")), "request": request}
    finally:
        listener.close()
        try:
            os.unlink(path)
        except FileNotFoundError:
            pass


def record(program, cpp):
    scratch = os.environ.get("OVERLAYFS_PIPELINE_SCRATCH")
    if not scratch:
        raise RuntimeError("OVERLAYFS_PIPELINE_SCRATCH is required")
    root = tempfile.mkdtemp(prefix="wscli-", dir=scratch)
    try:
        repo = git_fixture(root)
        return {name: run_case(program, cpp, name, args, root, repo) for name, args in CASES}
    finally:
        shutil.rmtree(root)


def main():
    parser = argparse.ArgumentParser()
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--record", metavar="GO")
    action.add_argument("--verify", metavar="CPP")
    parser.add_argument("--golden", required=True)
    ns = parser.parse_args()
    if ns.record:
        with open(ns.golden, "w", encoding="utf-8") as stream:
            json.dump(record(ns.record, False), stream, indent=2, sort_keys=True)
            stream.write("\n")
        return 0
    expected = json.load(open(ns.golden, encoding="utf-8"))
    actual = record(ns.verify, True)
    failed = [name for name in expected if expected[name] != actual.get(name)]
    if failed:
        for name in failed:
            print(f"{name}: expected={expected[name]!r} actual={actual.get(name)!r}")
        return 1
    print(f"wscli Go equality: {len(actual)}/{len(expected)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Record the Go workspace front-end and verify wscore_client against it.

The recorder owns a Unix socket under its temporary directory, reads the exact
JSON request line the client sends, and returns one successful control reply.
It never uses a socket below /run.  `--record` runs only the Go oracle;
`--verify` runs only the C++ client and compares all observable results.
"""
import argparse
import base64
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
    ("folder-create-base-published", ["folder", "create", "-project", "alpha", "-name", "folder-123", "-base", "HEAD"]),
    ("folder-create-base-submodule", ["folder", "create", "-project", "alpha", "-name", "folder-123", "-base", "HEAD"]),
    ("folder-create-base-equal-published", ["folder", "create", "-project", "alpha", "-name", "folder-123", "-base", "HEAD"]),
    ("up-file", ["up", "-f", "project.yml"]),
    ("up-file-equals", ["up", "-f=project.yml"]),
    # Additional Go-flag cases from the independent probe.  These remain in
    # this checked-in oracle rather than relying on its ad-hoc driver.
    ("folder-json-equals-true", ["folder", "ls", "-json=true"]),
    ("folder-pid-nonint", ["folder", "lease", "folder-123", "-pid", "abc"]),
    ("folder-pid-leading-zero", ["folder", "unlease", "folder-123", "--pid=007"]),
    ("folder-dashdash-positional", ["folder", "release", "--", "-x"]),
    ("folder-undefined-flag", ["folder", "status", "folder-123", "-zap"]),
    ("folder-help-late", ["folder", "create", "-project", "alpha", "-h"]),
    ("folder-need-project", ["folder", "create", "--project"]),
    ("folder-rechain-bad-revision", ["folder", "rechain", "folder-123", "-base", "nosuchrev"]),
    ("folder-rechain-revision", ["folder", "rechain", "folder-123", "-base=HEAD", "-json"]),
    ("folder-create-generated", ["folder", "create", "-project=alpha"]),
    ("folder-create-bad-revision", ["folder", "create", "-project", "alpha", "-base", "nosuch"]),
    ("up-positional-then-flag", ["up", "extra", "-f", "nope.yml"]),
    ("up-f-needs-argument", ["up", "-f"]),
    ("up-dir-slash", ["up", "-dir", "d/", "-f", "nope.yml"]),
    ("up-dir-dot", ["up", "-dir", ".", "-f", "nope.yml"]),
    ("up-dashdash", ["up", "--", "-f", "nope.yml"]),
    ("up-container-help", ["up", "-name", "x", "-h"]),
    # probe3's Go-flag corner cases (c01-c24).
    ("folder-json-false-separate", ["folder", "ls", "-json", "false"]),
    ("folder-pid-equals-negative", ["folder", "lease", "folder-123", "-pid=-1"]),
    ("folder-pid-hex", ["folder", "lease", "folder-123", "-pid", "0x10"]),
    ("folder-pid-2pow32p1", ["folder", "lease", "folder-123", "-pid", "4294967297"]),
    ("folder-pid-leading-space", ["folder", "lease", "folder-123", "-pid", " 7"]),
    ("folder-pid-binary", ["folder", "lease", "folder-123", "-pid", "0b101"]),
    ("folder-pid-underscore", ["folder", "lease", "folder-123", "-pid", "1_000"]),
    ("folder-pid-overflow", ["folder", "lease", "folder-123", "-pid", "99999999999999999999"]),
    ("folder-unlease-pid-plus", ["folder", "unlease", "folder-123", "-pid", "+7"]),
    ("folder-label-repeat", ["folder", "lease", "folder-123", "-label", "a", "--label=b", "-pid", "3"]),
    ("folder-release-dash", ["folder", "release", "-"]),
    ("folder-create-empty-name", ["folder", "create", "--name=", "-project", "alpha"]),
    ("folder-label-unicode", ["folder", "lease", "folder-123", "-pid", "5", "-label", "naïve-✓-😀"]),
    ("folder-status-long-id", ["folder", "status", "x" * 100000]),
    ("folder-json-invalid", ["folder", "ls", "-json=maybe"]),
    ("up-f-repeat", ["up", "-f", "nope.yml", "-f", "project.yml"]),
    ("up-source-empty", ["up", "-source=", "-f", "project.yml"]),
    ("up-dash", ["up", "-"]),
    ("up-dir-empty", ["up", "-dir=", "-f", "project.yml"]),
    ("up-bad-syntax", ["up", "--=x"]),
    ("up-long-f", ["up", "-f", "x" * 100000]),
    ("up-unicode-f", ["up", "-f", "проект.yml"]),
    ("up-name-empty-help", ["up", "--name=", "-h"]),
    ("folder-pid-octal", ["folder", "lease", "folder-123", "-pid", "010"]),
]


def normalize(text):
    text = re.sub(r"time=[^ ]+", "time=TIME", text)
    text = re.sub(r"(?:request|invocation)=[0-9a-f]+", lambda m: m.group(0).split("=")[0] + "=ID", text)
    text = re.sub(r"pid=[0-9]+", "pid=PID", text)
    return re.sub(r"\(default [0-9]+\)", "(default PID)", text)


def normalize_request(text):
    request = json.loads(text)
    argv = request.get("argv", [])
    default_pid = str(os.getpid())
    for index, word in enumerate(argv):
        if word == "-pid" and index + 1 < len(argv) and argv[index + 1] == default_pid:
            argv[index + 1] = "PID"
        elif re.fullmatch(r"alpha-[0-9a-f]{8}", word):
            argv[index] = "alpha-ID"
    return json.dumps(request, separators=(",", ":")) + "\n"


def receive_request(listener, project_reply=None):
    conn, _ = listener.accept()
    try:
        line, ancillary, _, _ = conn.recvmsg(1 << 20, socket.CMSG_SPACE(16 * 4))
        while line and not line.endswith(b"\n"):
            more = conn.recv(1 << 20)
            if not more:
                break
            line += more
        fds = []
        for level, kind, data in ancillary:
            if level == socket.SOL_SOCKET and kind == socket.SCM_RIGHTS:
                for offset in range(0, len(data), 4):
                    fds.append(int.from_bytes(data[offset:offset + 4], byteorder="little", signed=True))
        if not line:
            return None
        request = json.loads(line)
        if project_reply is not None and request.get("argv", [None])[0] == "project":
            os.write(fds[1], project_reply.encode())
        payloads = []
        for fd in fds[3:]:
            payloads.append(base64.b64encode(os.read(fd, 1 << 24)).decode())
        for fd in fds:
            os.close(fd)
        try:
            conn.sendall(b'{"exit":0}\n')
        except BrokenPipeError:
            pass
        return {"line": line, "payloads": payloads}
    finally:
        conn.close()


def git_fixture(root):
    repo = os.path.join(root, "repo")
    os.mkdir(repo)
    env = {"PATH": os.environ["PATH"], "GIT_CONFIG_NOSYSTEM": "1", "HOME": root, "LC_ALL": "C", "TZ": "UTC",
           "GIT_AUTHOR_NAME": "wscli", "GIT_AUTHOR_EMAIL": "wscli@example.invalid",
           "GIT_COMMITTER_NAME": "wscli", "GIT_COMMITTER_EMAIL": "wscli@example.invalid",
           "GIT_AUTHOR_DATE": "2001-02-03T04:05:06+00:00", "GIT_COMMITTER_DATE": "2001-02-03T04:05:06+00:00"}
    for args in (["git", "init", "-q"], ["git", "config", "user.name", "wscli"], ["git", "config", "user.email", "wscli@example.invalid"],
                 ["git", "commit", "--allow-empty", "-qm", "initial"]):
        subprocess.run(args, cwd=repo, env=env, check=True)
    return repo, env


def fixture_project(root, repo, env, name):
    canonical = os.path.join(root, name + ".git")
    if name == "folder-create-base-submodule":
        module = os.path.join(root, "module")
        os.mkdir(module)
        for args in (["git", "init", "-q"], ["git", "config", "user.name", "wscli"], ["git", "config", "user.email", "wscli@example.invalid"],
                     ["git", "commit", "--allow-empty", "-qm", "module"]):
            subprocess.run(args, cwd=module, env=env, check=True)
        oid = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=module, env=env, text=True).strip()
        os.makedirs(os.path.join(repo, ".git", "modules"))
        subprocess.run(["git", "clone", "-q", module, os.path.join(repo, ".git", "modules", "sub")], env=env, check=True)
        with open(os.path.join(repo, ".gitmodules"), "w", encoding="utf-8") as stream:
            stream.write('[submodule "sub"]\n\tpath = sub\n')
        subprocess.run(["git", "add", ".gitmodules"], cwd=repo, env=env, check=True)
        subprocess.run(["git", "update-index", "--add", "--cacheinfo", "160000," + oid + ",sub"], cwd=repo, env=env, check=True)
        subprocess.run(["git", "commit", "-qm", "submodule"], cwd=repo, env=env, check=True)
    published = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=repo, env=env, text=True).strip()
    if name != "folder-create-base-equal-published":
        with open(os.path.join(repo, "candidate"), "w", encoding="utf-8") as stream:
            stream.write(name + "\n")
        subprocess.run(["git", "add", "candidate"], cwd=repo, env=env, check=True)
        subprocess.run(["git", "commit", "-qm", "candidate"], cwd=repo, env=env, check=True)
    subprocess.run(["git", "init", "--bare", "-q", canonical], env=env, check=True)
    subprocess.run(["git", "push", "-q", canonical, published + ":refs/heads/published"], cwd=repo, env=env, check=True)
    return canonical


def run_case(program, cpp, name, args, root, repo, env):
    path = os.path.join(root, name + ".sock")
    listener = socket.socket(socket.AF_UNIX)
    listener.bind(path)
    listener.listen(1)
    execution_env = {**env, "BUILD_SNAPSHOTTER_CONTROL": path}
    with open(os.path.join(root, "project.yml"), "wb") as project:
        project.write(b"project: alpha\n")
    command = [program]
    if cpp:
        command += ["--program", "workspace", "--"]
    command += args
    try:
        received = []
        project = name.startswith("folder-create-base-")
        canonical = fixture_project(root, repo, env, name) if project else None
        project_reply = "repo=" + canonical + "\nref=refs/heads/published\n" if project else None
        def receive():
            received.append(receive_request(listener, project_reply))
            if project:
                received.append(receive_request(listener, project_reply))
        receiver = threading.Thread(target=receive)
        receiver.start()
        process = subprocess.Popen(command, cwd=repo if name.startswith("folder-") else root, env=execution_env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        stdout, stderr = process.communicate()
        if receiver.is_alive():
            wake = socket.socket(socket.AF_UNIX)
            wake.connect(path)
            wake.close()
        receiver.join()
        requests = received or [None]
        final = requests[-1]
        request = None if final is None else normalize_request(final["line"].decode("utf-8", errors="surrogateescape"))
        payloads = [] if final is None else final["payloads"]
        observed = {"exit": process.returncode, "stdout": normalize(stdout.decode("utf-8", errors="surrogateescape")),
                    "stderr": normalize(stderr.decode("utf-8", errors="surrogateescape")), "request": request}
        if project:
            observed["payloads"] = payloads
        return observed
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
        repo, env = git_fixture(root)
        return {name: run_case(program, cpp, name, args, root, repo, env) for name, args in CASES}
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

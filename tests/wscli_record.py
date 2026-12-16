#!/usr/bin/env python3
"""Record the Go workspace front-end and verify wscore_client against it.

The recorder owns a Unix socket under its temporary directory, reads the exact
JSON request line the client sends, and returns scripted control replies.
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
    # `workspace git` (internal/engine/workspace_git.go): refusal forms,
    # `git ls` and `git rm` against scripted daemon replies, and
    # `git create` sending the project file and source streams.
    ("git-bare", ["git"]),
    ("git-unknown-sub", ["git", "status"]),
    ("git-ls-extra", ["git", "ls", "extra"]),
    ("git-rm-noargs", ["git", "rm"]),
    ("git-rm-two", ["git", "rm", "a", "b"]),
    ("git-create-noargs", ["git", "create"]),
    ("git-create-onearg", ["git", "create", "v"]),
    ("git-create-three", ["git", "create", "v", "ROOT/repo", "extra"]),
    ("git-create-bad-name", ["git", "create", "Bad", "ROOT/repo"]),
    ("git-create-name-49", ["git", "create", "a" * 49, "ROOT/repo"]),
    ("git-create-name-48", ["git", "create", "a" * 48, "ROOT/nope", "--git-root", "ROOT/gits"]),
    ("git-create-missing-root", ["git", "create", "v", "ROOT/repo"]),
    ("git-create-empty-root", ["git", "create", "--git-root=", "v", "ROOT/repo"]),
    ("git-create-flag-novalue", ["git", "create", "v", "ROOT/repo", "--git-root"]),
    ("git-create-dir-absent", ["git", "create", "--git-root", "ROOT/gits", "v", "ROOT/absent"]),
    ("git-create-dir-file", ["git", "create", "--git-root", "ROOT/gits", "v", "ROOT/plainfile"]),
    ("git-rm-bad-name", ["git", "rm", "Bad"]),
    ("git-rm-name-49", ["git", "rm", "a" * 49]),
    ("git-rm-name-65", ["git", "rm", "a" * 65]),
    ("git-ls-basic", ["git", "ls"]),
    ("git-ls-trim", ["git", "ls"]),
    ("git-ls-empty", ["git", "ls"]),
    ("git-ls-project-fails", ["git", "ls"]),
    ("git-ls-project-refused", ["git", "ls"]),
    ("git-ls-folder-no-json", ["git", "ls"]),
    ("git-ls-folder-bad-json", ["git", "ls"]),
    ("git-ls-folder-fails", ["git", "ls"]),
    ("git-ls-root-flag", ["git", "--git-root", "ROOT/gits", "ls"]),
    ("git-rm-absent", ["git", "rm", "vola"]),
    ("git-rm-referenced-container", ["git", "rm", "vola"]),
    ("git-rm-referenced-nocontainer", ["git", "rm", "vola"]),
    ("git-rm-referenced-two", ["git", "rm", "vola"]),
    ("git-rm-state-invalid", ["git", "rm", "vola"]),
    ("git-rm-other-project", ["git", "rm", "vola"]),
    ("git-rm-remove", ["git", "rm", "vola"]),
    ("git-rm-down-fails", ["git", "rm", "vola"]),
    ("git-rm-down-refused", ["git", "rm", "vola"]),
    ("git-create-ok", ["git", "create", "--git-root", "ROOT/gits", "v", "gitrepo"]),
    ("git-create-ok-equals", ["git", "create", "--git-root=ROOT/gits", "v", "gitrepo"]),
    ("git-create-ok-flag-last", ["git", "create", "v", "gitrepo", "--git-root", "ROOT/gits"]),
    ("git-create-ok-env", ["git", "create", "v", "gitrepo"]),
    ("git-create-trailing-slash", ["git", "create", "--git-root", "ROOT/gits///", "v", "gitrepo"]),
    ("git-create-dot-dir", ["git", "create", "--git-root", "ROOT/gits", "v", "."]),
    ("git-create-up-fails", ["git", "create", "--git-root", "ROOT/gits", "v", "gitrepo"]),
    ("git-create-up-refused", ["git", "create", "--git-root", "ROOT/gits", "v", "gitrepo"]),
    ("git-create-not-repo", ["git", "create", "--git-root", "ROOT/gits", "v", "ROOT/plain"]),
    ("git-create-runtime-blocked", ["git", "create", "--git-root", "ROOT/gits", "v", "gitrepo"]),
]


def write_workspace_record(case_root, name, attachments):
    directory = os.path.join(case_root, "state", "overlayfs-pipeline", "workspaces")
    os.makedirs(directory, exist_ok=True)
    record = {"name": name, "uid": os.getuid(), "unit": "overlayfs-workspace-" + name + ".service",
              "attachments": attachments, "caches": []}
    with open(os.path.join(directory, name + ".json"), "w", encoding="utf-8") as stream:
        json.dump(record, stream, indent=1)
        stream.write("\n")


def make_dir(case_root, name):
    os.makedirs(os.path.join(case_root, name), exist_ok=True)


def make_file(case_root, name):
    with open(os.path.join(case_root, name), "w", encoding="utf-8") as stream:
        stream.write("x")


def setup_records(*records):
    def setup(case_root, root, repo):
        for name, git, folder in records:
            write_workspace_record(case_root, name, [{"git": git, "target": "/a", "folder": folder}])
    return setup


def folders_json(*folders):
    return json.dumps({"folders": [{"id": fid, "project": project} for fid, project in folders]})


CASE_CONFIG = {
    "git-create-dir-file": {"setup": lambda c, r, p: make_file(c, "plainfile")},
    "git-create-missing-root": {"env": {"WORKSPACE_GIT_ROOT": None}},
    "git-create-empty-root": {"env": {"WORKSPACE_GIT_ROOT": "ROOT/gits"}},
    "git-rm-name-49": {"script": [{"argv": ["project"], "stdout": ""}]},
    "git-ls-basic": {"script": [
        {"argv": ["project"], "stdout": "volb\nvola\nvolc\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": folders_json(("folder-1", "vola"), ("folder-2", "vola"))},
    ]},
    "git-ls-trim": {"script": [
        {"argv": ["project"], "stdout": "  vola  \n\n\tvolb\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": '{"folders":[]}'},
    ]},
    "git-ls-empty": {"script": [
        {"argv": ["project"], "stdout": ""},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": '{"folders":[]}'},
    ]},
    "git-ls-project-fails": {"script": [{"argv": ["project"], "exit": 1, "stdout": "boom\n"}]},
    "git-ls-project-refused": {"script": [{"argv": ["project"], "exit": 3, "error": "nope", "request": "r1"}]},
    "git-ls-folder-no-json": {"script": [
        {"argv": ["project"], "stdout": "a\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": ""},
    ]},
    "git-ls-folder-bad-json": {"script": [
        {"argv": ["project"], "stdout": "a\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": "{"},
    ]},
    "git-ls-folder-fails": {"script": [
        {"argv": ["project"], "stdout": "a\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "exit": 2, "stdout": "bad\n"},
    ]},
    "git-ls-root-flag": {"script": [
        {"argv": ["project"], "stdout": "vola\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": '{"folders":[]}'},
    ]},
    "git-rm-absent": {"script": [{"argv": ["project"], "stdout": "volb\n"}]},
    "git-rm-referenced-container": {
        "setup": setup_records(("c1", "vola", "folder-123")),
        "script": [
            {"argv": ["project"], "stdout": "vola\nvolb\n"},
            {"argv": ["folder", "-op", "ls", "-json"], "stdout": folders_json(("folder-123", "vola"))},
        ]},
    "git-rm-referenced-nocontainer": {"script": [
        {"argv": ["project"], "stdout": "vola\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": folders_json(("folder-123", "vola"))},
    ]},
    "git-rm-referenced-two": {
        "setup": setup_records(("c2", "vola", "folder-2"), ("c1", "vola", "folder-1")),
        "script": [
            {"argv": ["project"], "stdout": "vola\n"},
            {"argv": ["folder", "-op", "ls", "-json"],
             "stdout": folders_json(("folder-2", "vola"), ("folder-1", "vola"))},
        ]},
    "git-rm-state-invalid": {
        "setup": lambda c, r, p: (write_workspace_record(c, "c9", []),
                                  open(os.path.join(c, "state", "overlayfs-pipeline", "workspaces", "c9.json"), "w").write("{bad")),
        "script": [
            {"argv": ["project"], "stdout": "vola\n"},
            {"argv": ["folder", "-op", "ls", "-json"], "stdout": folders_json(("folder-1", "vola"))},
        ]},
    "git-rm-other-project": {"script": [
        {"argv": ["project"], "stdout": "vola\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": folders_json(("folder-1", "other"))},
        {"argv": ["down", "-project", "vola", "-purge"], "stdout": "project vola is purged\n"},
    ]},
    "git-rm-remove": {"script": [
        {"argv": ["project"], "stdout": "vola\nvolb\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": '{"folders":[]}'},
        {"argv": ["down", "-project", "vola", "-purge"],
         "stdout": "project vola is purged: 2 snapshots released, canonical repository deleted\n"},
    ]},
    "git-rm-down-fails": {"script": [
        {"argv": ["project"], "stdout": "vola\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": '{"folders":[]}'},
        {"argv": ["down", "-project", "vola", "-purge"], "exit": 1, "stdout": "cannot purge\n"},
    ]},
    "git-rm-down-refused": {"script": [
        {"argv": ["project"], "stdout": "vola\n"},
        {"argv": ["folder", "-op", "ls", "-json"], "stdout": '{"folders":[]}'},
        {"argv": ["down", "-project", "vola", "-purge"], "exit": 2, "error": "busy", "request": "r2"},
    ]},
    "git-create-ok-env": {"env": {"WORKSPACE_GIT_ROOT": "ROOT/gits"}, "script": [{"prefix": ["up"], "exit": 0}]},
    "git-create-dot-dir": {"cwd": "gitrepo", "script": [{"prefix": ["up"], "exit": 0}]},
    "git-create-up-fails": {"script": [{"prefix": ["up"], "exit": 7, "stdout": "up says no\n"}]},
    "git-create-up-refused": {"script": [{"prefix": ["up"], "exit": 3, "error": "bad project", "request": "r3"}]},
    "git-create-not-repo": {"setup": lambda c, r, p: make_dir(c, "plain"), "script": []},
    "git-create-runtime-blocked": {"setup": lambda c, r, p: make_file(c, "run"), "script": []},
}
for _name in ("git-create-ok", "git-create-ok-equals", "git-create-ok-flag-last", "git-create-trailing-slash",
              "git-create-ok-env", "git-create-dot-dir", "git-create-up-fails", "git-create-up-refused",
              "git-create-runtime-blocked"):
    CASE_CONFIG.setdefault(_name, {}).setdefault("script", [{"prefix": ["up"], "exit": 0}])


def normalize(text, root=None, case_root=None):
    if case_root:
        text = text.replace(case_root, "CASE")
    if root:
        text = text.replace(root, "ROOT")
    text = re.sub(r"(/git-[^/\s]+-)[0-9]+(\.yml)", r"\1PID\2", text)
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


def write_all(fd, data):
    while data:
        written = os.write(fd, data)
        data = data[written:]


def handle_request(listener, root, case_root, script):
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
            for fd in fds:
                os.close(fd)
            return None
        request = json.loads(line)
        argv = request.get("argv", [])
        payloads = []
        for fd in fds[3:]:
            data = b""
            while True:
                chunk = os.read(fd, 1 << 24)
                if not chunk:
                    break
                data += chunk
            if case_root:
                data = data.replace(case_root.encode(), b"CASE")
            data = data.replace(root.encode(), b"ROOT")
            payloads.append(base64.b64encode(data).decode())
        rule = {}
        for candidate in script:
            if "argv" in candidate and candidate["argv"] == argv:
                rule = candidate
                break
            if "prefix" in candidate and argv[:len(candidate["prefix"])] == candidate["prefix"]:
                rule = candidate
                break
        output = rule.get("stdout", "")
        if output:
            write_all(fds[1], output.encode())
        reply = {"exit": rule.get("exit", 0)}
        if rule.get("error"):
            reply["error"] = rule["error"]
        if rule.get("request"):
            reply["request"] = rule["request"]
        for fd in fds:
            os.close(fd)
        try:
            conn.sendall((json.dumps(reply, separators=(",", ":")) + "\n").encode())
        except BrokenPipeError:
            pass
        return {"line": line, "payloads": payloads}
    finally:
        conn.close()


def git_fixture(root):
    repo = os.path.join(root, "repo")
    env = {"PATH": os.environ["PATH"], "GIT_CONFIG_NOSYSTEM": "1", "HOME": root, "LC_ALL": "C", "TZ": "UTC",
           "GIT_AUTHOR_NAME": "wscli", "GIT_AUTHOR_EMAIL": "wscli@example.invalid",
           "GIT_COMMITTER_NAME": "wscli", "GIT_COMMITTER_EMAIL": "wscli@example.invalid",
           "GIT_AUTHOR_DATE": "2001-02-03T04:05:06+00:00", "GIT_COMMITTER_DATE": "2001-02-03T04:05:06+00:00"}
    for directory in (repo, os.path.join(root, "gitrepo")):
        os.mkdir(directory)
        for args in (["git", "init", "-q"], ["git", "config", "user.name", "wscli"], ["git", "config", "user.email", "wscli@example.invalid"],
                     ["git", "commit", "--allow-empty", "-qm", "initial"]):
            subprocess.run(args, cwd=directory, env=env, check=True)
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


def disk_snapshot(case_root):
    entries = []
    for dirpath, dirnames, filenames in os.walk(case_root):
        dirnames.sort()
        filenames.sort()
        rel = os.path.relpath(dirpath, case_root)
        if rel != ".":
            entries.append(rel + "/")
        for name in filenames:
            entries.append(os.path.relpath(os.path.join(dirpath, name), case_root))
    return sorted(entries)


def run_case(program, cpp, name, args, root, repo, env):
    path = os.path.join(root, name + ".sock")
    listener = socket.socket(socket.AF_UNIX)
    listener.bind(path)
    listener.listen(8)
    git_case = name.startswith("git-")
    config = CASE_CONFIG.get(name, {})
    case_root = os.path.join(root, "cases", name)
    os.makedirs(case_root, exist_ok=True)
    os.makedirs(os.path.join(case_root, "tmp"), exist_ok=True)
    execution_env = {**env, "BUILD_SNAPSHOTTER_CONTROL": path}
    if git_case:
        execution_env.update({"TMPDIR": os.path.join(case_root, "tmp"),
                              "XDG_STATE_HOME": os.path.join(case_root, "state"),
                              "XDG_RUNTIME_DIR": os.path.join(case_root, "run")})
    for key, value in config.get("env", {}).items():
        if value is None:
            execution_env.pop(key, None)
        else:
            execution_env[key] = value.replace("ROOT", case_root) if git_case else value
    if "setup" in config:
        config["setup"](case_root, root, repo)
    resolved_args = [item.replace("ROOT", case_root) for item in args] if git_case else args
    with open(os.path.join(root, "project.yml"), "wb") as project:
        project.write(b"project: alpha\n")
    command = [program]
    if cpp:
        command += ["--program", "workspace", "--"]
    command += resolved_args
    try:
        received = []
        project = name.startswith("folder-create-base-")
        canonical = fixture_project(root, repo, env, name) if project else None
        project_reply = "repo=" + canonical + "\nref=refs/heads/published\n" if project else None
        script = list(config.get("script", []))
        if project:
            script.insert(0, {"prefix": ["project"], "stdout": project_reply})

        def receive():
            while True:
                got = handle_request(listener, root, case_root if git_case else None, script)
                if got is None:
                    break
                received.append(got)
        receiver = threading.Thread(target=receive)
        receiver.start()
        cwd = root
        if config.get("cwd") == "repo":
            cwd = repo
        elif config.get("cwd") == "gitrepo":
            cwd = os.path.join(root, "gitrepo")
        elif config.get("cwd") == "case":
            cwd = case_root
        elif name.startswith("folder-"):
            cwd = repo
        process = subprocess.Popen(command, cwd=cwd, env=execution_env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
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
        observed = {"exit": process.returncode,
                    "stdout": normalize(stdout.decode("utf-8", errors="surrogateescape"), root,
                                        case_root if git_case else None),
                    "stderr": normalize(stderr.decode("utf-8", errors="surrogateescape"), root,
                                        case_root if git_case else None),
                    "request": request}
        if project or git_case:
            observed["payloads"] = payloads
        if git_case:
            observed["requests"] = [normalize_request(item["line"].decode("utf-8", errors="surrogateescape"))
                                    for item in received]
            observed["disk"] = disk_snapshot(case_root)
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

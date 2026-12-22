#!/usr/bin/env python3
"""Record and verify the Go workspace cache command contract.

`--record` executes only the supplied Go workspace binary and writes its 46
normalized results. `--verify` executes only the supplied C++ client and
compares each result with that recorded contract.
"""
import argparse
import json
import os
import re
import shutil
import socket
import stat
import subprocess
import tempfile

CASES = [
    ("create-ok", ["cache", "create", "redis", "ROOT/s/c.sock"], {}, None, None, []),
    ("create-dup", ["cache", "create", "redis", "ROOT/s/c.sock"], {}, lambda r: (make_dirs(r + "/state/overlayfs-pipeline/caches"), write_file(r + "/state/overlayfs-pipeline/caches/redis.json", "x")), None, []),
    ("name-upper", ["cache", "create", "Redis", "ROOT/s/c.sock"], {}, None, None, []),
    ("name-digit-first", ["cache", "create", "1redis", "ROOT/s/c.sock"], {}, None, None, []),
    ("name-dash-first", ["cache", "create", "-r", "ROOT/s/c.sock"], {}, None, None, []),
    ("name-empty", ["cache", "create", "", "ROOT/s/c.sock"], {}, None, None, []),
    ("name-48", ["cache", "create", "a" * 48, "ROOT/s/c.sock"], {}, None, None, []),
    ("name-49", ["cache", "create", "a" * 49, "ROOT/s/c.sock"], {}, None, None, []),
    ("name-newline", ["cache", "create", "redis\n", "ROOT/s/c.sock"], {}, None, None, []),
    ("name-quote", ["cache", "create", "a\"b\x01", "ROOT/s/c.sock"], {}, None, None, []),
    ("sock-missing", ["cache", "create", "r", "ROOT/s/none.sock"], {}, None, None, []),
    ("sock-plain", ["cache", "create", "r", "ROOT/s/plain"], {}, None, None, []),
    ("sock-dir", ["cache", "create", "r", "ROOT/s"], {}, None, None, []),
    ("sock-dangling", ["cache", "create", "r", "ROOT/s/dangling.sock"], {}, None, None, []),
    ("sock-eacces", ["cache", "create", "r", "ROOT/s/locked/c.sock"], {}, lambda r: (make_dirs(r + "/s/locked"), mksock(r + "/s/locked/c.sock"), os.chmod(r + "/s/locked", 0o600)), None, []),
    ("sock-symlink", ["cache", "create", "r", "ROOT/s/link.sock"], {}, None, None, []),
    ("sock-relative", ["cache", "create", "r", "s/c.sock"], {}, None, None, []),
    ("sock-relative-dotdot", ["cache", "create", "r", "../s/./c.sock"], {}, None, "ROOT/state", []),
    ("sock-html", ["cache", "create", "h", "ROOT/s/x<y&z/h.sock"], {}, None, None, []),
    ("ctl-env-same", ["cache", "create", "r", "ROOT/s/ctl.sock"], {"BUILD_SNAPSHOTTER_CONTROL": "ROOT/s/ctl.sock"}, None, None, []),
    ("ctl-env-link", ["cache", "create", "r", "ROOT/s/ctl-link.sock"], {"BUILD_SNAPSHOTTER_CONTROL": "ROOT/s/ctl.sock"}, None, None, []),
    ("ctl-env-hard", ["cache", "create", "r", "ROOT/s/ctl-hard.sock"], {"BUILD_SNAPSHOTTER_CONTROL": "ROOT/s/ctl.sock"}, None, None, []),
    ("ctl-env-rel", ["cache", "create", "r", "ROOT/s/ctl.sock"], {"BUILD_SNAPSHOTTER_CONTROL": "s/ctl-link.sock"}, None, None, []),
    ("state-is-file", ["cache", "create", "r", "ROOT/s/c.sock"], {}, lambda r: (make_dirs(r + "/state/overlayfs-pipeline"), write_file(r + "/state/overlayfs-pipeline/caches", "")), None, []),
    ("state-readonly", ["cache", "create", "r", "ROOT/s/c.sock"], {}, lambda r: os.chmod(r + "/state", 0o500), None, []),
    ("cachesdir-readonly", ["cache", "create", "r", "ROOT/s/c.sock"], {}, lambda r: (make_dirs(r + "/state/overlayfs-pipeline/caches"), os.chmod(r + "/state/overlayfs-pipeline/caches", 0o500)), None, []),
    ("xdg-empty-home", ["cache", "create", "r", "ROOT/s/c.sock"], {"XDG_STATE_HOME": ""}, None, None, []),
    ("xdg-empty-nohome", ["cache", "create", "r", "ROOT/s/c.sock"], {"XDG_STATE_HOME": "", "HOME": None}, None, None, []),
    ("xdg-relative", ["cache", "create", "r", "ROOT/s/c.sock"], {"XDG_STATE_HOME": "rel"}, None, None, []),
    ("rm-ok", ["cache", "rm", "redis"], {}, lambda r: (make_dirs(r + "/state/overlayfs-pipeline/caches"), write_file(r + "/state/overlayfs-pipeline/caches/redis.json", "{}")), None, []),
    ("rm-missing", ["cache", "rm", "redis"], {}, None, None, []),
    ("rm-badname", ["cache", "rm", "Bad"], {}, None, None, []),
    ("rm-traversal", ["cache", "rm", "../victim"], {}, lambda r: (make_dirs(r + "/state/overlayfs-pipeline/caches"), write_file(r + "/state/overlayfs-pipeline/victim.json", "v")), None, []),
    ("rm-dir", ["cache", "rm", "d"], {}, lambda r: make_dirs(r + "/state/overlayfs-pipeline/caches/d.json/x"), None, []),
    ("rm-readonly", ["cache", "rm", "redis"], {}, lambda r: (make_dirs(r + "/state/overlayfs-pipeline/caches"), write_file(r + "/state/overlayfs-pipeline/caches/redis.json", "{}"), os.chmod(r + "/state/overlayfs-pipeline/caches", 0o500)), None, []),
    ("rm-state-is-file", ["cache", "rm", "r"], {}, lambda r: (make_dirs(r + "/state/overlayfs-pipeline"), write_file(r + "/state/overlayfs-pipeline/caches", "")), None, []),
    ("usage-cache", ["cache"], {}, None, None, []),
    ("usage-create0", ["cache", "create"], {}, None, None, []),
    ("usage-create1", ["cache", "create", "r"], {}, None, None, []),
    ("usage-create-extra", ["cache", "create", "r", "ROOT/s/c.sock", "x y"], {}, None, None, []),
    ("usage-rm0", ["cache", "rm"], {}, None, None, []),
    ("usage-rm-extra", ["cache", "rm", "r", "x\"y"], {}, None, None, []),
    ("usage-unknown", ["cache", "ls"], {}, None, None, []),
    ("usage-unknown-q", ["cache", "a b"], {}, None, None, []),
    ("root-empty", [], {}, None, None, ["unshare", "-r"]),
    ("root-help", ["--help"], {}, None, None, ["unshare", "-r"]),
    ("root-userns", ["cache", "create", "r", "ROOT/s/c.sock"], {}, None, None, ["unshare", "-r"]),
    ("root-userns-rm", ["cache", "rm", "r"], {}, None, None, ["unshare", "-r"]),
]
SOCKETS = []

def mksock(path):
    listener = socket.socket(socket.AF_UNIX)
    listener.bind(path)
    SOCKETS.append(listener)

# The golden records the modes under <root>/state, and Go creates its own
# directories 0700 and files 0600: the fixture's must not follow the umask.
def make_dirs(path):
    if not os.path.isdir(path):
        make_dirs(os.path.dirname(path))
        os.mkdir(path, 0o700)

def write_file(path, text):
    with open(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), "w") as stream:
        stream.write(text)

def fixture(root, setup):
    make_dirs(root + "/state")
    os.makedirs(root + "/s")
    mksock(root + "/s/c.sock")
    os.symlink("c.sock", root + "/s/link.sock")
    os.symlink("nothere", root + "/s/dangling.sock")
    open(root + "/s/plain", "w").close()
    mksock(root + "/s/ctl.sock")
    os.link(root + "/s/ctl.sock", root + "/s/ctl-hard.sock")
    os.symlink("ctl.sock", root + "/s/ctl-link.sock")
    os.makedirs(root + "/s/x<y&z")
    mksock(root + "/s/x<y&z/h.sock")
    if setup:
        setup(root)

def normalize(text, root):
    text = text.replace(root, "ROOT")
    text = re.sub(r"time=[^ ]+", "time=TIME", text)
    text = re.sub(r"(?:request|invocation)=[0-9a-f]+", lambda m: m.group(0).split("=")[0] + "=ID", text)
    return re.sub(r"pid=[0-9]+", "pid=PID", text)

def snapshot(root):
    result = []
    for directory, _, files in sorted(os.walk(root + "/state")):
        rel = directory[len(root):]
        result.append(f"{rel}/ {oct(os.stat(directory).st_mode & 0o7777)}")
        for name in sorted(files):
            path = os.path.join(directory, name)
            data = open(path, "rb").read().replace(root.encode(), b"ROOT")
            data = re.sub(rb'"inode":\[[0-9]+,[0-9]+\]', b'"inode":[DEV,INO]', data)
            result.append(f"{rel}/{name} {oct(os.stat(path).st_mode & 0o7777)} {data!r}")
    return result

def cases(program, cpp):
    parent = os.environ.get("OVERLAYFS_PIPELINE_SCRATCH")
    if not parent:
        raise RuntimeError("OVERLAYFS_PIPELINE_SCRATCH is required")
    root_base = tempfile.mkdtemp(prefix="cache-record-", dir=parent)
    socket_path = os.path.join(root_base, "root-userns-rm", "s", "x<y&z", "h.sock")
    if len(os.fsencode(socket_path)) > 107:
        shutil.rmtree(root_base, ignore_errors=True)
        raise RuntimeError(f"workspace cache recorder requires Unix socket paths <=107 bytes; scratch root {parent!r} produces {len(os.fsencode(socket_path))} bytes")
    results = {}
    try:
        for name, args, env_over, setup, cwd, wrap in CASES:
            root = os.path.join(root_base, name)
            fixture(root, setup)
            env = {"PATH": os.environ["PATH"], "HOME": root + "/home", "XDG_STATE_HOME": root + "/state"}
            for key, value in env_over.items():
                if value is None:
                    env.pop(key, None)
                else:
                    env[key] = value.replace("ROOT", root)
            command = list(wrap) + [program] + (["--"] if cpp else []) + [item.replace("ROOT", root) for item in args]
            completed = subprocess.run(command, env=env, cwd=(cwd or "ROOT").replace("ROOT", root), capture_output=True)
            for directory, _, _ in os.walk(root):
                try: os.chmod(directory, 0o700)
                except OSError: pass
            results[name] = {"exit": completed.returncode, "stdout": normalize(completed.stdout.decode(errors="replace"), root), "stderr": normalize(completed.stderr.decode(errors="replace"), root), "state": snapshot(root)}
    finally:
        for listener in SOCKETS:
            listener.close()
        SOCKETS.clear()
        shutil.rmtree(root_base, ignore_errors=True)
    return results

def main():
    parser = argparse.ArgumentParser()
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--record", metavar="GO")
    action.add_argument("--verify", metavar="CPP")
    parser.add_argument("--golden", required=True)
    ns = parser.parse_args()
    if ns.record:
        with open(ns.golden, "w") as stream:
            json.dump(cases(ns.record, False), stream, indent=2, sort_keys=True)
            stream.write("\n")
        return 0
    expected = json.load(open(ns.golden))
    actual = cases(ns.verify, True)
    failed = [name for name in sorted(set(expected) | set(actual)) if actual.get(name) != expected.get(name)]
    if failed:
        for name in failed:
            print(f"{name}: expected={expected.get(name)!r} actual={actual.get(name)!r}")
        return 1
    print(f"workspace cache golden: {len(actual)}/{len(expected)} equal")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())

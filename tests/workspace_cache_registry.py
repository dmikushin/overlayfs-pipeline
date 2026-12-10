#!/usr/bin/env python3
"""Named cache registry of deploy/workspace.py: which sockets `cache create` and `up` accept.

usage: workspace_cache_registry.py [--root DIR]

Only dummy Unix sockets under DIR (default: a new temporary directory) are created; the storage
service's control socket is represented by dummies (the module's default and
$BUILD_SNAPSHOTTER_CONTROL are pointed at them). No service, container or cache server runs.

Prints PASS/FAIL lines and `total= passed= failed=`; exit 0 when all pass.
"""
import argparse
import contextlib
import io
import os
import shutil
import socket
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "deploy"))
import workspace  # noqa: E402

results = []


def check(name, ok, detail=""):
    results.append(ok)
    print("%s: %s%s" % ("PASS" if ok else "FAIL", name, "" if ok else " " + detail), flush=True)


def listen(path):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.bind(path)
    s.listen(1)
    return s


def call(*argv):
    """Run workspace.main(argv); return (exit code, stderr text of a refusal)."""
    out = io.StringIO()
    try:
        with contextlib.redirect_stdout(out):
            return workspace.main(list(argv)), ""
    except SystemExit as exc:
        return 1 if exc.code not in (0, None) else 0, str(exc.code)


def refused(name, argv, words):
    rc, err = call(*argv)
    check(name, rc != 0 and words in err, "rc=%d err=%r" % (rc, err))


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--root")
    o = a.parse_args()
    root = tempfile.mkdtemp(prefix="wcr-", dir=o.root)
    keep = []
    try:
        os.environ["XDG_STATE_HOME"] = os.path.join(root, "state")
        configured, default = os.path.join(root, "configured.sock"), os.path.join(root, "run", "control.sock")
        os.mkdir(os.path.dirname(default))
        cache = os.path.join(root, "cache.sock")
        for p in (configured, default, cache):
            keep.append(listen(p))
        os.environ["BUILD_SNAPSHOTTER_CONTROL"] = configured
        workspace.DEFAULT_CONTROL = default

        rc, err = call("cache", "create", "ok", cache)
        check("create_ordinary_socket", rc == 0, err)
        check("up_resolves_ordinary_socket", workspace.cache_socket("ok", "test") == cache)
        refused("create_duplicate_refused", ("cache", "create", "ok", cache), "already exists")

        refused("configured_control_refused", ("cache", "create", "c1", configured), "control socket")
        os.symlink(configured, os.path.join(root, "link-configured"))
        refused("configured_symlink_refused", ("cache", "create", "c2", os.path.join(root, "link-configured")), "control socket")
        os.link(configured, os.path.join(root, "hard-configured"))
        refused("configured_hardlink_refused", ("cache", "create", "c3", os.path.join(root, "hard-configured")), "control socket")
        refused("configured_dotdot_refused", ("cache", "create", "c4", os.path.join(root, "run", "..", "configured.sock")), "control socket")
        refused("default_control_refused", ("cache", "create", "c5", default), "control socket")
        os.symlink(os.path.dirname(default), os.path.join(root, "run-alias"))
        refused("default_dir_alias_refused", ("cache", "create", "c6", os.path.join(root, "run-alias", "control.sock")), "control socket")
        del os.environ["BUILD_SNAPSHOTTER_CONTROL"]
        refused("default_refused_without_env", ("cache", "create", "c7", default), "control socket")
        os.environ["BUILD_SNAPSHOTTER_CONTROL"] = configured

        plain = os.path.join(root, "plain")
        open(plain, "w").close()
        refused("regular_file_refused", ("cache", "create", "c8", plain), "not a Unix socket")
        refused("long_name_refused", ("cache", "create", "x" * 60, cache), "must match")

        # A symlink to an ordinary socket is recorded resolved.
        os.symlink(cache, os.path.join(root, "link-cache"))
        rc, err = call("cache", "create", "linked", os.path.join(root, "link-cache"))
        check("symlink_recorded_resolved", rc == 0 and workspace.cache_socket("linked", "test") == cache, err)

        # A registered path later replaced by another socket, or by a link to the control socket.
        keep.pop().close()
        os.unlink(cache)
        keep.append(listen(cache))
        try:
            workspace.cache_socket("ok", "test")
            check("replaced_socket_refused_at_up", False, "accepted")
        except SystemExit as exc:
            check("replaced_socket_refused_at_up", "no longer the socket" in str(exc), str(exc))
        swapped = os.path.join(root, "swap.sock")
        keep.append(listen(swapped))
        rc, err = call("cache", "create", "swap", swapped)
        os.unlink(swapped)
        os.symlink(configured, swapped)
        try:
            workspace.cache_socket("swap", "test")
            check("swapped_to_control_refused_at_up", False, "accepted")
        except SystemExit as exc:
            check("swapped_to_control_refused_at_up", rc == 0 and "control socket" in str(exc), str(exc))

        refused("rm_missing_refused", ("cache", "rm", "absent"), "does not exist")
        rc, _ = call("cache", "rm", "ok")
        check("rm_forgets_name", rc == 0 and not os.path.exists(workspace.cache_path("ok")))
    finally:
        for s in keep:
            s.close()
        shutil.rmtree(root)
    passed = sum(results)
    print("total=%d passed=%d failed=%d" % (len(results), passed, len(results) - passed))
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Run an agent's command in the sandbox of one working folder (design/one-folder.md section 4,
amendments A3, D2, D3, S1-S4, S6, C7; slice S3).

usage: agent_sandbox.py --folder FOLDER.json [--client BS] [--tmp-size BYTES] [--env K=V]...
                        [--print] -- COMMAND [ARG...]

FOLDER.json is what `build-snapshotter folder create --json` (or `folder ls --json`, one entry)
prints. The sandbox is built with bwrap.Options and bwrap.spawn (never docker_image() or
interactive(), which cannot unshare the network from Python):

  /usr, /etc                       read-only host binds (the root filesystem)
  dir(path_in_container)           the folder's parent (bind["source"]): the folder appears at
                                   path_in_container; the parent, not the mountpoint, so a remount
                                   is seen (A3, S4)
  dir(repo)                        the parent of the folder's repository mount (repo_bind): the
                                   folder's `.git` file names <repo>, the same path as on the host
  <repo>/config, <repo>/hooks      bound read-only over the repository mount (D3, S1): the fork
                                   protects them (protect=), but still lets files be created inside
                                   hooks/
  /git-store                       the canonical repository, read-only (D2): the repository's
                                   objects/info/alternates names /git-store/objects
  /run/agent.sock                  a symlink to the agent channel in the folder's parent (a bind of
                                   the socket file itself would go stale when the daemon restarts)
  /opt/agent/bs                    the client (--client), read-only; `bs agent ...` talks to the
                                   channel
  /tmp                             a tmpfs of --tmp-size bytes (default 1 GiB)
  network                          unshared (S3); the forced PID namespace and die-with-supervisor
                                   come from spawn() itself (C7); clearenv (S6); disable_userns (S6)

Never bound: the control socket, docker.sock, /run/user, the store or uppers, /dev/fuse (the /dev
is bwrap's minimal one) and the owner's $HOME; `--print` shows the plan, and check_plan() refuses
any of them.

Exit status: the sandbox's.
"""
import argparse
import json
import os
import sys

FORBIDDEN = ("/run/user", "/var/run/docker.sock", "/run/docker.sock", "/dev/fuse")


def plan(folder, client=None):
    """The binds, read-only binds and symlinks of FOLDER's sandbox: a list of (kind, source, target)."""
    path = folder["path_in_container"]
    steps = [("ro-bind", "/usr", "/usr"), ("ro-bind", "/etc", "/etc")]
    for name, target in (("/bin", "usr/bin"), ("/sbin", "usr/bin"), ("/lib", "usr/lib"), ("/lib64", "usr/lib")):
        steps.append(("symlink", target, name))
    steps.append(("bind", folder["bind"]["source"], os.path.dirname(path)))
    repo = folder["repo"]
    steps.append(("bind", folder["repo_bind"]["source"], folder["repo_bind"]["target"]))
    for name in ("config", "hooks"):
        steps.append(("ro-bind", os.path.join(folder["repo_mount"], name), os.path.join(repo, name)))
    steps.append(("ro-bind", folder["git_store"]["source"], folder["git_store"]["target"]))
    steps.append(("symlink", os.path.join(os.path.dirname(path), os.path.basename(folder["agent_socket"])), "/run/agent.sock"))
    if client:
        steps.append(("ro-bind", client, "/opt/agent/bs"))
    return steps


def check_plan(steps, control=None, home=None):
    """Refuse a plan that would bind something no sandbox may see."""
    bad = list(FORBIDDEN)
    if control:
        bad.append(control)
        bad.append(os.path.dirname(control))
    if home:
        bad.append(home)
    for kind, src, dst in steps:
        if kind == "symlink":
            continue
        for b in bad:
            if src == b or src.startswith(b.rstrip("/") + "/") or b.startswith(src.rstrip("/") + "/") and src not in ("/usr", "/etc"):
                raise SystemExit("agent_sandbox: refusing to bind %s (%s at %s): it is or contains %s" % (src, kind, dst, b))
        if "/folders/" in src and "/upper" in src:
            raise SystemExit("agent_sandbox: refusing to bind an upper directory: %s" % src)


def options(bwrap, folder, steps, env, tmp_size):
    o = bwrap.Options()
    # /proc, /dev and /tmp first: a later mount over a bind target's parent would hide the bind
    # (a build path under /dev/shm).
    o.proc("/proc")
    o.dev("/dev")
    o.next_size(tmp_size)
    o.tmpfs("/tmp")
    for kind, src, dst in steps:
        if kind == "bind":
            o.bind(src, dst)
        elif kind == "ro-bind":
            o.ro_bind(src, dst)
        elif kind == "symlink":
            o.symlink(src, dst)
    o.unshare(bwrap.UNSHARE_NET)
    o.unshare(bwrap.UNSHARE_USER)
    o.disable_userns()
    o.die_with_parent()
    o.clearenv()
    for k, v in env.items():
        o.setenv(k, v)
    o.set_chdir(folder["path_in_container"])
    return o


def main(argv=None):
    a = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    a.add_argument("--folder", required=True, help="the folder's JSON (folder create --json); - for stdin")
    a.add_argument("--client", help="the build-snapshotter binary, bound read-only at /opt/agent/bs")
    a.add_argument("--tmp-size", type=int, default=1 << 30, help="bytes of the sandbox's /tmp (default 1 GiB)")
    a.add_argument("--env", action="append", default=[], help="K=V for the command (after clearenv)")
    a.add_argument("--control", default=os.environ.get("BUILD_SNAPSHOTTER_CONTROL", "/run/overlayfs-pipeline/control.sock"),
                   help="the control socket, refused as a bind")
    a.add_argument("--bwrap-python", default=os.environ.get("BWRAP_PYTHON", "/usr/lib/bwrap/python"),
                   help="directory of the bwrap module")
    a.add_argument("--print", action="store_true", help="print the plan as JSON and exit")
    a.add_argument("command", nargs=argparse.REMAINDER)
    o = a.parse_args(argv)
    command = o.command[1:] if o.command[:1] == ["--"] else o.command
    folder = json.load(sys.stdin if o.folder == "-" else open(o.folder))
    steps = plan(folder, o.client)
    check_plan(steps, o.control, os.environ.get("HOME"))
    if o.print:
        print(json.dumps({"steps": steps, "tmp_size": o.tmp_size, "network": "unshared"}, indent=1))
        return 0
    if not command:
        a.error("no command (after --)")
    sys.path.insert(0, o.bwrap_python)
    import bwrap  # noqa: E402
    env = {"PATH": "/opt/agent:/usr/bin", "HOME": "/tmp", "BUILD_SNAPSHOTTER_AGENT": "/run/agent.sock",
           "GIT_CONFIG_NOSYSTEM": "1", "LANG": "C.UTF-8"}
    for kv in o.env:
        k, v = kv.split("=", 1)
        env[k] = v
    sb = bwrap.spawn(command, options(bwrap, folder, steps, env, o.tmp_size))
    return sb.wait()


if __name__ == "__main__":
    sys.exit(main())

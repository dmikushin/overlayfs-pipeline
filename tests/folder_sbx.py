#!/usr/bin/env python3
"""Run one command in a bwrap sandbox built with bwrap.Options + spawn (forced PID namespace),
unshare(UNSHARE_NET), clearenv, read-only host system dirs, and only the binds given.

usage: sbx.py [--bind SRC DST]... [--ro-bind SRC DST]... [--chdir DIR] -- CMD...
Exit status = the sandbox's exit status.
"""
import os
import sys

sys.path.insert(0, os.environ.get("BWRAP_PYTHON", "/usr/lib/bwrap/python"))
try:
    import bwrap  # noqa: E402
except ModuleNotFoundError as e:  # current builds of bubblewrap name the bare extension _bwrap
    if e.name != "bwrap":
        raise
    import _bwrap as bwrap  # noqa: E402


def main(argv):
    o = bwrap.Options()
    for p in ("/usr", "/etc"):
        o.ro_bind(p, p, True)
    # The host's own links into /usr: Debian's /lib64 is usr/lib64 (the ELF interpreter), Arch's is usr/lib.
    for name in ("/bin", "/sbin", "/lib", "/lib64"):
        o.symlink(os.readlink(name), name)
    o.proc("/proc")
    o.dev("/dev")
    o.tmpfs("/tmp")
    o.unshare(bwrap.UNSHARE_NET)
    o.die_with_parent()
    o.clearenv()
    env = {"PATH": "/usr/bin", "HOME": "/build", "GIT_AUTHOR_NAME": "agent", "GIT_AUTHOR_EMAIL": "agent@x",
           "GIT_COMMITTER_NAME": "agent", "GIT_COMMITTER_EMAIL": "agent@x", "GIT_CONFIG_NOSYSTEM": "1"}
    chdir = "/"
    i = 1
    while argv[i] != "--":
        if argv[i] == "--bind":
            o.bind(argv[i + 1], argv[i + 2]); i += 3
        elif argv[i] == "--ro-bind":
            o.ro_bind(argv[i + 1], argv[i + 2]); i += 3
        elif argv[i] == "--chdir":
            chdir = argv[i + 1]; i += 2
        elif argv[i] == "--env":
            k, v = argv[i + 1].split("=", 1); env[k] = v; i += 2
        else:
            raise SystemExit("sbx.py: unknown option " + argv[i])
    for k, v in env.items():
        o.setenv(k, v)
    o.set_chdir(chdir)
    sb = bwrap.spawn(argv[i + 1:], o)
    return sb.wait()


if __name__ == "__main__":
    sys.exit(main(sys.argv))

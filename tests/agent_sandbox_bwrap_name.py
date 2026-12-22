#!/usr/bin/env python3
"""Check that tests/agent_sandbox.py imports the bubblewrap module under either of its names and
starts a sandbox with it, and that it refuses a directory holding neither.

usage: agent_sandbox_bwrap_name.py [--expect NAME] DIR [[--expect NAME] DIR]... [--missing DIR]

DIR is what --bwrap-python names: a directory holding bwrap.so (older builds), _bwrap.so (current
builds, flat) or the bwrap package (bwrap/__init__.py + bwrap/_bwrap.so), plus libbwrap.so.0
(LD_LIBRARY_PATH is set to DIR). Each DIR is checked in its own python3 process, since the module
cache would otherwise keep the first import. Prints PASS/FAIL lines and `total= passed= failed=`.
"""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))   # holds agent_sandbox.py, the module the child imports

# Run in the child: import through the launcher, start a sandbox (PID and net namespaces, clearenv,
# read-only /usr), print its pid there (1 or 2:
# bwrap's own init may be pid 1).
CHILD = r"""
import os
import sys
sys.path.insert(0, sys.argv[1])
import agent_sandbox
bwrap = agent_sandbox.import_bwrap(sys.argv[2], debug=True)
o = bwrap.Options()
o.ro_bind("/usr", "/usr", True)
for name, target in ((n, os.readlink(n)) for n in ("/bin", "/lib", "/lib64")):
    o.symlink(target, name)
o.proc("/proc")
o.dev("/dev")
o.tmpfs("/tmp")
o.unshare(bwrap.UNSHARE_NET)
o.die_with_parent()
o.clearenv()
o.setenv("PATH", "/usr/bin")
sys.exit(bwrap.spawn(["sh", "-c", "echo inside-pid=$$"], o).wait())
"""


def run(d):
    env = dict(os.environ, LD_LIBRARY_PATH=d)
    return subprocess.run([sys.executable, "-c", CHILD, HERE, d], env=env, capture_output=True, text=True)


def main(argv):
    results = []
    expect = None
    i = 0
    while i < len(argv):
        if argv[i] == "--expect":
            expect = argv[i + 1]; i += 2; continue
        if argv[i] == "--missing":
            d = argv[i + 1]; i += 2
            r = run(d)
            ok = r.returncode != 0 and "named bwrap or _bwrap in %s" % d in r.stderr
            results.append(("missing %s" % d, ok, r.stderr.strip().splitlines()[-1:] if r.stderr else ""))
            continue
        d = argv[i]; i += 1
        r = run(d)
        used = "imported the bubblewrap module as %s " % expect
        ok = r.returncode == 0 and re.fullmatch(r"inside-pid=[12]", r.stdout.strip()) and (expect is None or used in r.stderr)
        results.append(("start %s expect=%s" % (d, expect), ok, "rc=%d stdout=%r stderr=%r" % (r.returncode, r.stdout.strip(), r.stderr.strip())))
        expect = None
    for name, ok, detail in results:
        print("%s %s %s" % ("PASS" if ok else "FAIL", name, detail))
    passed = sum(1 for _, ok, _ in results if ok)
    print("total=%d passed=%d failed=%d" % (len(results), passed, len(results) - passed))
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

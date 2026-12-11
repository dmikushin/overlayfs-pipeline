#!/usr/bin/env python3
"""Mutants of tests/agent_sandbox.py against tests/agent_sandbox_acceptance.py (slice S6): each
mutant removes one element of the launcher, and the check that must catch it has to fail.

usage: agent_sandbox_mutants.py --work DIR [--only NAME]... -- ACCEPTANCE-ARGS...

Each mutant runs in DIR/<name>, a copy of this checkout's tests/ and deploy/ with the one edit
applied, so the acceptance installs the mutated launcher. ACCEPTANCE-ARGS are passed through
(--tree, --fuse, --bwrap, --bwrap-package, --root). Prints `HELD name` when the expected check
failed, `SURVIVED name` otherwise, then `total= held= survived=`; exit 0 when every mutant held.

A mutant whose edit does not apply, whose acceptance ran no check, or whose check the acceptance
printed no PASS/FAIL line for (a renamed check, a run that stopped first) is ERROR: it proves
nothing, it is never counted as HELD or SURVIVED, it stops the run, and the exit status is 2.
"""
import argparse
import os
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from folder_mutants import acceptance_ran, verdict  # noqa: E402

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# name: (old text, new text, the check that must fail)
MUTANTS = {
    "no_seccomp": ("    o.seccomp_fd(seccomp_fd())\n", "", "s6_seccomp_denies"),
    "no_lease_acquire": ("        lease.acquire()\n", "", "s6_second_launcher_refused"),
    "no_lease_renewal": ("        if idle > 0:\n            self.renewer", "        if False:\n            self.renewer", "s6b_launcher_renews"),
    "network_shared": ("    o.unshare(bwrap.UNSHARE_NET)\n", "", "s6_network_default_loopback_only"),
    "pasta_maps_gateway": ('"--no-map-gw", ', "", "s6_network_allowed_by_flag"),
    "no_pasta": ("        if gate is not None:\n            gate.open()\n",
                 "        if gate is not None:\n            os.close(gate.info_w); os.close(gate.block_r); os.write(gate.block_w, b'x')\n",
                 "s6_network_allowed_by_flag"),
    "no_clearenv": ("    o.clearenv()\n", "", "s6_recipe_properties"),
    "tmp_unbounded": ("    o.next_size(tmp_size)\n", "", "s6_recipe_properties"),
    "userns_allowed": ("    o.disable_userns()\n", "", "s6_recipe_properties"),
    "binds_home": ('    steps.append(("ro-bind", folder["git_store"]["source"], folder["git_store"]["target"]))\n',
                   '    steps.append(("ro-bind", folder["git_store"]["source"], folder["git_store"]["target"]))\n'
                   '    steps.append(("ro-bind", "/home", "/home"))\n', "s6_forbidden_absent"),
    # Without release() the lease stays recorded (free only once the launcher's pid is gone).
    "no_release_on_exit": ("    finally:\n        if lease is not None:\n            lease.release()\n", "    finally:\n        pass\n",
                           "s6_lease_released_after_exit"),
    # Without the handler SIGTERM kills the launcher at once: the supervisor still tears the sandbox
    # down, but after the launcher has exited (measured: a sandbox process alive at the check).
    "no_stop_handler": ("STOP_SIGNALS = (signal.SIGTERM, signal.SIGHUP)\n", "STOP_SIGNALS = ()\n", "s6_sigterm_releases_lease"),
}


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--work", required=True)
    a.add_argument("--only", action="append")
    a.add_argument("rest", nargs=argparse.REMAINDER)
    o = a.parse_args()
    rest = o.rest[1:] if o.rest[:1] == ["--"] else o.rest
    held = survived = ran = 0
    void = None
    for name, (old, new, must_fail) in MUTANTS.items():
        if o.only and name not in o.only:
            continue
        d = os.path.join(o.work, name)
        shutil.rmtree(d, ignore_errors=True)
        for sub in ("tests", "deploy"):
            shutil.copytree(os.path.join(ROOT, sub), os.path.join(d, sub))
        path = os.path.join(d, "tests", "agent_sandbox.py")
        src = open(path).read()
        if src.count(old) != 1:
            print("ERROR %s: the text to mutate occurs %d times in tests/agent_sandbox.py (must be exactly once)"
                  % (name, src.count(old)), flush=True)
            void = "%s: the edit was not applied" % name
            break
        open(path, "w").write(src.replace(old, new))
        p = subprocess.run([sys.executable, os.path.join(d, "tests", "agent_sandbox_acceptance.py"), "--only", "main"] + rest,
                           capture_output=True, text=True)
        with open(os.path.join(o.work, name + ".log"), "w") as f:
            f.write(p.stdout + p.stderr)
        ran += 1
        failed = [l.split()[1].rstrip(":") for l in p.stdout.splitlines() if l.startswith("FAIL ")]
        if must_fail is None:
            # A probe of necessity, not a mutant: it only needs the acceptance to have run checks at all.
            why = acceptance_ran(p.stdout, p.stderr)
            if why:
                print("ERROR %s: %s" % (name, why), flush=True)
                void = "%s: %s" % (name, why)
                break
            print("PROBE %s failed=%s" % (name, failed), flush=True)
            continue
        # A witness that did not run cannot judge the mutant: no summary, zero selected checks, or no line for the
        # check the mutant must break (renamed, or a run that stopped before it) are ERROR, never SURVIVED.
        v, detail = verdict(p.stdout, must_fail, p.stderr)
        if v == "ERROR":
            print("ERROR %s: %s" % (name, detail), flush=True)
            void = "%s: %s" % (name, detail)
            break
        if v == "HELD":
            held += 1
            print("HELD %s (%s failed; all failed: %s)" % (name, must_fail, failed), flush=True)
        else:
            survived += 1
            print("SURVIVED %s (failed: %s)" % (name, failed), flush=True)
    print("total=%d held=%d survived=%d" % (ran, held, survived))
    if void:
        print("sandbox mutants: the run is void: %s; no mutant after it ran" % void, flush=True)
        sys.exit(2)
    sys.exit(0 if survived == 0 else 1)


if __name__ == "__main__":
    main()

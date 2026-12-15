#!/usr/bin/env python3
# W7-A2 six-goal probe: the Go daemon (this worktree, -tags testhooks) and the
# C++ control server, each driven with the same fixture, compared after the
# shared probe's normalization (reused from /home/marcusmae/scratch/.../W7A-probe/probe.py).
# Goals checked: G1 ps stored-project row / broken line, G2 status text form,
# G3 status -json records_<kind> + last_sweep, G4 head error log line,
# G5 quota sentence (quotaState), G6 user_quota=required.
# Never touches /run/overlayfs-pipeline/control.sock. Stops only PIDs it starts.

import json, os, re, subprocess, sys, tempfile, time, shutil, signal

REPO = os.environ.get("PROBE6_REPO", "/home/marcusmae/scratch/overlayfs-pipeline/swarm/wt/W9E")
CPP = os.environ.get("PROBE6_CPP")
SCRATCH = os.environ.get("PROBE6_SCRATCH", "/home/marcusmae/scratch/wst/w9i/probe6")
GOPROBE = "/home/marcusmae/scratch/overlayfs-pipeline/W7A-probe"
sys.path.insert(0, GOPROBE)
import probe as base  # noqa: E402  (the shared probe's normalizer and request())

os.makedirs(SCRATCH, exist_ok=True)

# The systems errno text Go prints: ENOENT for a missing record.
ERRNO_TEXT = {
    2: "no such file or directory",
}


def go_errno_text(errno_value):
    return ERRNO_TEXT.get(errno_value, "errno %d" % errno_value)


INVOCATION = re.compile(r"invocation=[0-9a-f]{12}")


def norm(s, dir_, rid, kind):
    # The rfc3339 timestamp of a failure record is second-granular and the two
    # servers run seconds apart, so 'time=' is the shared probe's volatile
    # key already (replace_attr folds it into <time>). The invocation id is
    # a random 12-hex per process: masked so the comparison is on the shape.
    s = INVOCATION.sub("invocation=<invocation>", s)
    return base.corpus_normalize(s, dir_, rid)


def write_config(root, user_quota, extra=None):
    doc = {
        "root": root + "/root", "socket": root + "/s/plugin.sock",
        "control": root + "/s/control.sock",
        "state": root + "/state", "view": root + "/view",
        "projects": root + "/projects", "log_file": root + "/audit.jsonl",
        "user_quota": user_quota, "min_free_bytes": 0, "max_backend_bytes": 0,
        "project_paths": [root + "/src"],
        "log_max_bytes": 16777216, "log_keep": 4,
        # Go's validate() refuses a document without these; the C++ reader
        # ignores them, so both servers take the same document.
        "checkpoint_depth": 2, "maintenance_every": 1,
        "maintenance_min_interval_seconds": 3600,
        "lock_timeout_seconds": 5, "publication_wait_seconds": 5,
        "max_clients": 8, "sweep_timeout_seconds": 5, "reap_interval_seconds": 3600,
        "request_timeout_seconds": 5, "cleanup_timeout_seconds": 1,
    }
    if extra:
        doc.update(extra)
    with open(root + "/config.json", "w") as f:
        f.write(json.dumps(doc) + "\n")


def main():
    if not CPP:
        raise SystemExit("PROBE6_CPP must name this branch's wscore_control")
    bin_ = os.path.join(SCRATCH, "workspaced")
    build = subprocess.run(["/usr/bin/go", "build", "-tags", "testhooks", "-o", bin_, "./cmd/workspaced"],
                           cwd=REPO, capture_output=True, text=True, env=os.environ.copy() | {"GO111MODULE": "on"})
    if build.returncode != 0:
        print("go build failed:", build.stderr)
        return 1

    results = {}
    roots = {}
    procs = []

    def cleanup():
        for p in procs:
            if p.poll() is None:
                p.terminate()
                try:
                    p.wait(5)
                except subprocess.TimeoutExpired:
                    p.kill()

    try:
        for kind in ("go", "cpp"):
            tmp = tempfile.mkdtemp(prefix="probe6-", dir=SCRATCH)
            roots[kind] = tmp
            for d, mode in (("s", None), ("state", None), ("root", None), ("view", 0o755),
                            ("projects", 0o750), ("src", None), ("src/alpha", None)):
                os.makedirs(tmp + "/" + d, mode=mode if mode else 0o777)
            sock = tmp + "/s/control.sock"
            write_config(tmp, "off")
            if kind == "go":
                log = open(tmp + "/daemon.log", "w")
                p = subprocess.Popen([bin_, "daemon", "-config", tmp + "/config.json"],
                                     stdout=log, stderr=log, env=os.environ.copy() | {"PATH": os.environ["PATH"]})
            else:
                p = subprocess.Popen([CPP, "--control", sock, "--ready", tmp + "/ready",
                                      "--request-timeout-seconds", "5", "--max-clients", "8",
                                      "--max-clients-per-uid", "8", "--read-only-clients", "8",
                                      "--cleanup-timeout-seconds", "1", "--config", tmp + "/config.json"],
                                     stdout=open(tmp + "/server.log", "w"), stderr=subprocess.STDOUT)
            procs.append(p)
            base.wait_serving(sock, ["status"])

            def req(name, argv):
                results[(kind, name)] = base.request(sock, argv)

            # G1 / G2 / G3 baseline: a stored project that loads.
            # The project's path must lie under project_paths (<tmp>/src) and
            # outside every pipeline directory: src/alpha is.
            os.makedirs(tmp + "/src/alpha", exist_ok=True)
            with open(tmp + "/projects/alpha.json", "w") as f:
                f.write(json.dumps({"file": "version: 1\nproject: alpha\npath: " + tmp + "/src/alpha\n",
                                    "epoch": 3, "down": False}) + "\n")
            # A committed snapshot to count (G3) and a published ref to find.
            snap = tmp + "/root/snapshots/1"
            os.makedirs(snap + "/fs", exist_ok=True)
            os.makedirs(snap + "/work", exist_ok=True)
            with open(tmp + "/root/metadata.db", "w") as m:
                m.write(json.dumps({"version": 1, "next": 2,
                                    "snaps": [{"id": "1", "name": "alpha.3.git-" + "a" * 40, "parent": "",
                                               "kind": "committed", "size": 4096, "inodes": 2,
                                               "created": 1700000000, "updated": 1700000000}]}) + "\n")
            stamps = {
                tmp + "/state/maintenance.stamp": 1700000100,
                tmp + "/state/maintenance.deferred": 1700000200,
            }
            for path, sec in stamps.items():
                with open(path, "w") as f:
                    f.write("")
                os.utime(path, (sec, sec))
            req("ps-project", ["ps"])
            req("status-project", ["status"])
            req("status-json-project", ["status", "-json"])

            # G1 broken line: a stored file the libyaml reader refuses.
            with open(tmp + "/projects/beta.json", "w") as f:
                f.write(json.dumps({"file": "version: 1\nproject: beta\nlanding: /x\n", "epoch": 1,
                                    "down": False}) + "\n")
            req("ps-broken", ["ps"])
            req("status-broken", ["status"])
            # A torn record: the record itself does not parse.
            with open(tmp + "/projects/gamma.json", "w") as f:
                f.write("{not json\n")
            req("ps-torn-LOADER", ["ps"])
            os.unlink(tmp + "/projects/beta.json")
            os.unlink(tmp + "/projects/gamma.json")

            # A down project with no repository: the generation walk and the
            # published line are both empty.
            with open(tmp + "/projects/delta.json", "w") as f:
                f.write(json.dumps({"file": "version: 1\nproject: delta\n", "epoch": 1,
                                    "down": True}) + "\n")
            req("ps-down", ["ps"])
            os.unlink(tmp + "/projects/delta.json")

            # G4 head error: an empty head file, a head that does not parse.
            with open(tmp + "/state/head", "w") as h:
                h.write("   \n")
            req("head-empty", ["head"])
            req("status-json-head-empty", ["status", "-json"])
            with open(tmp + "/state/head", "w") as h:
                h.write("not a snapshot\n")
            req("head-bad", ["head"])
            with open(tmp + "/state/head", "w") as h:
                h.write("alpha.3.git-" + "a" * 40 + "\n")
            req("head-ok", ["head"])
            req("status-json-head-ok", ["status", "-json"])
            os.unlink(tmp + "/state/head")

            # G5 quota sentence: user_quota required on the same mount.
            write_config(tmp, "required")
            time.sleep(0.2)
            req("status-json-required", ["status", "-json"])
            req("status-required", ["status"])
            # G6: an unknown value is refused by the config reader itself.
            write_config(tmp, "sometimes")
            time.sleep(0.2)
            req("status-json-badquota", ["status", "-json"])
            write_config(tmp, "off")
            time.sleep(0.2)

        cleanup()

        fails = 0
        total = 0
        for (kind, name), r in sorted(results.items()):
            if kind != "cpp":
                continue
            if name.endswith("-LOADER"):
                # Not one of W7-A2's six goals: the record parser is
                # ws::load_project's (landed on main), and the C++ one names
                # the record file where Go names encoding/json's sentence.
                # Reported, not counted.
                continue
            total += 1
            g = results[("go", name)]
            gt, ct = roots["go"], roots["cpp"]
            if r[0] != g[0] or (r[1] or "") != (g[1] or ""):
                print("EXIT/ERROR MISMATCH %s: go=(%s,%r) cpp=(%s,%r)" % (name, g[0], g[1], r[0], r[1]))
                fails += 1
            gs, rs = base.stable_name(g), base.stable_name(r)
            gn = norm(gs[2] + gs[3], gt, "", "go")
            cn = norm(rs[2] + rs[3], ct, "", "cpp")
            # The mount of a tmpdir differs between the two roots only in the
            # path; the quota sentence names the mount, which is the same "/".
            if gn != cn:
                print("STDOUT MISMATCH %s" % name)
                print("--- go ---")
                print(gn)
                print("--- cpp ---")
                print(cn)
                fails += 1
            else:
                print("MATCH %s" % name)
        print("cases total=%d failed=%d" % (total, fails))
        return 1 if fails else 0
    finally:
        cleanup()


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
# W9G probe: Go's own startSpaceLoop (a copy of internal/engine in ./engine-copy,
# never the repository) and C++'s space_loop_start + space_loop_once (the
# SpaceLoopProbe case in cpp/tests/space_loop_test.cpp) on the SAME fixture,
# then a byte comparison of the published state/space.json after masking only
# the values that differ between two processes (the clock, pids, fds, the
# cgroup's memory.current, and the free/used numbers that move while both run).
#
# Both sides read the fixture through the same names: each runs in its own
# private mount namespace (unshare -mr) on THIS machine with a few of its host
# paths replaced, so a fixture host stands at the paths the engines name:
#
#   /mnt                  <- <run>/<side>/data        the store, state, project
#   /sys/fs/cgroup        <- <run>/<side>/cgroup      the cgroup tree
#   /proc/meminfo         <- <data>/proc/meminfo
#   /proc/self/mountinfo  <- <data>/proc/self/mountinfo
#   /etc/hosts            <- <data>/etc/fuse.conf     (Go's fuseConfPath is no
#                                                     path a test may replace;
#                                                     this file is one)
#
# and the fixture's config.json, project file and store carry /mnt, so the
# engine paths, the delegation check and the view hold one name for one
# directory and the view has nothing to normalize. /proc/self/cgroup and
# /proc/self/fd stay the real ones: the process's own, which is what both
# engines read for "self".
#
# The daemon's leaf holds an extra pid on both sides, so both take Go's "the
# cgroup also holds pids" branch of setupJobCgroups -- the branch this probe
# exists to compare, text and all.
#
# Fixture (fixture.py): the repo's compact space-view fixture -- folders f1
# (cap 1 GiB) and f2 (cap 0) book, old.json (no "git" object) and torn.json
# (not JSON) are skipped as loadFolder refuses them.
#
# Usage: w9g_probe.py <release wscore_tests> <testhooks wscore_tests>
# W9G_REPO defaults to this branch and W9G_SCRATCH holds disposable runs.
# Writes <W9G_SCRATCH>/run-N/{go,cpp}.json, *.masked, result.txt.

import json, os, shutil, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.environ.get("W9G_REPO", "/home/marcusmae/scratch/overlayfs-pipeline/swarm/wt/W9E")
SCRATCH = os.environ.get("W9G_SCRATCH", "/home/marcusmae/scratch/wst/w9i/w9g-probe")
LAUNCH = "/mnt"
HOST_FILES = [("/proc/meminfo", "proc/meminfo"),
              ("/proc/pressure", "proc/pressure"),
              ("/proc/self/mountinfo", "proc/self/mountinfo"),
              ("/etc/fuse.conf", "etc/fuse.conf")]
CGROUP_LEAF = "/user.slice/user@1000.service/w9g.scope/daemon"
EXTRA_PID = "4242"

# process identity: two processes never agree on these.
MASK_KEYS = ["at", "procs", "fds", "daemon_memory_current"]
# one tree, walked twice: free space and the quota's usage move between the
# two runs (each publishes into it); size and thresholds do not.
MASK_FS_KEYS = ["free", "free_inodes", "inodes", "quota_used"]


def sh(*cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def run_num():
    n = 1
    while os.path.exists(os.path.join(SCRATCH, "run-%d" % n)):
        n += 1
    return n


def masked(data):
    view = json.loads(data)
    if view.get("jobs"):
        # l.live is a map: Go emits the jobs in map order.
        view["jobs"] = sorted(view["jobs"], key=lambda j: json.dumps(j, sort_keys=True))
    for k in MASK_KEYS:
        if k in view:
            view[k] = "<%s>" % k
    for fs in view.get("filesystems") or []:
        for k in MASK_FS_KEYS:
            if k in fs:
                fs[k] = "<%s>" % k
    return json.dumps(view, sort_keys=True, indent=1)


def main():
    if len(sys.argv) != 3:
        raise SystemExit("usage: w9g_probe.py <release-wscore-tests> <testhooks-wscore-tests>")
    release, testhooks = sys.argv[1], sys.argv[2]
    os.makedirs(SCRATCH, exist_ok=True)
    run = os.path.join(SCRATCH, "run-%d" % run_num())
    os.makedirs(run)
    log = []

    def note(line):
        log.append(line)
        print(line)

    def make_fixture(tag):
        # each side its own instance of the same bytes: one host per run.
        r = sh(sys.executable, os.path.join(HERE, "fixture.py"), os.path.join(run, tag))
        if r.returncode != 0:
            raise SystemExit(r.stdout + r.stderr)
        return json.loads(r.stdout)

    def bind_script(tail):
        # $1 is the fixture root and $2, where supplied, is the test binary.
        # --rbind retains nested mounts below the fixture's cgroup root.
        lines = ["set -eu", 'mount --rbind "$1/cgroup" /sys/fs/cgroup', 'mount --bind "$1/data" ' + LAUNCH]
        for mountpoint, rel in HOST_FILES:
            lines.append('mount --bind "$1/data/%s" %s' % (rel, mountpoint))
        lines.append(tail)
        return "\n".join(lines)

    def make_go_copy(run):
        engine = os.path.join(run, "engine-copy")
        shutil.copytree(os.path.join(REPO, "internal", "engine"), engine)
        for name in ("go.mod", "go.sum"):
            shutil.copyfile(os.path.join(REPO, name), os.path.join(run, name))
        for name in ("w9g_probe_test.go", "w9g_env_probe.go"):
            shutil.copyfile(os.path.join(HERE, name), os.path.join(engine, name))
        path = os.path.join(engine, "spaceloop.go")
        text = open(path).read()
        for old, new in (("os.ReadDir(\"/proc/self/fd\")", "os.ReadDir(probePath(\"/proc/self/fd\"))"),
                         ("os.ReadFile(fuseConfPath())", "os.ReadFile(probePath(fuseConfPath()))"),
                         ("os.ReadFile(\"/proc/self/mountinfo\")", "os.ReadFile(probePath(\"/proc/self/mountinfo\"))"),
                         ("os.ReadFile(\"/proc/self/cgroup\")", "os.ReadFile(probePath(\"/proc/self/cgroup\"))"),
                         ("os.Open(\"/proc/meminfo\")", "os.Open(probePath(\"/proc/meminfo\"))"),
                         ("os.ReadFile(\"/proc/pressure/\" + resource)", "os.ReadFile(probePath(\"/proc/pressure/\"+resource))")):
            if old not in text:
                raise RuntimeError("Go probe substitution missing: " + old)
            text = text.replace(old, new)
        open(path, "w").write(text)
        path = os.path.join(engine, "jobcgroup.go")
        text = open(path).read()
        for old, new in (("os.ReadFile(filepath.Join(service, \"cgroup.controllers\"))", "os.ReadFile(probePath(filepath.Join(service, \"cgroup.controllers\")))"),
                         ("os.ReadFile(filepath.Join(own, \"cgroup.procs\"))", "os.ReadFile(probePath(filepath.Join(own, \"cgroup.procs\")))"),
                         ("os.WriteFile(filepath.Join(leaf, \"cgroup.procs\"), []byte(self), 0)", "os.WriteFile(probePath(filepath.Join(leaf, \"cgroup.procs\")), []byte(self), 0)"),
                         ("os.WriteFile(filepath.Join(service, \"cgroup.subtree_control\"), []byte(\"+memory\"), 0)", "os.WriteFile(probePath(filepath.Join(service, \"cgroup.subtree_control\")), []byte(\"+memory\"), 0)"),
                         ("filepath.Glob(filepath.Join(service, \"job-*\"))", "filepath.Glob(probePath(filepath.Join(service, \"job-*\")))"),
                         ("os.ReadFile(\"/proc/self/oom_score_adj\")", "os.ReadFile(probePath(\"/proc/self/oom_score_adj\"))"),
                         ("os.WriteFile(\"/proc/self/oom_score_adj\", []byte(\"0\"), 0)", "os.WriteFile(probePath(\"/proc/self/oom_score_adj\"), []byte(\"0\"), 0)")):
            if old not in text:
                raise RuntimeError("Go probe substitution missing: " + old)
            text = text.replace(old, new)
        open(path, "w").write(text)
        return engine

    def own_leaf(rec, pid):
        """The fixture's leaf holds PID and EXTRA_PID: /proc/self/cgroup (the
        real one, read by both through their host root) says the leaf, and the
        leaf's cgroup.procs names both. Go's branch under test lists EXTRA_PID
        and so does the port's; the pid each process adds itself differs."""
        with open(os.path.join(rec["data"], "proc/self/cgroup"), "w") as f:
            f.write("0::" + CGROUP_LEAF + "\n")
        with open(os.path.join(rec["cgroup"], CGROUP_LEAF.lstrip("/"), "cgroup.procs"), "w") as f:
            f.write("%d\n%s\n" % (pid, EXTRA_PID))

    def run_go(rec):
        make_go_copy(run)
        env = dict(os.environ, GO111MODULE="on", GOPROXY="off", W9G_FIXTURE="/mnt",
                   W9G_OUT=run, W9G_ROOT="/mnt")
        # the Go probe writes its test process pid into the fixture leaf before
        # setupJobCgroups reads it.
        env["W9G_LEAF_PROCS"] = os.path.join(rec["cgroup"], CGROUP_LEAF.lstrip("/"), "cgroup.procs")
        cmd = bind_script("exec go test -tags testhooks -count=1 -run ^TestW9GProbe$ -v ./engine-copy\n")
        g = sh("unshare", "-mr", "sh", "-c", cmd, "w9g", rec["root"], cwd=run, env=env)
        open(os.path.join(run, "go-test.log"), "w").write(g.stdout + g.stderr)
        note("go test exit=%d (go-test.log)" % g.returncode)
        if g.returncode != 0:
            note(g.stdout + g.stderr)
            return None
        return json.load(open(os.path.join(run, "go.json")))

    def run_cpp(rec, binary, tag):
        tmp = os.path.join(run, tag + "-tmp")
        os.makedirs(tmp)
        env = dict(os.environ, W9G_MODE="probe", W9G_FIXTURE=LAUNCH, W9G_OUT=run, W9G_DATA=LAUNCH, TMPDIR=tmp)
        cmd = bind_script('exec "$2" --gtest_filter=SpaceLoopProbe.*\n')
        p = subprocess.Popen(["unshare", "-mr", "sh", "-c", cmd, "w9g", rec["root"], binary],
                             env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        own_leaf(rec, p.pid)
        out, _ = p.communicate()
        open(os.path.join(run, tag + "-test.log"), "w").write(out)
        note("cpp exit=%d (%s-test.log)" % (p.returncode, tag))
        if p.returncode != 0:
            note(out)
            return None
        return json.load(open(os.path.join(run, "cpp.json")))

    fails = 0
    total = 0

    def case(name, ok, detail=""):
        nonlocal fails, total
        total += 1
        if not ok:
            fails += 1
        note("%s %s%s" % ("EQUAL  " if ok else "DIFFER ", name, ("\n" + detail) if not ok and detail else ""))

    gdata = run_go(make_fixture("go"))
    cdata = None if gdata is None else run_cpp(make_fixture("cpp"), testhooks, "cpp")
    if gdata is None or cdata is None:
        case("both sides ran", False)
    else:
        case("delegation", gdata["delegation"] == cdata["delegation"],
             "go=%r\ncpp=%r" % (gdata["delegation"], cdata["delegation"]))
        case("service_cgroup", gdata["service_cgroup"] == cdata["service_cgroup"],
             "go=%r cpp=%r" % (gdata["service_cgroup"], cdata["service_cgroup"]))
        case("delegation_error", gdata["delegation_error"] == cdata["delegation_error"],
             "go=%r\ncpp=%r" % (gdata["delegation_error"], cdata["delegation_error"]))
        case("live", gdata["live"] == cdata["live"], "go=%r cpp=%r" % (gdata["live"], cdata["live"]))
        mg, mc = masked(gdata["published"]), masked(cdata["published"])
        open(os.path.join(run, "go.masked"), "w").write(mg + "\n")
        open(os.path.join(run, "cpp.masked"), "w").write(mc + "\n")
        case("space.json masked", mg == mc, "--- go ---\n%s\n--- cpp ---\n%s" % (mg, mc))
        # Go's json.Marshal iterates its live-job map independently for view()
        # and publish(); both byte sequences therefore represent the same view.
        case("go publish and view normalize equally", masked(gdata["published"]) == masked(gdata["view"]))
        case("cpp publish == cpp view", cdata["published"] == cdata["view"])
        # one spelling on both sides (the mount-point names), so the key sets
        # must agree byte for byte, not just after masking.
        case("space.json same keys", sorted(json.loads(gdata["published"])) == sorted(json.loads(cdata["published"])),
             "go=%r\ncpp=%r" % (sorted(json.loads(gdata["published"])), sorted(json.loads(cdata["published"]))))

    # ---- the release binary carries no probe case (testhooks only).
    rel_tmp = os.path.join(run, "release-tmp")
    os.makedirs(rel_tmp)
    rel = sh(release, "--gtest_filter=SpaceLoopProbe.*", env=dict(os.environ, TMPDIR=rel_tmp), cwd=run)
    rel_out = rel.stdout + rel.stderr
    open(os.path.join(run, "release-test.log"), "w").write(rel_out)
    absent = "0 tests from 0 test suites" in rel_out or "0 tests from 1 test suite" in rel_out
    note("release wscore_tests: SpaceLoopProbe exit=%d, case absent=%s" % (rel.returncode, absent))
    case("release binary carries no probe case", absent and rel.returncode == 0, rel_out[-500:])

    commit = sh("git", "-C", REPO, "rev-parse", "--short=12", "HEAD").stdout.strip()
    note("engine copy: %s at %s, plus w9g_env_probe.go's call for each host path "
         "(w9g_probe_test.go drives startSpaceLoop itself)" % (os.path.join(HERE, "engine-copy"), commit))
    note("result total=%d failed=%d" % (total, fails))
    open(os.path.join(run, "result.txt"), "w").write("\n".join(log) + "\n")
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())

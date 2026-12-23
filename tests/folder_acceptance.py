#!/usr/bin/env python3
"""Acceptance of agent folders, slices S1 and S2 (design/one-folder.md).

usage: folder_acceptance.py --tree DIR --fuse BINARY --bwrap DIR [--root DIR] [--only s1|s2|...|safepath] [--keep]

DIR holds a built `bs` (the service program, workspaced) and the repository's scripts; BINARY is the fork's
fuse-overlayfs; --bwrap names the directory with bwrap.so (or _bwrap.so) and libbwrap.so.0 (the bubblewrap
Python module). Needs sudo for the disposable users overlayfs-pipeline-exp (the service; lingering,
so it has a systemd user manager) and overlayfs-pipeline-exp-agent (the agent, a member of the
service's group). Everything else lives under --root (default /dev/shm/slice-folder/acc) and
/run/overlayfs-pipeline-exp (the instance's runtime directory, as the unit's RuntimeDirectory).

The fixture is the feasibility experiment's (slices/onefolder-experiment/step1.sh): a C project
built with ninja, with a submodule; k+1 changes line 3 of src/f.c and include/lib.h, k+2 changes
src/main.c; the agent edits line 1 of src/f.c. The published line is made by the engine itself:
`up --source` checks k out (source only, no project code runs in the service), and moving the project forward
with `up --source` at k+1 and k+2 checks those out, so every lower is a source checkout of the engine.

Prints PASS/FAIL lines and `total= passed= failed=`; exit 0 when all pass.
"""
import argparse
import json
import os
import re
import shlex
import subprocess
import sys
import tempfile
import time

# The disposable users; FOLDER_SVC names another pair (<svc>, <svc>-agent), so two harnesses on one
# host never share units or /run/<svc>* (each teardown stops every <svc>-folder* unit).
SVC = os.environ.get("FOLDER_SVC", "overlayfs-pipeline-exp")
AGENT = SVC + "-agent"
# FOLDER_UNIT_TAG names this run's daemon unit (<svc>-acc-daemon-<tag>.service,...): two harnesses on one pair of
# users (the kill-point drivers of integration_test.py in parallel lanes) then claim distinct units, not one name
# that systemd refuses to a second run ("was already loaded or has a fragment file").
UNIT_TAG = os.environ.get("FOLDER_UNIT_TAG", "")
RUN = "/run/" + SVC

results = []


def check(name, ok, detail=""):
    results.append((name, bool(ok)))
    print("%s %s: %s" % ("PASS" if ok else "FAIL", name, detail), flush=True)
    return ok


def sh(cmd, check_rc=True, inp=None):
    p = subprocess.run(cmd, input=inp, capture_output=True, text=True, cwd="/")
    if check_rc and p.returncode != 0:
        raise SystemExit("folder_acceptance: %s failed rc=%d\nstdout: %s\nstderr: %s" % (
            " ".join(map(shlex.quote, cmd)), p.returncode, p.stdout[-3000:], p.stderr[-3000:]))
    return p


def uid_of(name):
    return int(sh(["id", "-u", name]).stdout)


class Env:
    def __init__(self, a):
        self.a = a
        self.X = a.root
        self.svc_uid = uid_of(SVC)
        self.agent_uid = uid_of(AGENT)
        self.bin = os.path.join(self.X, "bin")
        # R3: the release ships two programs; the service one runs the daemon, init and the jobs,
        # the client one the user's and the operator's commands (through the control socket).
        self.service_bs = os.path.join(self.bin, "workspaced")
        self.client_bs = os.path.join(self.bin, "workspace")
        self.svc = os.path.join(self.X, "svc")
        self.home = os.path.join(self.X, "agent")
        self.config = os.path.join(self.svc, "config.json")
        self.bp = os.path.join(self.X, "bp")
        self.path = os.path.join(self.bp, "proj")  # the project file's path
        self.daemon_unit = SVC + "-acc-daemon" + ("-" + UNIT_TAG if UNIT_TAG else "") + ".service"
        self.xdg = "/run/user/%d" % self.svc_uid

    def root(self, *cmd, **kw):
        return sh(["sudo", "-n", "/usr/bin/env", "-i", "PATH=/usr/bin"] + list(cmd), **kw)

    def as_svc(self, *cmd, **kw):
        return sh(["sudo", "-n", "-u", SVC, "/usr/bin/env", "-i", "PATH=/usr/bin", "HOME=/nonexistent", "GOMEMLIMIT=6GiB",
                   "XDG_RUNTIME_DIR=" + self.xdg, "DBUS_SESSION_BUS_ADDRESS=unix:path=%s/bus" % self.xdg] + list(cmd), **kw)

    def as_agent(self, *cmd, **kw):
        return sh(["sudo", "-n", "-u", AGENT, "/usr/bin/env", "-i", "PATH=/usr/bin", "HOME=" + self.home, "GOMEMLIMIT=6GiB",
                   "BUILD_SNAPSHOTTER_CONTROL=%s/control.sock" % RUN, "GIT_CONFIG_NOSYSTEM=1",
                   "GIT_AUTHOR_NAME=agent", "GIT_AUTHOR_EMAIL=agent@x", "GIT_COMMITTER_NAME=agent",
                   "GIT_COMMITTER_EMAIL=agent@x"] + list(cmd), **kw)

    def bs(self, *args, **kw):
        return self.as_agent(self.client_bs, *args, **kw)

    def sandbox(self, folder, script, env=(), **kw):
        """Run SCRIPT (sh -c) as the agent in the folder's sandbox, built by the recipe
        tests/agent_sandbox.py (S3): the folder's parent and its repository's mount parent bound,
        config and hooks read-only, the canonical repository at /git-store, /run/agent.sock, the
        client at /opt/agent/bs."""
        spec = os.path.join(self.home, "folder-%s.json" % folder["id"])
        self.as_agent("sh", "-c", "cat > " + shlex.quote(spec), inp=json.dumps(folder))
        extra = []
        # The agent's identity (clearenv leaves none).
        for kv in ("GIT_AUTHOR_NAME=agent", "GIT_AUTHOR_EMAIL=agent@x", "GIT_COMMITTER_NAME=agent", "GIT_COMMITTER_EMAIL=agent@x") + tuple(env):
            extra += ["--env", kv]
        return self.as_agent("env", "BWRAP_PYTHON=" + os.path.join(self.bin, "py"),
                             "LD_LIBRARY_PATH=" + os.path.join(self.bin, "py"),
                             "python3", os.path.join(self.bin, "agent_sandbox.py"), "--folder", spec,
                             "--client", self.client_bs, "--control", RUN + "/control.sock",
                             *extra, "--", "sh", "-c", script, **kw)

    # ------------------------------------------------------------ setup
    def setup(self):
        # The plugin socket carries the name integration_test.py's fixture gives it (run/plugin.sock), so the
        # b6life picture (picture()) names it as tests/lifecycle-table.txt does.
        self.teardown(quiet=True)
        self.root("install", "-d", "-m", "0755", self.X, self.bin, os.path.join(self.bin, "py"))
        files = ["workspaced", "workspace"]
        for f in files:
            self.root("install", "-m", "0755", os.path.join(self.a.tree, f), os.path.join(self.bin, f))
        self.root("install", "-D", "-m", "0755", self.a.fuse, os.path.join(self.bin, "bin", "fuse-overlayfs"))
        self.root("install", "-m", "0755", os.path.join(os.path.dirname(os.path.abspath(__file__)), "folder_sbx.py"),
                  os.path.join(self.bin, "folder_sbx.py"))
        self.root("install", "-m", "0755", os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "tests", "agent_sandbox.py"),
                  os.path.join(self.bin, "agent_sandbox.py"))
        # The module is bwrap.so in older builds of bubblewrap and _bwrap.so (registered as bwrap._bwrap) in
        # current ones; agent_sandbox.py and folder_sbx.py import either name.
        mods = [f for f in ("bwrap.so", "_bwrap.so") if os.path.exists(os.path.join(self.a.bwrap, f))]
        if not mods:
            raise SystemExit("folder_acceptance: neither bwrap.so nor _bwrap.so in --bwrap %s" % self.a.bwrap)
        for f in mods[:1] + ["libbwrap.so.0"]:
            self.root("install", "-m", "0755", os.path.join(self.a.bwrap, f), os.path.join(self.bin, "py", f))
        self.root("install", "-d", "-m", "0755", "-o", SVC, "-g", SVC, self.svc, self.bp)
        self.root("install", "-d", "-m", "0750", "-o", SVC, "-g", SVC, self.svc + "/projects")  # as provision.sh
        self.root("install", "-d", "-m", "0700", "-o", AGENT, self.home)
        self.as_svc("systemctl", "--user", "reset-failed", check_rc=False)
        self.as_svc(self.service_bs, "init", "-config", self.config, "-root", self.svc + "/backend",
                    "-socket", self.svc + "/run/plugin.sock", "-state", self.svc + "/state", "-view", self.svc + "/view",
                    "-projects", self.svc + "/projects", "-control", RUN + "/control.sock", "-min-free-bytes", "0",
                    "-user-quota", "off", "-project-path", self.bp, "-project-path", self.svc + "/projects",
                    # Every acceptance root of these users: each run of integration_test.py's kill drivers and b6 uses
                    # its own (FOLDER_ROOT, /dev/shm/slice-folder/acc-it-*), the service's config is shared, so the next
                    # run's files must be under a prefix it allows -- the run's root and its parent (the lanes' roots).
                    "-project-path", self.X, "-project-path", os.path.dirname(os.path.abspath(self.X)),
                    "-log-file", self.svc + "/audit.jsonl",
                    "-checkpoint-depth", self.a.checkpoint_depth,
                    "-default-worktree-reservation-bytes", str(getattr(self.a, "worktree_reservation", 256 << 20)))
        self.start_daemon()
        if self.a.only != "overlaydur":  # which makes a base of its own and touches no git project
            self.fixture()

    def start_daemon(self, env=(), ready=True):
        """The daemon as a system service with the properties of deploy/overlayfs-pipeline.service
        that matter to folders: User, RuntimeDirectory (/run/<name>, removed at every stop),
        Delegate, KillMode=control-group. ENV: test hooks (a testhooks build). READY: wait for its
        readiness (False: the caller observes the start itself, folder_s3_acceptance.py joblock)."""
        extra = []
        # The agent's identity (clearenv leaves none).
        for kv in ("GIT_AUTHOR_NAME=agent", "GIT_AUTHOR_EMAIL=agent@x", "GIT_COMMITTER_NAME=agent", "GIT_COMMITTER_EMAIL=agent@x") + tuple(env):
            extra += ["-E", kv]
        self.root("systemd-run", "--quiet", "--collect", "--unit=" + self.daemon_unit, "-p", "User=" + SVC, "-p", "Group=" + SVC,
                  "-p", "UMask=0027", "-p", "RuntimeDirectory=" + SVC, "-p", "RuntimeDirectoryMode=0750", "-p", "Delegate=yes",
                  "-p", "KillMode=control-group",
                  # A test daemon never takes the host's memory (one allocated 421 GB on 2026-12-09): the Go
                  # heap is limited, and the unit too; not below 32G, because the daemon's memory admission
                  # needs headroom above E (8 GiB) + LOW (16 GiB) + a folder's cap (measured: 8G refused
                  # every folder create, "headroom - booked - E = -48336896 <= LOW").
                  "-p", "MemoryMax=32G", "-p", "MemorySwapMax=0", "-E", "GOMEMLIMIT=6GiB",
                  "-p", "ExecStartPre=+/usr/bin/install -d -m 0711 -o %s -g %s /run/%s-folders" % (SVC, SVC, SVC), *extra, self.service_bs, "daemon", "-config", self.config)
        if ready:
            self.wait_ready(armed=any(kv.startswith("BUILD_SNAPSHOTTER_TEST_KILL_AT=") for kv in env))

    def wait_ready(self, armed=False, seconds=90):
        """Until the daemon's first start attempt succeeded: its ready step writes RUN/control.sock.pid
        (daemon.go, the handover's pid file; RuntimeDirectory= removes it at every stop). The control
        socket exists from the first moment and refuses every request with 75 "starting since" until
        then, so its existence is no readiness (folder-all5: `--only kill` aborted on that 75). ARMED:
        a kill point may end this daemon before it is ready; then its exit is the readiness. The bound
        is above the daemon's own start deadline (30 s, daemon.go startDeadline)."""
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            if self.root("test", "-e", RUN + "/control.sock.pid", check_rc=False).returncode == 0:
                return
            if self.root("systemctl", "is-active", "--quiet", self.daemon_unit, check_rc=False).returncode != 0:
                if armed:
                    return
                break
            time.sleep(0.05)
        raise SystemExit("folder_acceptance: the daemon of %s did not become ready (no %s/control.sock.pid) within %d s; journal: %s" % (
            self.daemon_unit, RUN, seconds,
            self.root("journalctl", "-u", self.daemon_unit, "-n", "30", "--no-pager", check_rc=False).stdout))

    def stop_daemon(self):
        self.root("systemctl", "stop", self.daemon_unit, check_rc=False)

    def fixture(self):
        """step1.sh of the experiment, as the agent, then up (checks k out)."""
        S, P = self.home + "/subrepo", self.home + "/src"
        script = r'''
set -eu
git init -q -b main "$S"
printf 'int util_twice(int x) { return 2 * x; }\n' > "$S/util.c"
git -C "$S" add -A; git -C "$S" commit -qm sub-init
git init -q -b main "$P"; mkdir -p "$P/include" "$P/src"
cat > "$P/include/lib.h" <<'EOF'
#pragma once
#define LIBVER 1
int lib_value(void);
int f_value(void);
int util_twice(int x);
EOF
cat > "$P/src/f.c" <<'EOF'
#define AGENT 0
/* the agent edits line 1, upstream edits line 3 */
#define UP 0
#include "lib.h"
int f_value(void) { return AGENT * 100 + UP * 10 + LIBVER; }
EOF
cat > "$P/src/lib.c" <<'EOF'
#include "lib.h"
int lib_value(void) { return f_value() + util_twice(LIBVER); }
EOF
cat > "$P/src/main.c" <<'EOF'
#include <stdio.h>
#include "lib.h"
int main(void) { printf("value=%d\n", lib_value()); return 0; }
EOF
cat > "$P/build.ninja" <<'EOF'
builddir = obj
cflags = -O2 -Iinclude
rule cc
  command = gcc $cflags -MD -MF $out.d -c $in -o $out
  depfile = $out.d
  deps = gcc
rule ar
  command = rm -f $out && ar rcsD $out $in
rule link
  command = gcc $in -o $out
build obj/f.o: cc src/f.c
build obj/lib.o: cc src/lib.c
build obj/util.o: cc sub/util.c
build obj/main.o: cc src/main.c
build obj/libproj.a: ar obj/f.o obj/lib.o obj/util.o
build prog: link obj/main.o obj/libproj.a
EOF
printf 'obj/\nprog\n.ninja_log\n.ninja_deps\n.env\nnotes/\n*.local\n' > "$P/.gitignore"
cat > "$P/overlayfs-pipeline.yml" <<EOF
version: 1
project: p
path: $BP
folder:
  max_upper_bytes: "$CAP"
  trash_max_bytes: "4194304"
  build_dirs: [obj, prog, .ninja_log, .ninja_deps]
  ignored_work: ["obj/*.keep"]
EOF
[ -z "$IDLE" ] || printf '  idle_reap_hours: %s\n' "$IDLE" >> "$P/overlayfs-pipeline.yml"
git -C "$P" -c protocol.file.allow=always submodule add -q "$S" sub
git -C "$P" add -A; git -C "$P" commit -qm k; git -C "$P" tag k
sed -i '3s/.*/#define UP 1/' "$P/src/f.c"
sed -i 's/#define LIBVER 1/#define LIBVER 2/' "$P/include/lib.h"
git -C "$P" commit -qam k1; git -C "$P" tag k1
sed -i 's/value=%d/VALUE=%d/' "$P/src/main.c"
# k+2 also changes the header f.c includes: its landing rebuilds obj/f.o AFTER the folder's first
# rechain, so only the touch (mtime = now) of the agent's f.c makes that object rebuild.
sed -i 's/#define LIBVER 2/#define LIBVER 3/' "$P/include/lib.h"
git -C "$P" commit -qam k2; git -C "$P" tag k2
git -C "$P" checkout -q k
'''
        self.as_agent("env", "S=" + S, "P=" + P, "BP=" + self.path, "CAP=" + self.a.cap, "IDLE=" + getattr(self.a, "idle_reap_hours", ""), "sh", "-c", script)
        self.src = P
        self.oid = {t: self.as_agent("git", "-C", P, "rev-parse", t).stdout.strip() for t in ("k", "k1", "k2")}
        r = self.as_agent("sh", "-c", "cd %s && %s up -f overlayfs-pipeline.yml --source ." % (P, self.client_bs), check_rc=False)
        if r.returncode != 0:
            raise SystemExit("folder_acceptance: up failed rc=%d: %s %s" % (r.returncode, r.stdout[-2000:], r.stderr[-2000:]))

    def publisher(self):
        """The owner's publishing clone of the agent's repository (with its submodule), made once: what moves the
        project forward goes through it, so the repository the tests compare (self.src) is never touched."""
        pub = self.home + "/pub"
        self.as_agent("sh", "-c", '[ -d "$2/.git" ] || git -c protocol.file.allow=always clone -q --recurse-submodules "$1" "$2"', "clone", self.src, pub)
        return pub

    def _up_from(self, pub, what):
        bs = self.client_bs   # up --source: the client packs the source and the daemon imports it
        r = self.as_agent("sh", "-c", 'cd "$1" && git -c protocol.file.allow=always submodule update -q --init --recursive && "$2" up -f overlayfs-pipeline.yml --source .',
                          "up", pub, bs, check_rc=False)
        if r.returncode != 0:
            raise SystemExit("folder_acceptance: up --source (%s) failed rc=%d: %s %s" % (what, r.returncode, r.stdout[-2000:], r.stderr[-3000:]))

    def land(self, tag):
        """Move the project forward to TAG the ordinary way: the publishing clone at TAG, then `up --source`
        (a fast-forward of the published line; up checks the new tip out, no project code runs)."""
        pub = self.publisher()
        self.as_agent("sh", "-c", 'cd "$1" && git -c protocol.file.allow=always fetch -q --tags origin && git -c protocol.file.allow=always fetch -q origin HEAD && git checkout -q --detach "$2"', "land", pub, self.oid[tag])
        self._up_from(pub, tag)

    def publish(self, path, text, append=False, msg="published"):
        """Publish a change the ordinary way: a commit in the publishing clone on top of the published tip (PATH
        gets TEXT, appended when APPEND), then `up --source`. Returns the new published commit."""
        canon = os.path.join(self.svc, "projects", "p.git")
        tip = self.as_svc("git", "--git-dir", canon, "rev-parse", "refs/heads/published").stdout.strip()
        pub = self.publisher()
        self.as_agent("sh", "-c", 'cd "$1" && { git cat-file -e "$2^{commit}" 2>/dev/null || git -c protocol.file.allow=always fetch -q origin; } && '
                      'git checkout -q --detach "$2" && if [ "$5" = 1 ]; then printf %s "$4" >> "$3"; else printf %s "$4" > "$3"; fi && '
                      'git add -- "$3" && git commit -qm "$6"', "publish", pub, tip, path, text, "1" if append else "0", msg)
        self._up_from(pub, msg)
        return self.as_svc("git", "--git-dir", canon, "rev-parse", "refs/heads/published").stdout.strip()

    def teardown(self, quiet=False):
        st = os.path.join(self.svc, "state", "folders")
        if self.root("test", "-d", st, check_rc=False).returncode == 0:
            for f in [x for x in self.root("ls", st).stdout.split() if x.endswith(".json")]:
                self.root("sudo", "-n", "-u", SVC, "env", "-i", "PATH=/usr/bin", "XDG_RUNTIME_DIR=" + self.xdg,
                          self.service_bs, "folder", "-config", self.config, "-op", "release",
                          "-id", f[:-5], check_rc=False)
        self.stop_daemon()
        units = self.as_svc("systemctl", "--user", "list-units", "--plain", "--no-legend", "--all", SVC + "-folder*", check_rc=False).stdout
        for line in units.splitlines():
            if line.split():
                self.as_svc("systemctl", "--user", "stop", line.split()[0], check_rc=False)
        self.root("sh", "-c", "grep -o ' %s[^ ]*' /proc/self/mounts | while read m; do fusermount3 -u -z \"$m\"; done" % self.X, check_rc=False)
        self.root("rm", "-rf", self.X, RUN, RUN + "-folders", check_rc=False)


def create(e, *extra):
    r = e.bs("folder", "create", "--project", "p", "--json", *extra, check_rc=False)
    if r.returncode != 0:
        raise SystemExit("folder_acceptance: folder create failed rc=%d: %s %s" % (r.returncode, r.stdout, r.stderr))
    return json.loads(r.stdout)


def store_of(e, fid):
    return os.path.join(e.svc, "backend", "folders", fid)


def record(e, fid):
    """The folder's record, its git kind's part flattened up (O1 moved base,
    head, repo, waiting_rechain ... under "git"): the keys a reader used are
    read from the nested object, the generic ones from the top."""
    rec = json.loads(e.root("cat", os.path.join(e.svc, "state", "folders", fid + ".json")).stdout)
    out = dict(rec)
    if isinstance(rec.get("git"), dict):
        out.update(rec["git"])
    return out


def unit_active(e, fid):
    return e.as_svc("systemctl", "--user", "is-active", SVC + "-folder@" + fid + ".service", check_rc=False).stdout.strip()


# ------------------------------------------------------------------ S1
def s1(e):
    f = create(e, "--name", "s1")
    keys = {"mount", "path_in_container", "base", "head", "caps", "limits", "bind"}
    check("s1_create_json", keys <= set(f) and f["base"] == e.oid["k"] and f["head"] == e.oid["k"]
          and f["path_in_container"] == e.path and f["state"] == "active", json.dumps(f)[:400])
    fid = f["id"]
    store = store_of(e, fid)
    # The agent writes through the mount, from a sandbox; ownership seen inside the user namespace.
    r = e.sandbox(f, "echo hello > newfile && mkdir newdir && stat -c '%u %n' newfile newdir src/f.c "
                     "&& git config -f newcfg user.name agent && rm newcfg && sed -i 's/hello/hello/' newfile && echo GITCONFIG_OK", check_rc=False)
    owners = dict((l.split()[1], int(l.split()[0])) for l in r.stdout.splitlines() if len(l.split()) == 2 and l.split()[0].isdigit())
    check("s1_write_through", r.returncode == 0 and "GITCONFIG_OK" in r.stdout, "rc=%d %s %s" % (r.returncode, r.stdout.strip()[-300:], r.stderr.strip()[-300:]))
    check("s1_owner_existing_file", owners.get("src/f.c") == e.agent_uid, "src/f.c uid=%s agent=%d" % (owners.get("src/f.c"), e.agent_uid))
    check("s1_owner_created_file", owners.get("newfile") == e.agent_uid and owners.get("newdir") == e.agent_uid,
          "newfile uid=%s newdir uid=%s agent=%d service=%d" % (owners.get("newfile"), owners.get("newdir"), e.agent_uid, e.svc_uid))
    host = e.as_agent("stat", "-c", "%u", os.path.join(f["mount"], "src/f.c"), check_rc=False)
    check("s1_owner_host_view", host.stdout.strip() == str(e.agent_uid), "host stat as agent: %s %s" % (host.stdout.strip(), host.stderr.strip()))
    # Invisible: the sandbox binds only the parent; nothing of the store is there or in mountinfo.
    r = e.sandbox(f, "cat /proc/self/mountinfo; ls -d %s 2>&1; ls -d %s 2>&1; true" % (store, os.path.join(e.svc, "backend")))
    check("s1_paths_invisible_in_sandbox", store not in r.stdout.replace("ls: cannot access '%s'" % store, "")
          and "/backend/snapshots" not in r.stdout and "No such file or directory" in r.stdout, r.stdout[-400:])
    denied = {}
    for name in ("upper", "trash", "lock.alive", "lock.busy", "upper/src"):
        p = e.as_agent("sh", "-c", "ls %s >/dev/null 2>&1 || cat %s 2>&1 >/dev/null" % (os.path.join(store, name), os.path.join(store, name)), check_rc=False)
        denied[name] = "Permission denied" in p.stdout + p.stderr
    check("s1_store_eacces_on_host", all(denied.values()), json.dumps(denied))
    for path in (os.path.join(store, "trash"), os.path.join(store, "lock.alive")):
        p = e.as_agent("rm", "-rf", path, check_rc=False)
        check("s1_cannot_remove_" + os.path.basename(path), "Permission denied" in p.stderr, p.stderr.strip()[-200:])
    # The cap: 8 MiB of upper; a 16 MiB write fails with ENOSPC.
    r = e.sandbox(f, "dd if=/dev/zero of=big bs=1M count=16 2>&1; echo rc=$?; rm -f big", check_rc=False)
    check("s1_cap_enforced", "No space left on device" in r.stdout and "rc=0" not in r.stdout, r.stdout.strip()[-300:])
    # A second writer on the same upper is refused by the lockfile.
    rec = record(e, fid)
    e.root("install", "-d", "-o", SVC, os.path.join(e.X, "second"), os.path.join(e.X, "second-work"))
    p = e.as_svc(os.path.join(e.bin, "bin", "fuse-overlayfs"), "-o", "lowerdir=%s,upperdir=%s,workdir=%s,lockfile=%s" % (
        ":".join(rec["lowers"]), rec["store"] + "/upper", os.path.join(e.X, "second-work"), rec["store"] + "/lock"),
        os.path.join(e.X, "second"), check_rc=False)
    if p.returncode == 0:
        e.as_svc("fusermount3", "-u", os.path.join(e.X, "second"), check_rc=False)
    check("s1_second_writer_refused", p.returncode != 0 and "held by another process" in p.stderr, "rc=%d %s" % (p.returncode, p.stderr.strip()[-200:]))
    # Another agent's folder is unreachable: the parent carries an ACL for the owner only.
    acl = e.root("getfacl", "-cn", f["bind"]["source"]).stdout
    check("s1_parent_owner_only", "user:%d:--x" % e.agent_uid in acl and "group::---" in acl and "other::---" in acl, acl.replace("\n", " "))
    # The cap is booked in the daemon's ledger (status -json, space.jobs) while the folder lives.
    def booking():
        st = e.bs("status", "-json", check_rc=False)
        try:
            jobs = json.loads(st.stdout).get("space", {}).get("jobs") or []
        except ValueError:
            return "unparsable: " + st.stdout[-200:] + st.stderr[-200:]
        return sorted((j["Kind"], j["Key"], j["Booked"], j["Basis"]) for j in jobs if j["Kind"] == "folder")
    # Ruling F5: a folder holds two bookings of its cap, the upper's ("folder cap", made by the create's
    # admission) and its shadow repository's ("folder shadow cap", made by the folder pass the create
    # kicks); each is booked once (syncFolders skips a folder whose shadow booking exists).
    both = [("folder", fid, 8388608, "folder cap"), ("folder", fid, 8388608, "folder shadow cap")]
    def booked_both():
        b = booking()
        for _ in range(60):
            if b == both:
                break
            e.bs("folder", "status", fid, check_rc=False)  # kicks the pass
            time.sleep(1)
            b = booking()
        return b
    b = booked_both()
    check("s1_cap_booked_at_create", b == both, str(b))
    # A restart of the service does not kill the folder (its daemon is in its own unit).
    pid = e.as_svc("systemctl", "--user", "show", "-P", "MainPID", SVC + "-folder@" + fid + ".service").stdout.strip()
    e.root("systemctl", "restart", e.daemon_unit)
    e.wait_ready()
    time.sleep(0.5)
    pid2 = e.as_svc("systemctl", "--user", "show", "-P", "MainPID", SVC + "-folder@" + fid + ".service").stdout.strip()
    r = e.sandbox(f, "cat newfile", check_rc=False)
    check("s1_service_restart_keeps_folder", pid == pid2 and pid != "0" and r.stdout.strip() == "hello", "pid %s -> %s read=%r" % (pid, pid2, r.stdout.strip()))
    b = booked_both()
    check("s1_cap_booked_after_restart", b == both, str(b))
    # A login session of the service user that ends (a logout) leaves the lingering manager and
    # the folder unit alone.
    sess = e.root("systemd-run", "--quiet", "--wait", "--pipe", "--collect", "--uid=" + SVC, "-p", "PAMName=login",
                  "sh", "-c", "echo session=$XDG_SESSION_ID; loginctl show-user %s -P Sessions" % SVC, check_rc=False)
    time.sleep(0.5)
    pid3 = e.as_svc("systemctl", "--user", "show", "-P", "MainPID", SVC + "-folder@" + fid + ".service").stdout.strip()
    r = e.sandbox(f, "cat newfile", check_rc=False)
    linger = e.root("loginctl", "show-user", SVC, "-P", "Linger", check_rc=False).stdout.strip()
    check("s1_logout_keeps_folder", sess.returncode == 0 and re.search(r"session=\d+", sess.stdout) is not None and pid3 == pid and r.stdout.strip() == "hello" and linger == "yes",
          "session rc=%d %r; pid %s -> %s; linger=%s read=%r" % (sess.returncode, sess.stdout.strip(), pid, pid3, linger, r.stdout.strip()))
    for _ in range(100):
        if e.root("test", "-S", RUN + "/control.sock", check_rc=False).returncode == 0:
            break
        time.sleep(0.05)
    ls = e.bs("folder", "ls", "--json", check_rc=False)
    check("s1_ls_lists_own", ls.returncode == 0 and any(x["id"] == fid for x in json.loads(ls.stdout)["folders"]), ls.stdout[-300:] + ls.stderr[-300:])
    # Release: unmounts, removes the unit, the upper and the record; the booking goes.
    r = e.bs("folder", "release", fid, check_rc=False)
    check("s1_cap_unbooked_at_release", booking() == [], str(booking()))
    mounts = e.root("cat", "/proc/self/mounts").stdout
    gone = {"rc": r.returncode, "unit": unit_active(e, fid), "mounted": f["mount"] in mounts,
            "store": e.root("test", "-e", store, check_rc=False).returncode == 0,
            "parent": e.root("test", "-e", f["bind"]["source"], check_rc=False).returncode == 0,
            "record": e.root("test", "-e", os.path.join(e.svc, "state", "folders", fid + ".json"), check_rc=False).returncode == 0}
    check("s1_release", gone == {"rc": 0, "unit": "inactive", "mounted": False, "store": False, "parent": False, "record": False}
          or (gone["rc"] == 0 and gone["unit"] in ("inactive", "unknown") and not any(gone[k] for k in ("mounted", "store", "parent", "record"))),
          json.dumps(gone) + " " + r.stderr.strip()[-200:])


# ------------------------------------------------------------------ S2
PLAN_TARGET = re.compile(r"(?:-o (\S+)$|rm -f (\S+) &&)")


def plan(e, f):
    r = e.sandbox(f, "ninja -n -d explain 2>/dev/null", check_rc=False)
    out = set()
    for line in r.stdout.splitlines():
        m = PLAN_TARGET.search(line.strip())
        if m and line.startswith("["):
            out.add(m.group(1) or m.group(2))
    return out, r


OUTPUTS = ("obj/f.o", "obj/lib.o", "obj/util.o", "obj/main.o", "obj/libproj.a", "prog")


def expected_commit(e, tag):
    """The tree the folder must show: TAG's tree with the agent's line-1 edit of src/f.c."""
    script = ('set -eu; cd %s; export GIT_INDEX_FILE=$HOME/idx.%s; git read-tree %s; '
              'git show %s:src/f.c | sed "1s/.*/#define AGENT 1/" > $HOME/f.%s; '
              'b=$(git hash-object -w $HOME/f.%s); git update-index --cacheinfo 100644,$b,src/f.c; '
              't=$(git write-tree); git commit-tree $t -p %s -m expected-%s') % (e.src, tag, tag, tag, tag, tag, tag, tag)
    return e.as_agent("sh", "-c", script).stdout.strip()


def reference(e, tag, commit):
    """Clean build of COMMIT at the build path in a sandbox (the experiment's ref-k2)."""
    ref = os.path.join(e.home, "ref-" + tag)
    e.as_agent("sh", "-c", "set -eu; rm -rf %s; mkdir -p %s; cd %s; git archive %s | tar -x -C %s; "
               "git -C sub archive $(git ls-tree %s sub | awk '{print $3}') | tar -x -C %s/sub" % (ref, ref, e.src, commit, ref, commit, ref))
    r = e.as_agent("env", "BWRAP_PYTHON=" + os.path.join(e.bin, "py"), "LD_LIBRARY_PATH=" + os.path.join(e.bin, "py"),
                   "python3", os.path.join(e.bin, "folder_sbx.py"), "--bind", ref, e.path, "--chdir", e.path, "--", "ninja", check_rc=False)
    if r.returncode != 0:
        raise SystemExit("folder_acceptance: reference build failed: " + r.stdout + r.stderr)
    return ref


def compare(e, f, ref):
    diff = []
    for o in OUTPUTS:
        p = e.as_agent("cmp", os.path.join(f["mount"], o), os.path.join(ref, o), check_rc=False)
        if p.returncode != 0:
            diff.append(o)
    return diff


def view_tree(e, f):
    """The folder's working tree as a tree id, computed inside the sandbox with a temporary index."""
    r = e.sandbox(f, "export GIT_INDEX_FILE=/tmp/view.idx; git read-tree HEAD && git add -A && git write-tree", check_rc=False)
    return r.stdout.strip().splitlines()[-1] if r.returncode == 0 and r.stdout.strip() else "error: " + r.stderr[-300:]


def agent_edit_and_build(e, f):
    # The edit rewrites the file in place: `sed -i` creates a new file and fchmods it, which the fork
    # at 0b11d53a8dab refuses with EPERM under squash (fork defect, logs/fork-squash-evidence.log).
    return e.sandbox(f, "{ echo '#define AGENT 1'; tail -n +2 src/f.c; } > /tmp/f.c && cat /tmp/f.c > src/f.c && ninja 2>&1 >/tmp/ninja.log || cat /tmp/ninja.log; ./prog", check_rc=False)


def restart_with_lowers(e, fid, lowers, touch_paths=()):
    """Negative controls: the operator swaps the folder's lowers without the merge rechain."""
    unit = SVC + "-folder@" + fid + ".service"
    e.as_svc("systemctl", "--user", "stop", unit)
    path = os.path.join(e.svc, "state", "folders", fid + ".json")
    rec = record(e, fid)
    rec["lowers"] = lowers
    e.as_svc("python3", "-c", "import json,sys; open(sys.argv[1],'w').write(sys.argv[2])", path, json.dumps(rec))
    e.as_svc("systemd-run", "--user", "--quiet", "--collect", "--unit=" + unit, "-p", "Type=forking",
             "-p", "ExecStopPost=-/usr/bin/fusermount3 -u -z " + rec["mount"],
             e.service_bs, "folder-mount", "-config", e.config, "-id", fid)
    for p in touch_paths:
        e.as_agent("touch", os.path.join(rec["mount"], p))


SHAPE_STATUS = "git status --porcelain --untracked-files=all"


def shape_prepare(e, f):
    """The agent's own work in three states: one commit (src/lib.c), one staged change (a new
    file), one unstaged change (line 1 of src/f.c); returns its commit and status."""
    # GIT_CONFIG_COUNT=0: without the launcher's post-commit sync (amendment N1), so the commit stays
    # undelivered and the owner's rechain below waits for it.
    r = e.sandbox(f, "set -e; echo '/* agent commit */' >> src/lib.c; GIT_CONFIG_COUNT=0 git commit -qam 'agent: lib.c'; "
                     "echo staged > notes.txt; git add notes.txt; "
                     "{ echo '#define AGENT 1'; tail -n +2 src/f.c; } > /tmp/f.c; cat /tmp/f.c > src/f.c; "
                     "git rev-parse HEAD; " + SHAPE_STATUS, check_rc=False)
    lines = r.stdout.splitlines()
    check("s2_shape_prepared", r.returncode == 0 and len(lines) == 3, (r.stdout + r.stderr)[-400:])
    return {"commit": lines[0] if lines else "", "status": lines[1:]}


def deliver(e, f):
    """An agent request (sync, amendment N1): it carries the client's pack, the only way the engine gets the folder's
    own objects (ruling F8), and a rechain deferred for them is performed inside it."""
    r = e.sandbox(f, "bs agent sync >/dev/null", check_rc=False)
    if r.returncode != 0:
        raise SystemExit("folder_acceptance: bs agent sync in %s: %s %s" % (f["id"], r.stdout[-300:], r.stderr[-300:]))


def shape_after(e, f, base, before):
    # Ruling F8: the agent's commit is only in its own repository, so the owner's rechain is deferred
    # (nothing changes, folder ls shows it waiting) and performed inside the folder's next request.
    r = e.bs("folder", "rechain", f["id"], "--base", base, "--json", check_rc=False)
    w = record(e, f["id"]).get("waiting_rechain") or {}
    head0 = e.sandbox(f, "git rev-parse HEAD", check_rc=False).stdout.strip()
    check("s2_rechain_waits_for_request", r.returncode == 0 and w.get("base") == base and "ruling F8" in w.get("reason", "")
          and head0 == before["commit"], "rc=%d waiting=%s head=%s %s" % (r.returncode, w, head0, r.stderr[-300:]))
    deliver(e, f)
    check("s2_rechain_done_in_request", not record(e, f["id"]).get("waiting_rechain") and record(e, f["id"])["base"] == base,
          "record=%s" % {k: record(e, f["id"]).get(k) for k in ("base", "waiting_rechain")})
    st = e.sandbox(f, "git log --first-parent --format=%H -2; echo P2=$(git rev-parse HEAD^2); " + SHAPE_STATUS +
                   "; echo ---; sed -n 1p src/f.c; sed -n 3p src/f.c; tail -n 1 src/lib.c; git show HEAD:src/lib.c | tail -n 1", check_rc=False)
    lines = st.stdout.splitlines()
    ok = r.returncode == 0 and len(lines) >= 3 and lines[1] == before["commit"] and lines[2] == "P2=" + base
    check("s2_shape_commit_first_parent", ok, "rc=%d log=%s commit=%s base=%s %s" % (r.returncode, lines[:3], before["commit"], base, r.stderr[-300:]))
    status = lines[3:lines.index("---")] if "---" in lines else []
    check("s2_shape_status_kept", status == before["status"], "before=%s after=%s" % (before["status"], status))
    tail = lines[lines.index("---") + 1:] if "---" in lines else []
    check("s2_shape_content", tail == ["#define AGENT 1", "#define UP 1", "/* agent commit */", "/* agent commit */"], str(tail))


def s2(e):
    fa = create(e, "--name", "s2")
    fsw = create(e, "--name", "s2-swap")
    fto = create(e, "--name", "s2-touch")
    fc = create(e, "--name", "s2-conflict")
    fsh = create(e, "--name", "s2-shape")
    shape_before = shape_prepare(e, fsh)
    # The conflict folder changes line 3 of F, the line upstream changes in k+1.
    e.sandbox(fc, "{ head -n 2 src/f.c; echo '#define UP 7'; tail -n +4 src/f.c; } > /tmp/f.c && cat /tmp/f.c > src/f.c")
    for f in (fa, fsw, fto):
        r = agent_edit_and_build(e, f)
        check("s2_agent_build_k_" + f["id"], r.returncode == 0 and r.stdout.strip() == "value=103", r.stdout.strip() + r.stderr[-200:])
    # Source-only generations never contain outputs. After rechain, the old
    # upper's outputs must not hide targets that need a fresh build.
    cold_targets = {"obj/f.o", "obj/lib.o", "obj/util.o", "obj/main.o", "obj/libproj.a", "prog"}
    lowers_k = record(e, fa["id"])["lowers"]
    for step, tag in ((1, "k1"), (2, "k2")):
        e.land(tag)
        r = e.bs("folder", "rechain", fa["id"], "--json", check_rc=False)
        ok = check("s2_rechain%d" % step, r.returncode == 0, (r.stdout[-300:] + r.stderr[-600:]).replace("\n", " "))
        if not ok:
            return
        info = json.loads(r.stdout)
        exp = expected_commit(e, tag)
        exp_tree = e.as_agent("git", "-C", e.src, "rev-parse", exp + "^{tree}").stdout.strip()
        vt = view_tree(e, fa)
        check("s2_rechain%d_view_equals_ls_tree" % step, vt == exp_tree, "view=%s expected=%s" % (vt, exp_tree))
        lines = e.as_agent("sed", "-n", "1p;3p", os.path.join(fa["mount"], "src/f.c")).stdout.split("\n")
        check("s2_rechain%d_f_has_both_lines" % step, lines[:2] == ["#define AGENT 1", "#define UP 1"], repr(lines[:2]))
        targets, _ = plan(e, fa)
        # Step 6 deletes the ignored build outputs and the files identical to the new lower, then touches
        # every upper file it left, so their outputs are rebuilt against the rechain (nothing else does:
        # measured, with the touch removed every other check of this step still passes). src/f.c is the one
        # the rechain rewrote that survives; include/lib.h was dropped as equal to the lower above.
        touched = info["rechain"].get("touched", [])
        check("s2_rechain%d_touched_rewritten_sources" % step,
              sorted(touched) == ["src/f.c"] and not [q for q in touched if q.startswith("obj/")],
              "touched=%r" % (touched,))
        if step == 1:
            dropped = info["rechain"].get("dropped_same_as_new_lower", [])
            check("s2_rechain1_drops_redundant_header", "include/lib.h" in dropped, repr(dropped))
        check("s2_rechain%d_invalidates_old_outputs" % step, targets == cold_targets, "plan=%s want=%s; dropped_same=%s deleted_build_outputs=%d"
              % (sorted(targets), sorted(cold_targets), info["rechain"].get("dropped_same_as_new_lower"), len(info["rechain"].get("deleted_build_outputs", []))))
        b = e.sandbox(fa, "ninja >/tmp/ninja.log 2>&1 && ./prog", check_rc=False)
        expect_out = {"k1": "value=116", "k2": "VALUE=119"}[tag]
        check("s2_rechain%d_build" % step, b.returncode == 0 and b.stdout.strip() == expect_out, "%r want %r %s" % (b.stdout.strip(), expect_out, b.stderr[-200:]))
        ref = reference(e, tag, exp)
        diff = compare(e, fa, ref)
        check("s2_rechain%d_outputs_equal_clean_build" % step, not diff, "different: %s" % diff)
        st = e.sandbox(fa, "git status --porcelain --untracked-files=all; echo HEAD2=$(git rev-parse HEAD^2); git diff --cached --name-only HEAD", check_rc=False)
        out = st.stdout
        # The edit was never staged: it stays an unstaged change, the only one.
        check("s2_rechain%d_edit_uncommitted" % step, out.splitlines()[:1] == [" M src/f.c"]
              and ("HEAD2=" + info["base"]) in out and len([l for l in out.splitlines() if re.match(r"^.. ", l)]) == 1,
              out.replace("\n", " | ") + st.stderr[-200:])
        if step == 1:
            shape_after(e, fsh, info["base"], shape_before)
    # Negative controls on the two other folders (both built at k with the agent's edit).
    rec_k2 = record(e, fa["id"])
    lowers_k1 = None
    # the k1 chain = the k2 chain without its top layer (each landing adds one layer)
    lowers_k1 = rec_k2["lowers"][1:]
    if lowers_k1[1:] != lowers_k[0:] and lowers_k1[-len(lowers_k):] != lowers_k:
        check("s2_negative_chain_shape", False, "k chain %s is not the tail of the k1 chain %s" % (lowers_k, lowers_k1))
    for f, mode in ((fsw, "swap"), (fto, "touch")):
        changed1 = e.as_agent("git", "-C", e.src, "diff", "--name-only", e.oid["k"], e.oid["k1"]).stdout.split()
        changed2 = e.as_agent("git", "-C", e.src, "diff", "--name-only", e.oid["k1"], e.oid["k2"]).stdout.split()
        restart_with_lowers(e, f["id"], lowers_k1, changed1 if mode == "touch" else ())
        e.sandbox(f, "ninja >/dev/null", check_rc=False)
        restart_with_lowers(e, f["id"], rec_k2["lowers"], changed2 if mode == "touch" else ())
        b = e.sandbox(f, "ninja >/dev/null; ./prog", check_rc=False)
        line3 = e.as_agent("sed", "-n", "3p", os.path.join(f["mount"], "src/f.c")).stdout.strip()
        ref = os.path.join(e.home, "ref-k2")
        diff = compare(e, f, ref)
        check("s2_negative_%s_loses_work" % mode, line3 != "#define UP 1" or diff,
              "f.c line 3=%r outputs different from the clean build: %s prog=%r" % (line3, diff, b.stdout.strip()))
    # A conflict stays as conflict markers in the folder and is listed by `folder ls`.
    r = e.bs("folder", "rechain", fc["id"], "--base", record(e, fa["id"])["base"], "--json", check_rc=False)
    text = e.as_agent("cat", os.path.join(fc["mount"], "src/f.c"), check_rc=False).stdout
    ls = e.bs("folder", "ls", "--json", check_rc=False)
    listed = [x.get("conflicts") for x in json.loads(ls.stdout or '{"folders": []}')["folders"] if x["id"] == fc["id"]]
    check("s2_conflict_markers_and_listed", r.returncode == 0 and "<<<<<<<" in text and "#define UP 7" in text
          and "#define UP 1" in text and listed == [["src/f.c"]], "rc=%d listed=%s f.c=%r %s" % (r.returncode, listed, text[:200], r.stderr[-300:]))
    # A base off the published line: the agent's own commit on top of its k+1 (unlanded); the
    # lowers stop at the nearest first-parent ancestor with a snapshot (k, the agent's k+1 is not
    # on the line) and the difference is materialized with mtime = now.
    x = e.as_agent("sh", "-c", "set -eu; cd %s; git checkout -q k1; sed -i 's/f_value() +/f_value() + 1000 +/' src/lib.c; "
                   "git commit -qam offline; git rev-parse HEAD; git checkout -q k" % e.src).stdout.strip()
    r = e.as_agent("sh", "-c", "cd %s && %s folder create --project p --name s2-offline --base %s --json" % (e.src, e.client_bs, x), check_rc=False)
    if check("s2_offline_create", r.returncode == 0, r.stderr[-400:]):
        fo = json.loads(r.stdout)
        x_tree = e.as_agent("git", "-C", e.src, "rev-parse", x + "^{tree}").stdout.strip()
        vt = view_tree(e, fo)
        head = e.sandbox(fo, "git rev-parse HEAD; git status --porcelain --untracked-files=all", check_rc=False).stdout.split("\n")
        check("s2_offline_view_equals_ls_tree", vt == x_tree and fo["head"] == x and head[0] == x and head[1] == "",
              "view=%s want=%s head=%s status=%r generation=%s materialized=%s" % (vt, x_tree, head[0], head[1:], fo["generation"], fo["materialized"]))
        targets, _ = plan(e, fo)
        check("s2_offline_builds_from_source", targets == cold_targets,
              "plan=%s want=%s" % (sorted(targets), sorted(cold_targets)))
        b = e.sandbox(fo, "ninja >/tmp/n.log 2>&1 && ./prog", check_rc=False)
        check("s2_offline_build", b.returncode == 0 and b.stdout.strip() == "value=1016", b.stdout.strip()[-300:] + b.stderr[-200:])
        e.bs("folder", "release", fo["id"], check_rc=False)
    for f in (fa, fsw, fto, fc, fsh):
        e.bs("folder", "release", f["id"], check_rc=False)


ROLLED_BACK = {"folder-journaled", "folder-view", "folder-stopped"}


def published(e):
    """The published line, oldest first (land publishes its own commits)."""
    return e.as_svc("git", "-C", os.path.join(e.svc, "projects", "p.git"), "rev-list", "--reverse", "--first-parent",
                    "refs/heads/published").stdout.split()


def kills(e):
    """R4: SIGKILL at every exported point of family folder-rechain (journal-points; a testhooks
    build), then a daemon restart (recoveryPass): the rechain ends rolled back (before its plan)
    or rolled forward (from it), the agent's work in the same shape, one view, the mount up."""
    points = [l.split("\t")[1] for l in sh([e.service_bs, "journal-points"]).stdout.splitlines()
              if l.startswith("folder-rechain\t")]
    check("kill_points_exported", len(points) == 9, str(points))
    e.land("k1")
    line = published(e)
    k, k1 = line[0], line[1]
    kdir = os.path.join(e.X, "killonce")
    e.root("install", "-d", "-m", "0700", "-o", SVC, kdir)
    for n, point in enumerate(points):
        e.stop_daemon()
        e.start_daemon(env=("BUILD_SNAPSHOTTER_TEST_KILL_AT=" + point, "BUILD_SNAPSHOTTER_TEST_KILL_ONCE=" + kdir))
        r = e.as_agent("sh", "-c", "cd %s && %s folder create --project p --name kill%d --base %s --json" % (e.src, e.client_bs, n, k))
        f = json.loads(r.stdout)
        before = shape_prepare(e, f)
        deliver(e, f)  # ruling F8: the agent's commit reaches the engine only in a request's pack
        r = e.bs("folder", "rechain", f["id"], "--base", k1, check_rc=False)
        killed = e.root("test", "-e", os.path.join(kdir, point + ".killed"), check_rc=False).returncode == 0
        journal = os.path.join(e.svc, "state", "folders", f["id"] + ".rechain")
        left = e.root("test", "-e", journal, check_rc=False).returncode == 0
        e.stop_daemon()
        e.start_daemon()
        for _ in range(100):
            if e.root("test", "-e", journal, check_rc=False).returncode != 0:
                break
            time.sleep(0.1)
        rec = record(e, f["id"])
        want = k if point in ROLLED_BACK else k1
        st = e.sandbox(f, "git log --first-parent --format=%H -2; " + SHAPE_STATUS + "; sed -n 3p src/f.c", check_rc=False)
        lines = st.stdout.splitlines()
        views = [l.split("\t")[0] for l in e.bs("list").stdout.splitlines() if l.startswith("folder-%s-" % f["id"])]
        journal_gone = e.root("test", "-e", journal, check_rc=False).returncode != 0
        if want == k:
            work = lines[:1] == [before["commit"]] and lines[2:-1] == before["status"] and lines[-1:] == ["#define UP 0"]
        else:
            work = lines[1:2] == [before["commit"]] and lines[2:-1] == before["status"] and lines[-1:] == ["#define UP 1"]
        check("kill_%s" % point, killed and left and r.returncode != 0 and journal_gone and rec["base"] == want and work
              and len(views) == 1 and unit_active(e, f["id"]) == "active",
              "killed=%s journal_left=%s rc=%d journal_gone=%s base=%s want=%s views=%s unit=%s git=%s rechain_stderr=%r"
              % (killed, left, r.returncode, journal_gone, rec["base"][:12], "rolled-back" if want == k else "rolled-forward",
                 views, unit_active(e, f["id"]), lines, r.stderr[-400:]))
        e.bs("folder", "release", f["id"], check_rc=False)


def s4(e):
    """S4 (design section 3, A4): flattening keeps every layer a folder references. checkpoint_depth=2: the landing of k+2
    flattens k+1's chain into flat-<k+1>; a sweep follows. Folders on k and k+1 (made on the published tip, so their
    lowers are landing snapshots) still show their bases; rechain onto k+2, whose chain is the flat checkpoint, and a new
    folder on k+2 show k+2. Every landing here was verified in a verification folder mounted by the fork."""
    tree = lambda t: e.as_agent("git", "-C", e.src, "rev-parse", e.oid[t] + "^{tree}").stdout.strip()
    fk = create(e, "--name", "s4-k")
    e.land("k1")
    fk1 = create(e, "--name", "s4-k1")
    e.land("k2")
    line = published(e)
    names = [l.split("\t")[0] for l in e.bs("list").stdout.splitlines()]
    check("s4_checkpoint_made", "flat-p.1.git-" + line[1] in names, "flat=%s line=%s" % ([n for n in names if n.startswith("flat-")], line))
    sw = e.as_svc(e.service_bs, "sweep", "-config", e.config, "-apply", check_rc=False)
    after = [l.split("\t")[0] for l in e.bs("list").stdout.splitlines()]
    check("s4_sweep_keeps_folder_layers", sw.returncode == 0 and all("p.1.git-" + c in after for c in line[:2]),
          "kept=%s %s" % (sorted(after), sw.stderr[-300:].replace("\n", " ")))
    for f, t in ((fk, "k"), (fk1, "k1")):
        vt = view_tree(e, f)
        check("s4_after_flatten_folder_%s_shows_base" % t, vt == tree(t), "view=%s want=%s" % (vt, tree(t)))
    r = e.bs("folder", "rechain", fk1["id"], "--base", line[2], "--json", check_rc=False)
    vt = view_tree(e, fk1)
    check("s4_rechain_onto_flattened_chain", r.returncode == 0 and vt == tree("k2"), "rc=%d view=%s want=%s %s"
          % (r.returncode, vt, tree("k2"), r.stderr[-300:]))
    f2 = create(e, "--name", "s4-k2")
    rec = record(e, f2["id"])
    vt = view_tree(e, f2)
    check("s4_new_folder_on_flattened_chain", vt == tree("k2") and len(rec["lowers"]) == 2,
          "view=%s want=%s lowers=%s" % (vt, tree("k2"), rec["lowers"]))
    for f in (fk, fk1, f2):
        e.bs("folder", "release", f["id"], check_rc=False)
    # Control: with no folder left, the sweep reclaims the flattened k+1 layer (what the folders kept).
    sw = e.as_svc(e.service_bs, "sweep", "-config", e.config, "-apply", check_rc=False)
    after = [l.split("\t")[0] for l in e.bs("list").stdout.splitlines()]
    check("s4_control_sweep_reclaims_unreferenced", "p.1.git-" + line[1] not in after, "left=%s" % sorted(after))


def restart(e):
    """S4 (design section 3: the restart policy re-seeds the base layer) with an agent folder on that base.
    (a) The published line moved out of band to M (k+1's tree, parent k+1; no snapshot of M): the generation of the
    line resolves to the nearest first-parent ancestor with a snapshot (k+1), so nothing is re-seeded; the folder keeps
    its view and edit; rechain onto M (D1) keeps the edit uncommitted with upstream's line 3.
    (b) The store lost (daemon and folder unit stopped, backend removed, as a tmpfs reboot): the restart policy re-seeds
    the published tip; what the folder keeps is recorded (its upper lives in the lost store)."""
    f = create(e, "--name", "rs")
    e.sandbox(f, "{ echo '#define AGENT 1'; tail -n +2 src/f.c; } > /tmp/f.c && cat /tmp/f.c > src/f.c")
    lowers = record(e, f["id"])["lowers"]
    e.land("k1")
    canon = os.path.join(e.svc, "projects", "p.git")
    tip = published(e)[-1]
    m = e.as_svc("env", "GIT_AUTHOR_NAME=svc", "GIT_AUTHOR_EMAIL=svc@x", "GIT_COMMITTER_NAME=svc", "GIT_COMMITTER_EMAIL=svc@x",
                 "git", "-C", canon, "commit-tree", tip + "^{tree}", "-p", tip, "-m", "out of band").stdout.strip()
    e.as_svc("git", "-C", canon, "update-ref", "refs/heads/published", m, tip)
    gen = lambda: e.as_svc(e.service_bs, "generation", "-config", e.config, "-project", "p", check_rc=False)
    e.stop_daemon()
    e.start_daemon()
    g = gen()
    check("rs_a_no_reseed_ancestor_generation", g.returncode == 0 and g.stdout.strip().endswith(tip), g.stdout.strip() + g.stderr[-200:])
    sw = e.as_svc(e.service_bs, "sweep", "-config", e.config, "-apply", check_rc=False)
    kept = all(e.root("test", "-d", d, check_rc=False).returncode == 0 for d in lowers)
    check("rs_a_folder_layers_kept", sw.returncode == 0 and kept, "lowers_exist=%s %s" % (kept, sw.stderr[-200:].replace("\n", " ")))
    lines = e.as_agent("sed", "-n", "1p;3p", os.path.join(f["mount"], "src/f.c")).stdout.split("\n")
    st = e.sandbox(f, "git status --porcelain --untracked-files=all", check_rc=False).stdout.splitlines()
    check("rs_a_view_and_edit_kept", lines[:2] == ["#define AGENT 1", "#define UP 0"] and st == [" M src/f.c"], "%r %r" % (lines[:2], st))
    # A rechain needs the new base's own snapshot (slice S2's rule): onto M it is refused, the folder unchanged; onto
    # k+1 (the generation the line resolves to) it rebases by D1.
    r = e.bs("folder", "rechain", f["id"], "--base", m, "--json", check_rc=False)
    lines = e.as_agent("sed", "-n", "1p;3p", os.path.join(f["mount"], "src/f.c")).stdout.split("\n")
    check("rs_a_rechain_onto_unseeded_tip_refused", r.returncode == 2 and "has no snapshot" in r.stderr and lines[:2] == ["#define AGENT 1", "#define UP 0"],
          "rc=%d %r %s" % (r.returncode, lines[:2], r.stderr[-200:].replace("\n", " ")))
    r = e.bs("folder", "rechain", f["id"], "--base", tip, "--json", check_rc=False)
    lines = e.as_agent("sed", "-n", "1p;3p", os.path.join(f["mount"], "src/f.c")).stdout.split("\n")
    st = e.sandbox(f, "git status --porcelain --untracked-files=all", check_rc=False).stdout.splitlines()
    check("rs_a_rechain_onto_generation", r.returncode == 0 and lines[:2] == ["#define AGENT 1", "#define UP 1"] and st == [" M src/f.c"],
          "rc=%d %r %r %s" % (r.returncode, lines[:2], st, r.stderr[-300:].replace("\n", " ")))
    # (b) store loss. S5: the folder's state is in its shadow (the folder pass takes it every 60 s and
    # after a folder request; taken here directly so the test does not depend on that period).
    shadow_now(e, f["id"])
    e.stop_daemon()
    e.as_svc("systemctl", "--user", "stop", SVC + "-folder@" + f["id"] + ".service", check_rc=False)
    e.root("sh", "-c", "grep -o ' %s[^ ]*' /proc/self/mounts | while read m; do fusermount3 -u -z \"$m\"; done" % e.svc, check_rc=False)
    e.root("rm", "-rf", os.path.join(e.svc, "backend"))
    e.start_daemon()
    for _ in range(300):
        if gen().returncode == 0:
            break
        time.sleep(0.2)
    g = gen()
    check("rs_b_reseeded_after_store_loss", g.returncode == 0 and g.stdout.strip().endswith(m), g.stdout.strip() + g.stderr[-300:])
    wait_restored(e, [f["id"]])
    rec = e.root("cat", os.path.join(e.svc, "state", "folders", f["id"] + ".json"), check_rc=False)
    view = e.as_agent("sed", "-n", "1p;3p", os.path.join(f["mount"], "src/f.c"), check_rc=False)
    check("rs_b_folder_keeps_view_and_edit", view.returncode == 0 and view.stdout.split("\n")[:2] == ["#define AGENT 1", "#define UP 1"],
          "record_exists=%s unit=%s view_rc=%d view=%r err=%s" % (rec.returncode == 0, unit_active(e, f["id"]), view.returncode,
                                                                   view.stdout[:80], view.stderr[-200:].strip()))
    e.bs("folder", "release", f["id"], check_rc=False)


# ------------------------------------------------------------------ rechain keeps the agent's work
KEEP_PLANT = ("mkdir -p notes && printf 'TOKEN=secret\\n' > .env && printf '# plan\\nstep 1\\n' > notes/plan.md "
              "&& printf 'scratch\\n' > scratch.txt")
KEEP_STATUS = "git status --porcelain --ignored --untracked-files=all"


def untracked_and_ignored(e, f):
    """{path: sha256} of the folder's untracked (??) and ignored (!!) files, read in its sandbox,
    and the status lines themselves."""
    r = e.sandbox(f, KEEP_STATUS, check_rc=False)
    st = r.stdout.splitlines()
    paths = [l[3:] for l in st if l[:3] in ("?? ", "!! ") and not l.endswith("/")]
    sums = {}
    if paths:
        h = e.sandbox(f, "sha256sum -- " + " ".join(map(shlex.quote, paths)), check_rc=False)
        for l in h.stdout.splitlines():
            d, _, p = l.partition("  ")
            sums[p] = d
    return sums, st


def in_upper(e, f, rel):
    return e.root("test", "-e", os.path.join(store_of(e, f["id"]), "upper", rel), check_rc=False).returncode == 0


def cleaned_listed(e, fid):
    ls = e.bs("folder", "ls", "--json", check_rc=False)
    return [x.get("cleaned") for x in json.loads(ls.stdout or '{"folders": []}')["folders"] if x["id"] == fid]


def keep(e):
    """C2 as corrected (A5): a rechain deletes only ignored files under folder.build_dirs; the agent's
    ignored files elsewhere (.env, notes/plan.md) and its untracked files survive two rechains
    byte-identical; what was deleted is shown by `folder ls`; a project without build_dirs loses
    nothing."""
    f = create(e, "--name", "keep")
    p = e.sandbox(f, KEEP_PLANT, check_rc=False)
    b = agent_edit_and_build(e, f)
    check("keep_planted_and_built", p.returncode == 0 and b.stdout.strip() == "value=103", (p.stderr + b.stdout + b.stderr)[-300:])
    # folder.ignored_work (obj/*.keep): an ignored file under a build directory that is work all the same.
    kw = e.sandbox(f, "printf 'keep me\\n' > obj/note.keep && sha256sum obj/note.keep", check_rc=False)
    kw_sum = kw.stdout.split()[0] if kw.returncode == 0 and kw.stdout else None
    check("keep_ignored_work_planted", kw_sum is not None and in_upper(e, f, "obj/note.keep"), (kw.stdout + kw.stderr)[-300:])
    before, st0 = untracked_and_ignored(e, f)
    planted = {".env", "notes/plan.md", "scratch.txt"}
    check("keep_planted_seen", planted <= set(before), str(st0))
    for step, tag in ((1, "k1"), (2, "k2")):
        e.land(tag)
        r = e.bs("folder", "rechain", f["id"], "--json", check_rc=False)
        if not check("keep_rechain%d" % step, r.returncode == 0, (r.stdout[-300:] + r.stderr[-600:]).replace("\n", " ")):
            return
        rep_ = json.loads(r.stdout)["rechain"]
        after, st = untracked_and_ignored(e, f)
        check("keep_rechain%d_work_byte_identical" % step, all(after.get(q) == before[q] for q in planted),
              "before=%s after=%s" % ({q: before.get(q) for q in planted}, {q: after.get(q) for q in planted}))
        check("keep_rechain%d_status_shows_work" % step, {"!! .env", "!! notes/plan.md", "?? scratch.txt"} <= set(st), str(st))
        kw = e.sandbox(f, "sha256sum obj/note.keep", check_rc=False)
        deleted_ = rep_.get("deleted_build_outputs") or []
        check("keep_rechain%d_ignored_work_under_build_dir_kept" % step,
              kw.returncode == 0 and kw.stdout.split()[:1] == [kw_sum] and in_upper(e, f, "obj/note.keep") and "obj/note.keep" not in deleted_,
              "sum=%r want=%s deleted=%s" % (kw.stdout.strip() + kw.stderr.strip(), kw_sum, deleted_))
        if step == 1:
            deleted = rep_.get("deleted_build_outputs") or []
            # Only paths under the fixture's folder.build_dirs (obj, prog, .ninja_log, .ninja_deps).
            outside = [q for q in deleted if not (q.startswith("obj/") or q in ("prog", ".ninja_log", ".ninja_deps"))]
            check("keep_build_output_removed", "obj/f.o" in deleted and not outside and not in_upper(e, f, "obj/f.o"),
                  "deleted=%s outside=%s f.o in upper=%s" % (deleted, outside, in_upper(e, f, "obj/f.o")))
            cl = cleaned_listed(e, f["id"])
            check("keep_cleanup_reported", len(cl) == 1 and cl[0] and cl[0]["files"] == len(deleted) and cl[0]["files"] > 0
                  and cl[0]["bytes"] > 0 and cl[0]["bytes"] == rep_.get("deleted_build_bytes"), "ls cleaned=%s report files=%d bytes=%s" % (cl, len(deleted), rep_.get("deleted_build_bytes")))
            txt = e.bs("folder", "ls", check_rc=False)
            st_ = e.sandbox(f, "bs agent status", check_rc=False)
            try:
                agent_cl = json.loads(st_.stdout).get("cleaned")
            except ValueError:
                agent_cl = None
            check("keep_cleanup_in_ls_text_and_status", "\tcleaned\tfiles=%d\t" % len(deleted) in txt.stdout and agent_cl == cl[0],
                  "ls=%r status cleaned=%s %s" % (txt.stdout[-300:], agent_cl, st_.stderr[-300:]))
            targets, _ = plan(e, f)
            bb = e.sandbox(f, "ninja >/tmp/n.log 2>&1 || cat /tmp/n.log; ./prog", check_rc=False)
            check("keep_build_output_rebuilt", "obj/f.o" in targets and bb.stdout.strip() == "value=116" and in_upper(e, f, "obj/f.o"),
                  "plan=%s prog=%r f.o in upper=%s" % (sorted(targets), bb.stdout.strip(), in_upper(e, f, "obj/f.o")))
    e.bs("folder", "release", f["id"], check_rc=False)
    # A project that declares no build_dirs: same tree, its own way forward. pnb is created on k
    # (the tree the fixture is checked out at), then moved to k+1 as land() moves a project: the
    # owner's publishing clone at k+1 and `up --source`, a fast-forward of pnb's published line
    # whose new tip up checks out (no project code runs).
    # The file's keys start at column 0 (path: is top level, not under folder:), so both sed
    # patterns anchor there; a two-space `path:` pattern matches nothing and leaves pnb claiming
    # p's path, which the create of the claim refuses ("overlaps the claim of project p").
    nb = os.path.join(e.home, "nb.yml")
    e.as_agent("sh", "-c", "sed -e 's/^project: p$/project: pnb/' -e 's#^path: .*#path: %s#' -e '/build_dirs/d' %s/overlayfs-pipeline.yml > %s"
               % (e.path + "-nb", e.src, nb))
    pub = e.publisher()
    e.as_agent("sh", "-c", 'cd "$1" && git -c protocol.file.allow=always fetch -q --tags origin && git checkout -q --detach "$2" && '
                           'git -c protocol.file.allow=always submodule update -q --init --recursive',
               "pnb-k1", pub, e.oid["k1"])
    r = e.as_agent("sh", "-c", 'cd "$1" && "$2" up -f "$3" --source . && "$2" up -f "$3" --source "$4"',
                   "pnb-up", e.src, e.client_bs, nb, pub, check_rc=False)
    if not check("keep_nb_project_up", r.returncode == 0, (r.stdout + r.stderr)[-400:]):
        return
    r = e.as_agent("sh", "-c", "cd %s && %s folder create --project pnb --name nb --base %s --json" % (e.src, e.client_bs, e.oid["k"]), check_rc=False)
    if not check("keep_nb_create", r.returncode == 0, r.stderr[-300:]):
        return
    g = json.loads(r.stdout)
    e.sandbox(g, KEEP_PLANT, check_rc=False)
    agent_edit_and_build(e, g)
    before, _ = untracked_and_ignored(e, g)
    # The agent's own files: those in its upper (the others show the lower, which the rechain changes).
    before = {q: d for q, d in before.items() if in_upper(e, g, q)}
    r = e.bs("folder", "rechain", g["id"], "--json", check_rc=False)  # onto pnb's published tip (its k+1)
    after, st = untracked_and_ignored(e, g)
    lost = sorted(q for q in before if after.get(q) != before[q])
    deleted = json.loads(r.stdout)["rechain"].get("deleted_build_outputs") if r.returncode == 0 else None
    cl = cleaned_listed(e, g["id"])
    check("keep_no_build_dirs_loses_nothing", r.returncode == 0 and not lost and deleted == [] and in_upper(e, g, "obj/f.o")
          and len(cl) == 1 and cl[0] and cl[0]["files"] == 0, "rc=%d lost=%s deleted=%s cleaned=%s files=%d %s"
          % (r.returncode, lost, deleted, cl, len(before), r.stderr[-1200:]))
    e.bs("folder", "release", g["id"], check_rc=False)
# ------------------------------------------------------------------ S5
def svc_folder(e, *args, **kw):
    """`folder -config C -op ...` as the service (its own ops: shadow, tick)."""
    return e.as_svc(e.service_bs, "folder", "-config", e.config, *args, **kw)


def shadow_now(e, fid):
    return svc_folder(e, "-op", "shadow", "-id", fid, "-json", check_rc=False)


def shadow_repo(e, fid):
    return os.path.join(e.svc, "projects", "p", "shadows", fid + ".git")


def ls_views(e):
    r = svc_folder(e, "-op", "ls", "-json", check_rc=False)
    try:
        return {f["id"]: f for f in json.loads(r.stdout)["folders"] or []}
    except (ValueError, KeyError, TypeError):
        return {}


def wait_restored(e, ids, secs=240):
    """Until every folder of IDS is restored or lost after a store loss (the daemon's folder pass,
    kicked when the project's runtime is restored), at most SECS; returns the ls views."""
    deadline = time.time() + secs
    views = {}
    while time.time() < deadline:
        views = ls_views(e)
        if all(views.get(i) and (views[i].get("restored") or views[i].get("lost")) for i in ids):
            break
        time.sleep(1)
    return views


def store_loss(e, ids):
    """As rs_b: daemon and folder units stopped, mounts gone, the backend removed (a tmpfs reboot)."""
    e.stop_daemon()
    for i in ids:
        e.as_svc("systemctl", "--user", "stop", SVC + "-folder@" + i + ".service", check_rc=False)
    e.root("sh", "-c", "grep -o ' %s[^ ]*' /proc/self/mounts | while read m; do fusermount3 -u -z \"$m\"; done" % e.svc, check_rc=False)
    e.root("rm", "-rf", os.path.join(e.svc, "backend"))
    e.start_daemon()


def s5(e):
    """S5: the shadow of a folder, and the folder rebuilt from it after a store loss (A4, D1)."""
    f = create(e, "--name", "s5a")
    before = e.sandbox(f, "{ echo '#define AGENT 1'; tail -n +2 src/f.c; } > /tmp/f.c && cat /tmp/f.c > src/f.c "
                          "&& echo note > notes.txt && chmod 600 notes.txt && echo s > staged.txt && git add staged.txt && echo plan > plan.local "
                          "&& ninja >/dev/null && git status --porcelain --untracked-files=all", check_rc=False)
    before_st = before.stdout.splitlines()
    sh = shadow_now(e, "s5a")
    rep = json.loads(sh.stdout) if sh.returncode == 0 else {}
    repo = shadow_repo(e, "s5a")
    ref = e.as_svc("git", "--git-dir", repo, "rev-parse", "refs/overlayfs-pipeline/shadow/s5a", check_rc=False)
    names = e.as_svc("git", "--git-dir", repo, "ls-tree", "-r", "--name-only", ref.stdout.strip(), check_rc=False).stdout.split()
    check("s5_shadow_taken", sh.returncode == 0 and ref.returncode == 0 and ref.stdout.strip() == rep.get("commit")
          and {"notes.txt", "staged.txt", "src/f.c"} <= set(names),
          "rc=%d %s ref=%s names=%s" % (sh.returncode, sh.stderr[-300:], ref.stdout.strip(), names[:20]))
    check("s5_shadow_excludes_build_outputs", names and not any(n.startswith("obj/") or n == "prog" or n.startswith(".ninja") for n in names),
          str(names))
    # Out of the agent's reach: on the host (service-private) and from its sandbox (not in its repository).
    host = e.as_agent("ls", repo, check_rc=False)
    sb = e.sandbox(f, "git update-ref -d refs/overlayfs-pipeline/shadow/s5a; git for-each-ref refs/overlayfs-pipeline; "
                      "rm -rf %s 2>&1; ls %s 2>&1; echo done" % (repo, os.path.dirname(repo)), check_rc=False)
    ref2 = e.as_svc("git", "--git-dir", repo, "rev-parse", "refs/overlayfs-pipeline/shadow/s5a", check_rc=False)
    check("s5_shadow_out_of_agent_reach", host.returncode != 0 and "Permission denied" in host.stderr
          and ref2.stdout.strip() == ref.stdout.strip() and ref2.returncode == 0,
          "host=%r sandbox=%r ref %s -> %s" % (host.stderr.strip()[-120:], sb.stdout.strip()[-200:], ref.stdout.strip(), ref2.stdout.strip()))
    # The daemon's pass shadows a change by itself (a folder request kicks it; otherwise every 60 s).
    e.sandbox(f, "echo more >> notes.txt")
    e.bs("folder", "status", "s5a", check_rc=False)
    new = None
    for _ in range(120):
        new = (ls_views(e).get("s5a") or {}).get("shadow") or {}
        if new.get("commit") and new["commit"] != rep.get("commit"):
            break
        time.sleep(1)
    check("s5_pass_shadows_changes", new.get("commit") not in (None, rep.get("commit")), "shadow %s -> %s" % (rep.get("commit"), new))
    # A folder whose shadow is gone.
    g = create(e, "--name", "s5b")
    e.sandbox(g, "echo x > lostedit.txt")
    shadow_now(e, "s5b")
    e.root("rm", "-rf", shadow_repo(e, "s5b"))
    e.land("k1")
    tip = published(e)[-1]
    store_loss(e, ["s5a", "s5b"])
    views = wait_restored(e, ["s5a", "s5b"])
    lines = e.as_agent("sed", "-n", "1p;3p", os.path.join(f["mount"], "src/f.c"), check_rc=False).stdout.split("\n")
    check("s5_restore_view_and_edit", lines[:2] == ["#define AGENT 1", "#define UP 1"], "%r views=%s" % (lines[:2], json.dumps(views.get("s5a"))[:600]))
    st = e.sandbox(f, "git status --porcelain --untracked-files=all", check_rc=False).stdout.splitlines()
    check("s5_restore_status_as_before", before_st and st == before_st, "before=%r after=%r" % (before_st, st))
    hd = e.sandbox(f, "git merge-base --is-ancestor %s HEAD && echo ON_TIP; git log --oneline -3" % tip, check_rc=False)
    check("s5_restore_head_on_tip", "ON_TIP" in hd.stdout, hd.stdout.strip()[-300:] + hd.stderr[-200:])
    md = e.sandbox(f, "stat -c %a notes.txt; cat notes.txt", check_rc=False)
    check("s5_restore_modes_and_untracked", md.stdout.split() == ["600", "note", "more"], md.stdout.strip() + md.stderr[-200:])
    # A5: an ignored file outside the build directories is work: kept by the shadow, restored.
    pl = e.sandbox(f, "cat plan.local; git check-ignore plan.local", check_rc=False)
    check("s5_restore_keeps_ignored_work", pl.stdout.split() == ["plan", "plan.local"], pl.stdout.strip() + pl.stderr[-200:])
    b = e.sandbox(f, "ninja >/dev/null && ./prog", check_rc=False)
    check("s5_restore_build_works", b.returncode == 0 and b.stdout.strip() == "value=116", "rc=%d %r %s" % (b.returncode, b.stdout[-200:], b.stderr[-300:]))
    rs = (views.get("s5a") or {}).get("restored") or {}
    check("s5_restore_reports_kept_and_lost", any("build outputs" in x for x in rs.get("lost", []))
          and any(("after the shadow of " + rs.get("shadow_taken", "?")) in x for x in rs.get("lost", [])) and rs.get("base") == tip,
          json.dumps(rs)[:600])
    lv = (views.get("s5b") or {}).get("lost") or {}
    empty = e.root("ls", "-A", os.path.join(g["mount"]), check_rc=False).stdout.split()
    human = e.bs("folder", "ls", check_rc=False).stdout
    check("s5_lost_without_shadow_reported", "no shadow" in lv.get("reason", "") and unit_active(e, "s5b") != "active"
          and empty == [] and "lost" in human and "s5b" in human, "lost=%s mount=%s ls=%r" % (lv, empty, human[-400:]))
    for i in ("s5a", "s5b"):
        e.bs("folder", "release", i, check_rc=False)
    s5_shadow_cap(e)


def restore_kills(e):
    """R4 (slice folder-r4): a restore after a store loss SIGKILLed at every point of family folder-restore ends,
    after the next daemon start, restored: mounted, the agent's work as the shadow holds it, no journal, one view.
    Needs a testhooks build."""
    points = [l.split("\t")[1] for l in sh([e.service_bs, "journal-points"]).stdout.splitlines()
              if l.startswith("folder-restore\t")]
    check("kill_restore_points_exported", len(points) == 3, str(points))
    kdir = os.path.join(e.X, "killonce-restore")
    e.root("install", "-d", "-m", "0700", "-o", SVC, kdir)
    for n, point in enumerate(points):
        fid = "rk%d" % n
        f = create(e, "--name", fid)
        e.sandbox(f, "echo work%d > rk.txt && echo s > staged.txt && git add staged.txt" % n, check_rc=False)
        shadow_now(e, fid)
        # store_loss with the kill armed in the daemon that restores.
        e.stop_daemon()
        e.as_svc("systemctl", "--user", "stop", SVC + "-folder@" + fid + ".service", check_rc=False)
        e.root("sh", "-c", "grep -o ' %s[^ ]*' /proc/self/mounts | while read m; do fusermount3 -u -z \"$m\"; done" % e.svc, check_rc=False)
        e.root("rm", "-rf", os.path.join(e.svc, "backend"))
        e.start_daemon(env=("BUILD_SNAPSHOTTER_TEST_KILL_AT=" + point, "BUILD_SNAPSHOTTER_TEST_KILL_ONCE=" + kdir))
        killed = False
        for _ in range(2400):
            killed = e.root("test", "-e", os.path.join(kdir, point + ".killed"), check_rc=False).returncode == 0
            if killed:
                break
            time.sleep(0.1)
        journal = os.path.join(e.svc, "state", "folders", fid + ".restore")
        left = e.root("test", "-e", journal, check_rc=False).returncode == 0
        e.stop_daemon()
        e.start_daemon()
        views = wait_restored(e, [fid])
        for _ in range(100):
            if e.root("test", "-e", journal, check_rc=False).returncode != 0:
                break
            time.sleep(0.1)
        stayed = e.root("test", "-e", journal, check_rc=False).returncode == 0
        work = e.sandbox(f, "cat rk.txt; git status --porcelain --untracked-files=all", check_rc=False).stdout.split()
        snaps = [l.split("\t")[0] for l in e.bs("list").stdout.splitlines() if l.startswith("folder-%s-" % fid)]
        v = views.get(fid) or {}
        check("kill_restore_%s" % point, killed and left and not stayed and bool(v.get("restored")) and unit_active(e, fid) == "active"
              and work == ["work%d" % n, "A", "staged.txt", "??", "rk.txt"] and len(snaps) == 1,
              "killed=%s journal_left=%s journal_stayed=%s restored=%s unit=%s work=%s views=%s" % (
                  killed, left, stayed, bool(v.get("restored")), unit_active(e, fid), work, snaps))
        e.bs("folder", "release", fid, check_rc=False)


def s5_shadow_cap(e):
    """Ruling F5: the shadow repository is collected, capped (the folder's max_upper_bytes), booked in
    the ledger, and removed at release. The review measured 65 MiB, then 129 MiB for two versions of
    an ignored 64 MiB output, with nothing collecting or booking them."""
    cap = int(e.a.cap)
    f = create(e, "--name", "s5c")
    sizes = []
    for n in (1, 2):
        e.sandbox(f, "head -c %d /dev/urandom > big.local && git check-ignore -q big.local" % (cap * 3 // 8))
        r = shadow_now(e, "s5c")
        rep = json.loads(r.stdout) if r.returncode == 0 else {}
        sizes.append(rep.get("shadow_bytes", -1))
    check("s5_shadow_collected", 0 < sizes[1] < cap * 5 // 8, "shadow bytes after each version of a %d-byte ignored file: %s" % (cap * 3 // 8, sizes))
    jobs = []
    for _ in range(60):
        e.bs("folder", "status", "s5c", check_rc=False)  # kicks the pass
        jobs = [j for j in json.loads(e.bs("status", "-json").stdout).get("space", {}).get("jobs") or []
                if j["Kind"] == "folder" and j["Key"] == "s5c"]
        if any(j["Basis"] == "folder shadow cap" for j in jobs):
            break
        time.sleep(1)
    check("s5_ledger_books_shadow", any(j["Basis"] == "folder shadow cap" and j["Booked"] == cap and j["Upper"] > 0 for j in jobs)
          and any(j["Basis"] == "folder cap" for j in jobs), str(jobs))
    # A stash of a large file (in the folder's repository, outside the upper's cap) and the ignored file:
    # the shadow would exceed the cap -> refused, named, and the folder not reapable.
    # A fresh folder, within the caps: the upper holds one of the two files at a time, the repository the stash.
    g = create(e, "--name", "s5d")
    w = e.sandbox(g, "head -c %d /dev/urandom > big.bin && git add big.bin && git stash -q && test ! -e big.bin "
                     "&& head -c %d /dev/urandom > big.local && bs agent sync >/dev/null" % (cap * 5 // 8, cap * 7 // 16), check_rc=False)
    r = shadow_now(e, "s5d")
    rec = record(e, "s5d")
    refused = rec.get("shadow_refused") or {}
    check("s5_shadow_cap_refused", w.returncode == 0 and r.returncode != 0 and "shadow refused" in r.stderr and "s5d" in r.stderr
          and "bytes" in r.stderr and refused.get("bytes", 0) > cap and refused.get("cap") == cap,
          "setup rc=%d %r; rc=%d err=%r refused=%s" % (w.returncode, w.stderr[-200:], r.returncode, r.stderr[-400:], refused))
    left = e.root("du", "-sb", shadow_repo(e, "s5d"), check_rc=False).stdout.split()
    check("s5_shadow_cap_refused_rolled_back", left and int(left[0]) <= cap, str(left))
    e.bs("folder", "release", "s5d", check_rc=False)
    e.bs("folder", "release", "s5c", check_rc=False)
    check("s5_release_collects_shadow", e.root("test", "-e", shadow_repo(e, "s5c"), check_rc=False).returncode != 0,
          shadow_repo(e, "s5c"))


def wait_unit_active(e, fid, tries=240):
    """Whether FID's unit is active, waiting while a reaper pass holds it stopped: the daemon's own passes
    keep running beside the test's checks and stop a folder to inspect it, then mount it again
    (independent-folder5 round 2: s5_reap_keeps_skipwt saw the right keep reason and the unit not active)."""
    for _ in range(tries):
        if unit_active(e, fid) == "active":
            return True
        time.sleep(0.5)
    return False


def audit_lines(e, msg):
    out = []
    for l in e.root("cat", os.path.join(e.svc, "audit.jsonl"), check_rc=False).stdout.splitlines():
        try:
            rec = json.loads(l)
        except ValueError:
            continue
        if rec.get("msg") == msg:
            out.append(rec)
    return out


def reap(e):
    """S5 reaper (A5) with folder.idle_reap_hours = --idle-reap-hours (run with 0.005: 18 s), trash
    without build outputs (C4), and the ledger's charge of an upper."""
    scripts = {"rp-build": "ninja >/dev/null && dd if=/dev/zero of=obj/big bs=1M count=2 2>/dev/null",
               "rp-edit": "ninja >/dev/null && echo x > untracked.txt",
               "rp-ignored": "ninja >/dev/null && echo x > notes.local",
               "rp-keepglob": "ninja >/dev/null && echo x > obj/x.keep",
               # main.o rebuilt into the upper first (the lower's warm copy is no trash candidate).
               "rp-trash": "touch src/main.c && ninja >/dev/null && echo x > notes.local && rm obj/main.o notes.local"}
    # Ruling F4: work the working tree does not show, each counted by the old worktree reaper (created after
    # the ledger check below, so the first folders are not reaped before it).
    # Each ends with an agent request where its work made objects: the request's pack is how the engine gets
    # them (ruling F8); without it the folder is kept as waiting for its next request instead.
    later = {"rp-stash": "echo '/* stashed */' >> src/main.c && git stash -q && git status --porcelain && bs agent sync >/dev/null",
             "rp-skipwt": "echo '/* hidden */' >> src/main.c && git update-index --skip-worktree src/main.c",
             "rp-subedit": "echo '/* sub */' >> sub/util.c",
             "rp-commit": "echo '/* local */' >> src/main.c && git commit -qam local && bs agent sync >/dev/null",
             # Ruling F8: the same commit never delivered (GIT_CONFIG_COUNT=0: without the launcher's
             # post-commit sync): kept, waiting for the folder's next request.
             "rp-undelivered": "echo '/* local */' >> src/main.c && GIT_CONFIG_COUNT=0 git commit -qam local",
             # Amendment N1: the launcher's post-commit hook delivers a commit (`bs agent sync`) with no
             # request of the agent: kept as unlanded work, not as waiting.
             "rp-hooked": "echo '/* hooked */' >> src/main.c && git commit -qam hooked",
             # Amendment N2: the published line has a commit whose change differs from the agent's only in
             # whitespace (the agent's line is indented: a different program for a whitespace-sensitive
             # language); `patch-id --stable` matched them. The agent's commit is its own work: kept.
             # A new file, so the publication does not touch src/main.c, which rp-landed's change goes into.
             # The published ws.py (PUBLISHED below) differs from this one only in whitespace.
             "rp-whitespace": "printf 'if x:\\n    y = 1\\n    z = 1\\n' > ws.py && git add ws.py && git commit -qm ws && bs agent sync >/dev/null",
             # Ruling F9: a change that was published (the ordinary way: the owner's repository and
             # `up --source`, a commit with another id) is no longer the folder's own work: this folder is
             # reaped, rp-commit (unpublished) is kept.
             "rp-landed": "echo '/* landed */' >> src/main.c && git commit -qam landed && bs agent sync >/dev/null"}
    # What the owner publishes after a folder's script: (path, text, append).
    published = {"rp-whitespace": ("ws.py", "if x:\n    y = 1\nz = 1\n", False),
                 "rp-landed": ("src/main.c", "/* landed */\n", True)}
    fs = {}
    for n, script in scripts.items():
        fs[n] = create(e, "--name", n)
        r = e.sandbox(fs[n], script, check_rc=False)
        if r.returncode != 0:
            raise SystemExit("folder_acceptance: %s: %s %s" % (n, r.stdout[-300:], r.stderr[-300:]))
    st = e.bs("folder", "status", "rp-trash", check_rc=False)
    trash = [t["path"] for t in (json.loads(st.stdout).get("trash") or [])] if st.returncode == 0 else ["status rc=%d" % st.returncode]
    check("s5_trash_excludes_build_dirs", "notes.local" in trash and not any(p.startswith("obj/") for p in trash), str(trash))
    # The ledger charges the upper (the trash not counted) and books the cap.
    upper = os.path.join(store_of(e, "rp-build"), "upper")
    # The verdict is taken on the last observation made while the folder still existed (its upper and its
    # booking both present): with --idle-reap-hours 0.005 the reaper may remove rp-build while this loop
    # waits, and a folder already gone says nothing about its charge (folder-git's report: the mutant
    # ledger_not_charged "failed" here only with du=-1 job=[], after the reap). `observed` counts them.
    got, observed = None, 0
    for _ in range(30):
        e.bs("folder", "status", "rp-build", check_rc=False)  # kicks the pass
        d = e.root("du", "-s", "--block-size=1", upper, check_rc=False)
        du = int(d.stdout.split()[0]) if d.returncode == 0 else -1
        jobs = json.loads(e.bs("status", "-json").stdout).get("space", {}).get("jobs") or []
        job = [j for j in jobs if j["Kind"] == "folder" and j["Key"] == "rp-build" and j.get("Basis") != "folder shadow cap"]
        fst = e.bs("folder", "status", "rp-build", check_rc=False)
        space = (json.loads(fst.stdout).get("space") or {}) if fst.returncode == 0 else {}
        if du < 0 or not job or not space:
            if got is None:
                got = (du, job, space)
            break  # gone (reaped): the last observation while present decides
        got, observed = (du, job, space), observed + 1
        if job[0]["Upper"] == du == space.get("charged") and du > 2 << 20 and job[0]["Booked"] == space.get("booked") == 8388608:
            break
        time.sleep(0.5)
    du, job, space = got
    check("s5_ledger_charged_matches_upper", observed > 0 and job and job[0]["Upper"] == du == space.get("charged") and du > 2 << 20
          and job[0]["Booked"] == space.get("booked") == 8388608, "observed=%d du=%s job=%s space=%s" % ((observed,) + got))
    for n, script in later.items():
        fs[n] = create(e, "--name", n)
        r = e.sandbox(fs[n], script, check_rc=False)
        if r.returncode != 0:
            raise SystemExit("folder_acceptance: %s: %s %s" % (n, r.stdout[-300:], r.stderr[-300:]))
        if n in published:
            e.publish(*published[n], msg=n)
    time.sleep(20)
    t = svc_folder(e, "-op", "tick", "-json", check_rc=False)
    left = ls_views(e)
    reaped = [r.get("folder") for r in audit_lines(e, "folder reaped")]
    kept = {r.get("folder"): r.get("reason", "") for r in audit_lines(e, "folder reaper: idle folder kept")}
    # The daemon's own pass runs beside this tick and stops a folder while it reaps it (measured: the tick
    # above reported rp-skipwt busy, and rp-commit's unit was not active at the check); a kept folder is
    # mounted again when that pass ends, so the checks wait for it.
    for _ in range(120):
        if all(unit_active(e, n) == "active" for n in kept if n in left):
            break
        time.sleep(0.5)
    check("s5_reap_build_outputs_only", "rp-build" not in left and "rp-build" in reaped and unit_active(e, "rp-build") != "active",
          "left=%s reaped=%s tick=%s %s" % (sorted(left), reaped, t.stdout[-400:], t.stderr[-300:]))
    check("s5_reap_keeps_uncommitted", "rp-edit" in left and "uncommitted" in kept.get("rp-edit", "") and unit_active(e, "rp-edit") == "active",
          "kept=%s" % kept)
    check("s5_reap_keeps_ignored_work", "rp-ignored" in left and "notes.local" in kept.get("rp-ignored", ""), "kept=%s" % kept)
    check("s5_reap_keeps_ignored_work_glob", "rp-keepglob" in left and "obj/x.keep" in kept.get("rp-keepglob", ""), "kept=%s" % kept)
    for n, want in (("rp-stash", "stash"), ("rp-skipwt", "skip-worktree"), ("rp-subedit", "submodule sub"),
                    ("rp-commit", "not on the published line"), ("rp-undelivered", "waits for its next request"),
                    ("rp-hooked", "not on the published line"), ("rp-whitespace", "not on the published line")):
        check("s5_reap_keeps_" + n[3:].replace("-", "_"), n in left and want in kept.get(n, "") and wait_unit_active(e, n),
              "kept=%r" % kept.get(n))
    check("s5_reap_landed_work", "rp-landed" not in left and "rp-landed" in reaped and unit_active(e, "rp-landed") != "active",
          "left=%s reaped=%s kept=%r" % (sorted(left), reaped, kept.get("rp-landed")))
    # The shadow holds what it counts: the stash entry's content is in the shadow repository.
    srepo = shadow_repo(e, "rp-stash")
    found = e.as_svc("sh", "-c", "git --git-dir=%s grep -q stashed $(git --git-dir=%s rev-list --all) && echo FOUND" % (srepo, srepo),
                     check_rc=False).stdout
    check("s5_shadow_holds_stash", "FOUND" in found, found[-200:])
    rd = e.sandbox(fs["rp-edit"], "cat untracked.txt", check_rc=False)
    check("s5_reap_kept_folder_usable", rd.stdout.strip() == "x", rd.stdout + rd.stderr[-200:])
    for n in fs:
        e.bs("folder", "release", n, check_rc=False)


PICTURE_WALKER = r'''
import json, os, sys
roots, top = json.loads(sys.argv[1]), sys.argv[2]
mounts = []
for line in open("/proc/self/mountinfo"):
    parts = line.split()
    target, source = parts[4], parts[parts.index("-") + 2]
    for name, path in roots.items():
        for kind, p in (("mount", target), ("mount-from", source)):
            if p == path or p.startswith(path + "/"):
                mounts.append((kind, name + p[len(path):], target))
mounted = {t for _, _, t in mounts}
files = {}
for name, path in roots.items():
    for dirpath, dirnames, filenames in os.walk(path):
        dirnames[:] = [d for d in dirnames if os.path.join(dirpath, d) not in mounted]
        for n in filenames + dirnames:
            full = os.path.join(dirpath, n)
            try:
                files[name + full[len(path):]] = os.lstat(full).st_size
            except FileNotFoundError:
                pass
print(json.dumps({"paths": files, "mounts": sorted({k + ":" + p for k, p, _ in mounts})}))
'''


def picture(e):
    """B6 (slice b6-folder): every path below the service's engine roots and the folder roots, and every mount
    from or onto them, named as tests/lifecycle-table.txt names them: <svc>/{backend,state,view,run,projects} as
    themselves, the control directory /run/<svc> as run-control, the folders' directory (Config.foldersDir,
    /run/<svc>-folders) as run-folders. Taken as root: the stores are the service's, mode 0700."""
    roots = {n: os.path.join(e.svc, n) for n in ("backend", "state", "view", "run", "projects")}
    roots.update({"run-control": RUN, "run-folders": RUN + "-folders"})
    return json.loads(e.root("python3", "-c", PICTURE_WALKER, json.dumps(roots), e.X).stdout)


def b6life(e):
    """B6 (slice b6-folder): a folder's whole life with a picture of the engine after each step, for
    integration_test.py:b6_lifecycle_table: create (mounted), a commit delivered, a land of it, a rechain onto
    the next landing, a shadow and a daemon tick, a restore after a simulated store loss, the release, and a
    second folder reaped idle (run with --idle-reap-hours 0.005). Writes the union of the pictures (each path
    with the first step that saw it) to --picture-out."""
    seen, mounts = {}, {}

    def snap(step):
        p = picture(e)
        for k in p["paths"]:
            seen.setdefault(k, step)
        for m in p["mounts"]:
            mounts.setdefault(m, step)
        print("b6life: picture after %s: %d paths %d mounts" % (step, len(p["paths"]), len(p["mounts"])), flush=True)

    snap("setup")
    # A create killed after its first step: the picture of its journal, which a whole create does not leave.
    # The binary is the kill scenarios', a testhooks build.
    kdir = os.path.join(e.X, "killonce-b6")
    e.root("install", "-d", "-m", "0700", "-o", SVC, kdir)
    e.stop_daemon()
    e.start_daemon(env=("BUILD_SNAPSHOTTER_TEST_KILL_AT=folder-create-journaled", "BUILD_SNAPSHOTTER_TEST_KILL_ONCE=" + kdir))
    r = e.bs("folder", "create", "--project", "p", "--name", "b6k", "--json", check_rc=False)
    snap("create-killed")
    e.stop_daemon()
    e.start_daemon()
    journal = os.path.join(e.svc, "state", "folders", "b6k.create")
    for _ in range(100):
        if e.root("test", "-e", journal, check_rc=False).returncode != 0:
            break
        time.sleep(0.1)
    check("b6life_create_journal_pictured", r.returncode != 0 and seen.get("state/folders/b6k.create") == "create-killed" and
          e.root("test", "-e", journal, check_rc=False).returncode != 0, "rc=%d seen=%s" % (r.returncode, [p for p in seen if "b6k" in p]))
    f = create(e, "--name", "b6a")
    check("b6life_create_mounted", unit_active(e, "b6a") == "active", unit_active(e, "b6a"))
    snap("create")
    # An untracked file stays: it keeps b6a from the idle reaper (it is work) for the whole life.
    r = e.sandbox(f, "echo keep > keep.txt && echo one > b6.txt && git add b6.txt && git commit -qm b6 && bs agent sync >/dev/null "
                     "&& git rev-parse HEAD", check_rc=False)
    check("b6life_commit", r.returncode == 0, r.stdout[-200:] + r.stderr[-300:])
    snap("commit")
    e.land("k1")
    e.publish("b6.txt", "one\n", msg="b6")
    snap("publish")
    r = e.bs("folder", "rechain", "b6a", "--json", check_rc=False)
    check("b6life_rechain", r.returncode == 0, (r.stdout[-300:] + r.stderr[-400:]).replace("\n", " "))
    snap("rechain")
    r = shadow_now(e, "b6a")
    t = svc_folder(e, "-op", "tick", "-json", check_rc=False)
    check("b6life_shadow_tick", r.returncode == 0 and t.returncode == 0, r.stderr[-300:] + t.stderr[-300:])
    snap("shadow")
    store_loss(e, ["b6a"])
    views = wait_restored(e, ["b6a"])
    w = e.sandbox(f, "cat keep.txt b6.txt", check_rc=False)
    check("b6life_restored", bool((views.get("b6a") or {}).get("restored")) and w.stdout.split() == ["keep", "one"],
          "%s %r" % (json.dumps(views.get("b6a"))[:300], w.stdout + w.stderr[-200:]))
    snap("restore")
    g = create(e, "--name", "b6b")
    r = e.bs("folder", "release", "b6a", check_rc=False)
    check("b6life_release", r.returncode == 0 and "b6a" not in ls_views(e), r.stderr[-300:])
    snap("release")
    reaped = []
    for _ in range(90):
        svc_folder(e, "-op", "tick", "-json", check_rc=False)
        reaped = [x.get("folder") for x in audit_lines(e, "folder reaped")]
        if "b6b" in reaped and "b6b" not in ls_views(e):
            break
        time.sleep(1)
    check("b6life_reaped", "b6b" in reaped and "b6b" not in ls_views(e) and g["id"] == "b6b", str(reaped))
    snap("reap")
    final = picture(e)
    # Slice b6-leaks: nothing named by a released or reaped folder's id outlives it (its request list
    # state/folders/<id>.requests, its lock state/locks/folder-<id>, its shadow repository's
    # <id>.git.objects-lock were left before; forgetFolder and removeShadowRepo remove them).
    left = sorted(p for p in final["paths"] if re.search(r"(^|[/.-])b6[abk]([./-]|$)", p))
    check("b6life_nothing_left_of_released_folders", not left, " ".join(left[:20]))
    # down -purge removes the folder-private directory projects/<p> (Config.folderPrivate), and refuses
    # while a folder of the project exists.
    priv = os.path.join(e.svc, "projects", "p")
    c = create(e, "--name", "b6c")
    r = e.as_svc(e.service_bs, "down", "-config", e.config, "-project", "p", "-purge", check_rc=False)
    has = e.root("test", "-d", priv, check_rc=False).returncode == 0
    check("b6life_purge_refused_with_folder", r.returncode != 0 and "b6c" in r.stderr and has,
          "rc=%d priv_kept=%s err=%r" % (r.returncode, has, r.stderr[-300:]))
    snap("purge-refused")
    r2 = e.bs("folder", "release", c["id"], check_rc=False)
    r = e.as_svc(e.service_bs, "down", "-config", e.config, "-project", "p", "-purge", check_rc=False)
    has = e.root("test", "-e", priv, check_rc=False).returncode == 0
    check("b6life_purge_removes_folder_private", r2.returncode == 0 and r.returncode == 0 and not has,
          "release_rc=%d rc=%d priv_left=%s err=%r" % (r2.returncode, r.returncode, has, r.stderr[-300:]))
    snap("purge")
    with open(e.a.picture_out, "w") as out:
        json.dump({"seen": seen, "mounts": mounts, "final": final}, out, indent=1, sort_keys=True)


def purgerace(e):
    """Independent review signed-lists5 point 4: down -purge refused while the project had folder
    records, but a create that had journaled (state/folders/<id>.create) and not yet written its
    record was invisible to the check, so a purge in that window deleted the project under the
    create and the create failed. A testhooks daemon holds the create at folder-create-journaled
    (BUILD_SNAPSHOTTER_TEST_PAUSE); the purge runs there; the create is then released."""
    pdir = os.path.join(e.svc, "pause")
    e.root("install", "-d", "-m", "0700", "-o", SVC, pdir)
    e.stop_daemon()
    e.start_daemon(env=("BUILD_SNAPSHOTTER_TEST_PAUSE=folder-create-journaled:" + pdir,))
    reached = os.path.join(pdir, "folder-create-journaled.reached")
    # The client program: `folder` is workspace's command, and the service program refuses it
    # without a config ("folder is the workspace program's command ..."); every other client
    # call of this harness goes through e.bs (client_bs) for the same reason.
    cmd = ["sudo", "-n", "-u", AGENT, "/usr/bin/env", "-i", "PATH=/usr/bin", "HOME=" + e.home,
           "BUILD_SNAPSHOTTER_CONTROL=%s/control.sock" % RUN, e.client_bs,
           "folder", "create", "--project", "p", "--json", "--name", "race"]
    create = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, cwd="/")
    while e.root("test", "-e", reached, check_rc=False).returncode != 0:
        if create.poll() is not None:
            out, err = create.communicate()
            raise SystemExit("folder_acceptance: purgerace: the create ended before its pause rc=%d: %s %s" % (create.returncode, out, err))
        time.sleep(0.05)
    rec = e.root("test", "-e", os.path.join(e.svc, "state", "folders", "race.json"), check_rc=False).returncode == 0
    jr = e.root("test", "-e", os.path.join(e.svc, "state", "folders", "race.create"), check_rc=False).returncode == 0
    check("purgerace_window", jr and not rec, "journal=%s record=%s" % (jr, rec))
    r = e.as_svc(e.service_bs, "down", "-config", e.config, "-project", "p", "-purge", check_rc=False)
    e.root("touch", os.path.join(pdir, "folder-create-journaled.release"))
    out, err = create.communicate()
    check("purgerace_purge_refused", r.returncode != 0 and "race (being created)" in r.stderr and "nothing was purged" in r.stderr,
          "rc=%d err=%r" % (r.returncode, r.stderr[-400:]))
    check("purgerace_create_finishes", create.returncode == 0, "rc=%d out=%r err=%r" % (create.returncode, out[-300:], err[-800:]))
    if create.returncode == 0:
        r2 = e.bs("folder", "release", "race", check_rc=False)
        r = e.as_svc(e.service_bs, "down", "-config", e.config, "-project", "p", "-purge", check_rc=False)
        check("purgerace_purge_after_release", r2.returncode == 0 and r.returncode == 0,
              "release_rc=%d rc=%d err=%r %r" % (r2.returncode, r.returncode, r2.stderr[-300:], r.stderr[-300:]))


def safepath(a):
    """Ruling F1/F2 (design/one-folder.md, after the independent review of folder-all2): the service-side
    file operations refuse a symlink the client placed, and an opaque directory of the upper keeps the
    lower-identical drop (ruling F2). The three shapes the review's probes ran through the rechain (an
    ignored symlink the new base writes through, the same where the write removes a directory, an opaque
    d/) now run through the Go job: TestRechainSafepathShapes drives runRechainGo on seeded fixtures and
    writes what it measured to $C5_RECHAIN_SHAPES_OUT, the key=value lines tests/folder_safepath_fixture.sh
    printed while it existed. Undelete, the repository clean-up, the submodule links and the overlay
    primitives run as their Go tests. Needs no disposable users."""
    # The Go tests run in the source tree under test: FOLDER_SRC when a mutant
    # runner names one (the tree whose bs --tree holds), else this harness's own
    # root. Building them from here would make every mutant of the Go source
    # invisible to these checks.
    here = os.environ.get("FOLDER_SRC") or os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    shapes = tempfile.mkstemp(prefix="rechain-shapes-")[1]
    env = dict(os.environ, GO111MODULE="on", C5_RECHAIN_SHAPES_OUT=shapes)
    p = subprocess.run(["go", "test", "-count=1", "-run", "^TestRechainSafepathShapes", "-v", "./internal/engine"],
                       cwd=here, env=env, capture_output=True, text=True)
    vals = {}
    try:
        with open(shapes) as f:
            for line in f:
                k, _, v = line.rstrip("\n").partition("=")
                vals[k] = v
    except FileNotFoundError:
        pass
    try:
        os.unlink(shapes)
    except FileNotFoundError:
        pass
    fails = [l.strip() for l in p.stdout.splitlines() if l.startswith("--- FAIL") or "_test.go:" in l]
    def v(key):
        return vals.get(key, "")
    check("safepath_rechain_escape_refused", v("escape_rc") == "2" and "refused" in v("escape_stderr") and "/upper/gen:" in v("escape_stderr")
          and v("escape_outside").strip() == "f:./victim.txt ENGINE", "rc=%s outside=%r stderr=%r %s" % (
              v("escape_rc"), v("escape_outside"), v("escape_stderr")[-300:], " | ".join(fails)[:200]))
    # Refused before the plan exists: the job rolls back and the folder stays usable.
    check("safepath_rechain_escape_refused_before_plan", v("escape_plan_exists") == "no", "plan_exists=%s" % v("escape_plan_exists"))
    check("safepath_rechain_rmtree_refused", v("rmtree_rc") == "2" and "refused" in v("rmtree_stderr") and "/upper/gen:" in v("rmtree_stderr")
          and v("rmtree_outside").strip() == "d:./precious f:./precious/state.json ENGINE", "rc=%s outside=%r stderr=%r" % (
              v("rmtree_rc"), v("rmtree_outside"), v("rmtree_stderr")[-300:]))
    check("safepath_rechain_opaque_kept", v("opaque_rc") == "0" and "d/keep.c" not in v("opaque_dropped").split()
          and v("opaque_shows_d").split() == ["keep.c", "new.c"], "rc=%s dropped=%r shows_d=%r" % (
              v("opaque_rc"), v("opaque_dropped"), v("opaque_shows_d")))
    for check_name, tests in (("safepath_undelete_refused", "TestUndelete"), ("safepath_repo_sanitize_refused", "TestSanitize"),
                              ("safepath_submodule_links_refused", "TestLinkSubmodules")):
        p = subprocess.run(["go", "test", "-count=1", "-run", "^" + tests, "-v", "./internal/engine"], cwd=here, capture_output=True, text=True,
                           env=dict(os.environ, GO111MODULE="on"))
        fails = [l.strip() for l in p.stdout.splitlines() if l.startswith("--- FAIL") or "_test.go:" in l]
        check(check_name, p.returncode == 0 and "--- PASS" in p.stdout, "rc=%d %s" % (p.returncode, " | ".join(fails)[:400] or p.stderr[-300:]))


def overlay_work(e):
    """The directory of the tars and project files. They are read by the service, so they are made in a
    directory it can read (the agent's home is not), and up runs as the service user with -config: the
    descriptor form of the request, which the user program's `up` (cmd/workspace) does not carry yet."""
    work = os.path.join(e.X, "ov-work")
    e.root("install", "-d", "-m", "0755", "-o", SVC, "-g", SVC, work)
    return work


def overlay_send(e, tag, source, env=(), name="ov", extra=""):
    """Tar the tree SOURCE and send it: the project file on 3, the tar on 4, both declared. The
    descriptors are opened by the service user's own shell (sudo closes inherited ones), so the
    numbers the flags carry are 3 and 4. ENV, when given, is the operator's own environment
    (the kill hooks of the test build). EXTRA: more lines of the project file."""
    work = overlay_work(e)
    tar, spec = os.path.join(work, tag + ".tar"), os.path.join(work, tag + ".yml")
    e.root("tar", "-c", "-f", tar, "-C", source, ".")
    e.root("chown", "%s:%s" % (SVC, SVC), tar)
    size = e.as_svc("stat", "-c", "%s", tar).stdout.strip()
    sha = e.as_svc("sha256sum", tar).stdout.split()[0]
    e.as_svc("sh", "-c", 'cat > "$1"', "sh", spec,
             inp="version: 1\nproject: %s\npath: %s/%s\n%s" % (name, e.bp, name, extra))
    return e.as_svc("env", *env, "sh", "-c",
                    'exec 3<"$1" 4<"$2"; exec "$3" up -config "$4" -file-fd 3 '
                    '-kind overlay -tar-fd 4 -tar-bytes "$5" -tar-sha256 "$6"',
                    "sh", spec, tar, e.service_bs, e.config, size, sha, check_rc=False)


def small_disk(e, path):
    """Put a 1 MiB filesystem at PATH, a directory of the service's, with what PATH holds; the caller unmounts it."""
    disk = os.path.join(e.X, "small-disk")
    e.root("install", "-d", "-m", "0700", "-o", SVC, disk)
    e.root("mount", "-t", "tmpfs", "-o", "size=1m", "tmpfs", disk)
    e.root("cp", "-a", path + "/.", disk)
    e.root("mount", "--bind", disk, path)
    e.root("umount", disk)


def overlay_durability(e):
    """O4 (task #116): the upper of an overlay folder survives. The folder pass snapshots it through the
    fork's daemon when it changed; a store loss brings the folder back on its pinned version with the
    last snapshot's upper, also when the restore is killed at each of its points. A disk without room keeps
    the previous snapshot and says so. The snapshot goes with the folder (ruling R24): at release, also when
    it is killed at each of its points, and at reap. The reaper removes an idle folder without work and
    keeps one with work. Needs a testhooks build."""
    src = e.home + "/od-src"
    e.as_agent("sh", "-c", 'mkdir -p "$1/d" && echo a0 > "$1/a.txt" && echo b0 > "$1/b.txt" && echo dx > "$1/d/x.txt"', "sh", src)
    r = overlay_send(e, "od", src, name="od", extra="folder:\n  idle_reap_hours: 0.003\n")
    check("overlaydur_base", r.returncode == 0, "rc=%d err=%r" % (r.returncode, r.stderr[-500:]))

    def tick(fid, env=()):
        for _ in range(100):
            r = e.as_svc("env", *env, e.service_bs, "folder", "-config", e.config, "-op", "tick", "-id", fid, "-json", check_rc=False)
            try:
                entry = (json.loads(r.stdout.splitlines()[0]).get("folders") or [{}])[0]
            except (ValueError, IndexError):
                entry = {}
            if "busy" not in entry:
                break
            time.sleep(0.1)  # the daemon's own pass has the folder
        return r, entry

    def view(fid):
        out = json.loads(e.bs("folder", "ls", "--json").stdout).get("folders") or []
        return next((f for f in out if f["id"] == fid), None)

    def new(fid):
        r = e.bs("folder", "create", "--project", "od", "--name", fid, "--json", check_rc=False)
        if r.returncode != 0:
            raise SystemExit("folder_acceptance: overlay folder %s: rc=%d %s" % (fid, r.returncode, r.stderr[-1500:]))
        return json.loads(r.stdout)

    def lose(fid):
        """The folder's store gone, as after a loss of the store: its mount still up, serving nothing."""
        e.root("rm", "-rf", os.path.join(e.svc, "backend", "folders", fid))

    show = ('cd "$1" && cat new.txt a.txt d/n.txt; test ! -e b.txt && echo b-deleted; stat -c "%a %s" sp; readlink ln; '
            'getfattr --only-values -n user.k a.txt 2>/dev/null; echo; ls -1')
    f = new("od1")
    mnt = f["mount"]
    w = e.as_agent("sh", "-c", 'cd "$1" && echo n1 > new.txt && echo a1 > a.txt && rm b.txt && echo dn > d/n.txt && '
                   'truncate -s 5000000 sp && chmod 750 sp && ln -s nowhere ln && '
                   'python3 -c "import os; os.setxattr(\'a.txt\', \'user.k\', b\'val\')"', "sh", mnt, check_rc=False)
    want = e.as_agent("sh", "-c", show, "sh", mnt).stdout
    r1, t1 = tick("od1")
    r2, t2 = tick("od1")
    snap = t1.get("snapshot", "")
    check("overlaydur_tick_snapshots_once", w.returncode == 0 and snap and t2.get("snapshot") == snap and
          e.as_svc("test", "-d", snap, check_rc=False).returncode == 0,
          "write=%r first=%r second=%r err=%r" % (w.stderr[-200:], t1, t2, (r1.stderr + r2.stderr)[-700:]))
    e.as_agent("sh", "-c", 'echo n2 >> "$1/new.txt"', "sh", mnt)
    r3, t3 = tick("od1")
    want = e.as_agent("sh", "-c", show, "sh", mnt).stdout
    check("overlaydur_change_takes_another", t3.get("snapshot") not in ("", None, snap) and "n2" in want and
          e.as_svc("sh", "-c", 'ls "$(dirname "$1")"', "sh", t3.get("snapshot", "/none")).stdout.split() ==
          [os.path.basename(t3.get("snapshot", ""))],
          "entry=%r err=%r" % (t3, r3.stderr[-500:]))

    # A store into a shared mapping that is still open, in a tree whose root only its owner may enter.
    mapper = subprocess.Popen(["sudo", "-n", "-u", AGENT, "python3", "-c",
                               "import mmap,sys\nf=open(sys.argv[1],'w+b'); f.truncate(4096); m=mmap.mmap(f.fileno(),4096)\n"
                               "m[0:2]=b'aa'; m.flush(); m[0:2]=b'bb'; print('stored',flush=True); sys.stdin.read()", mnt + "/map"],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, cwd="/")
    mapper.stdout.readline()
    _, t = tick("od1")
    got = e.root("head", "-c", "2", t.get("snapshot", "/none") + "/map", check_rc=False).stdout
    mode = e.as_agent("stat", "-c", "%a", mnt).stdout.strip()
    flushed = ((view("od1") or {}).get("snapshot") or {}).get("mapped_flushed")
    mapper.stdin.close()
    mapper.wait()
    check("overlaydur_mapped_store_is_in", got == "bb" and flushed is True and mode == "700", "got=%r flushed=%r root_mode=%s entry=%r" % (got, flushed, mode, t))
    e.as_agent("rm", mnt + "/map")

    # The ledger books the snapshot beside the upper.
    jobs = []
    for _ in range(100):
        e.bs("folder", "status", "od1", check_rc=False)  # kicks the pass
        jobs = [j for j in json.loads(e.bs("status", "-json").stdout).get("space", {}).get("jobs") or []
                if j["Kind"] == "folder" and j["Key"] == "od1" and j["Basis"] == "folder shadow cap"]
        if jobs and jobs[0]["Upper"] > 0:
            break
        time.sleep(0.1)
    check("overlaydur_ledger_books_the_snapshot", len(jobs) == 1 and jobs[0]["Upper"] > 0 and jobs[0]["Reserve"] == f["caps"]["max_upper_bytes"],
          "jobs=%s caps=%s" % (jobs, f.get("caps")))

    # A loss of the folder's store, the restore whole and killed at each point.
    points = [l.split("\t")[1] for l in sh([e.service_bs, "journal-points"]).stdout.splitlines() if l.startswith("folder-restore\t")]
    once = os.path.join(e.X, "od-once")
    e.root("install", "-d", "-m", "0700", "-o", SVC, once)
    for point in [None] + points:
        e.as_agent("sh", "-c", 'echo unsaved > "$1/late.txt"', "sh", mnt)
        lose("od1")
        killed = True
        if point:
            tick("od1", env=("BUILD_SNAPSHOTTER_TEST_KILL_AT=" + point, "BUILD_SNAPSHOTTER_TEST_KILL_ONCE=" + once))
            killed = e.root("test", "-e", os.path.join(once, point + ".killed"), check_rc=False).returncode == 0
        r, t = tick("od1")
        got = e.as_agent("sh", "-c", show, "sh", mnt, check_rc=False).stdout
        v = view("od1") or {}
        views = [l.split("\t")[0] for l in e.bs("list").stdout.splitlines() if l.startswith("folder-od1-")]
        journal = e.root("test", "-e", os.path.join(e.svc, "state", "folders", "od1.restore"), check_rc=False).returncode == 0
        check("overlaydur_restore_" + (point or "whole"), killed and got == want and t.get("action") == "restored" and
              (v.get("restored") or {}).get("lost") and (v.get("restored") or {}).get("shadow") and v.get("generation") == "od.1.dir-1" and not v.get("lost") and
              v.get("state") == "active" and len(views) == 1 and not journal,
              "killed=%s rc=%d entry=%r views=%s journal=%s state=%s want=%r got=%r err=%r" % (
                  killed, r.returncode, t, views, journal, v.get("state"), want, got, r.stderr[-900:]))
        tick("od1")  # the restored upper is snapshotted again

    # The whole store: the base's version comes back from its tar, the folder from its snapshot.
    e.stop_daemon()
    e.root("rm", "-rf", os.path.join(e.svc, "backend"))
    e.start_daemon()
    v = {}
    for _ in range(300):
        v = view("od1") or {}
        if v.get("state") == "active" and e.as_agent("sh", "-c", show, "sh", mnt, check_rc=False).stdout == want:
            break
        time.sleep(0.2)
    got = e.as_agent("sh", "-c", show, "sh", mnt, check_rc=False).stdout
    check("overlaydur_store_loss", got == want and v.get("restored") and not v.get("lost"),
          "state=%s restored=%r lost=%r want=%r got=%r" % (v.get("state"), v.get("restored"), v.get("lost"), want, got))

    # A loss without a snapshot (none taken yet, or gone too): lost, and said so, by this pass or the daemon's.
    new("od2")
    lose("od2")
    e.root("rm", "-rf", e.svc + "/shadow/od/snapshots/od2", e.svc + "/projects/od/snapshots/od2")
    r, t = tick("od2")
    v = view("od2") or {}
    check("overlaydur_no_snapshot_is_lost", (t.get("action") == "lost" or "lost" in t) and "snapshot" in ((v.get("lost") or {}).get("reason") or ""),
          "entry=%r err=%r" % (t, r.stderr[-500:]))
    r = e.bs("folder", "release", "od2", check_rc=False)
    check("overlaydur_lost_folder_releases", r.returncode == 0 and view("od2") is None, r.stderr[-400:])

    # A restore whose job is killed, with the snapshot gone by then: lost, not for ever busy with that restore.
    f6 = new("od6")
    e.as_agent("sh", "-c", 'echo w > "$1/w"', "sh", f6["mount"])
    _, t = tick("od6")
    hooks, gate = os.path.join(e.svc, "test-hooks"), os.path.join(e.svc, "od-gate")
    e.as_svc("sh", "-c", 'mkdir -p "$1" && : > "$2" && printf "%s restore\\n" "$2" > "$1/JOB_GATE"', "sh", hooks, gate)
    holder = subprocess.Popen(["sudo", "-n", "-u", SVC, "flock", "-x", gate, "sh", "-c", "echo held; read x"],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, cwd="/")
    holder.stdout.readline()
    lose("od6")
    first = subprocess.Popen(["sudo", "-n", "-u", SVC, "/usr/bin/env", "-i", "PATH=/usr/bin", "XDG_RUNTIME_DIR=" + e.xdg,
                              "DBUS_SESSION_BUS_ADDRESS=unix:path=%s/bus" % e.xdg, e.service_bs, "folder", "-config", e.config,
                              "-op", "tick", "-id", "od6"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, cwd="/")
    unit, pending = "", ""
    for _ in range(200):  # the job of this pass or of the daemon's
        units = e.as_svc("systemctl", "--user", "list-units", "--plain", "--no-legend", "--state=active", SVC + "-folder-job@od6.*").stdout.split()
        pending = (json.loads(e.root("cat", os.path.join(e.svc, "state", "folders", "od6.json")).stdout).get("pending") or {}).get("op", "")
        if units and pending == "restore":
            unit = units[0]
            break
        time.sleep(0.05)
    e.root("rm", "-rf", os.path.dirname(t.get("snapshot", "/none/none/none")))
    e.as_svc("systemctl", "--user", "kill", "-s", "KILL", unit or "none", check_rc=False)
    first.wait()
    holder.stdin.close()
    holder.wait()
    e.as_svc("rm", "-f", hooks + "/JOB_GATE", gate)
    _, t1 = tick("od6")
    _, t2 = tick("od6")
    rec = json.loads(e.root("cat", os.path.join(e.svc, "state", "folders", "od6.json")).stdout)
    r = e.bs("folder", "release", "od6", check_rc=False)
    check("overlaydur_killed_restore_job_then_lost", unit != "" and "cannot be read" in str(t2.get("lost")) and "busy" not in t2 and
          "pending" not in rec and r.returncode == 0 and view("od6") is None,
          "unit=%r pending_then=%r first=%r second=%r pending_now=%r release=%d" % (unit, pending, t1, t2, rec.get("pending"), r.returncode))

    def snapshots(fid):
        return e.root("sh", "-c", 'ls -d "$1"/shadow/od/snapshots/"$2" "$1"/projects/od/snapshots/"$2" 2>/dev/null; true', "sh", e.svc, fid).stdout.split()

    def left_of(fid):
        """What a removed folder must not leave: files, view, unit, pin of its version, ledger bookings."""
        state = os.path.join(e.svc, "state", "folders", fid)
        paths = [state + x for x in (".json", ".create", ".remove", ".restore")] + [
            os.path.join(e.svc, "backend", "folders", fid), "%s-folders/%s" % (RUN, fid)]
        out = [p for p in paths if e.root("test", "-e", p, check_rc=False).returncode == 0] + snapshots(fid)
        out += [l.split("\t")[0] for l in e.bs("list").stdout.splitlines() if l.startswith("folder-%s-" % fid)]
        if unit_active(e, fid) == "active":
            out.append("unit")
        jobs = []
        for _ in range(100):
            e.bs("folder", "status", "od9", check_rc=False)  # kicks the pass
            jobs = [j for j in json.loads(e.bs("status", "-json").stdout).get("space", {}).get("jobs") or [] if j["Key"] == fid]
            if not jobs:
                break
            time.sleep(0.1)
        return out + ["booking " + j["Basis"] for j in jobs]

    # The release, with a writer that does not stop and a directory nobody may enter: the folder goes whole.
    # Status of od9 kicks the daemon's pass; its work keeps the reaper from it.
    e.as_agent("sh", "-c", 'echo work > "$1/w"', "sh", new("od9")["mount"])
    e.as_agent("sh", "-c", 'mkdir "$1/shut" && echo in > "$1/shut/in" && chmod 0 "$1/shut"', "sh", mnt)
    tick("od1")
    had = snapshots("od1")
    stop = e.home + "/od-stop"
    writer = subprocess.Popen(["sudo", "-n", "-u", AGENT, "sh", "-c", 'until test -e "$2"; do echo x >> "$1/w.txt"; done',
                               "sh", mnt, stop], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, cwd="/")
    time.sleep(0.3)
    r = e.bs("folder", "release", "od1", check_rc=False)
    e.as_agent("touch", stop)
    writer.wait()
    check("overlaydur_release_deletes_all", r.returncode == 0 and len(had) == 1 and view("od1") is None and left_of("od1") == [],
          "rc=%d had=%s left=%s err=%r" % (r.returncode, had, left_of("od1"), r.stderr[-700:]))

    # A release killed at each of its points is finished by the recovery pass.
    points = [l.split("\t")[1] for l in sh([e.service_bs, "journal-points"]).stdout.splitlines() if l.startswith("folder-remove\t")]
    check("overlaydur_remove_points", len(points) == 4, str(points))
    for n, point in enumerate(points):
        fid = "odk%d" % n
        e.as_agent("sh", "-c", 'echo k > "$1/k.txt"', "sh", new(fid)["mount"])
        tick(fid)
        for _ in range(100):  # both bookings are there to be freed
            e.bs("folder", "status", "od9", check_rc=False)
            booked = [j["Basis"] for j in json.loads(e.bs("status", "-json").stdout).get("space", {}).get("jobs") or [] if j["Key"] == fid]
            if len(booked) == 2:
                break
            time.sleep(0.1)
        had = snapshots(fid)
        r = e.as_svc("env", "BUILD_SNAPSHOTTER_TEST_KILL_AT=" + point, "BUILD_SNAPSHOTTER_TEST_KILL_ONCE=" + once,
                     e.service_bs, "folder", "-config", e.config, "-op", "release", "-id", fid, check_rc=False)
        killed = e.root("test", "-e", os.path.join(once, point + ".killed"), check_rc=False).returncode == 0
        r2 = e.as_svc(e.service_bs, "folder", "-config", e.config, "-op", "recover", check_rc=False)
        for _ in range(100):  # the daemon's own recovery may have the folder
            if e.root("test", "-e", os.path.join(e.svc, "state", "folders", fid + ".remove"), check_rc=False).returncode != 0:
                break
            time.sleep(0.1)
        left = left_of(fid)
        check("overlaydur_remove_" + point, killed and r.returncode != 0 and len(had) == 1 and len(booked) == 2 and left == [],
              "killed=%s rc=%d recover=%d had=%s booked=%s left=%s err=%r" % (killed, r.returncode, r2.returncode, had, booked, left, r2.stderr[-500:]))

    # A disk without room: the previous snapshot stays, the failure is reported, the release still works.
    f5 = new("od5")
    e.as_agent("sh", "-c", 'echo small > "$1/s.txt"', "sh", f5["mount"])
    before = e.bs("folder", "ls", check_rc=False).stdout
    _, t = tick("od5")
    parent = os.path.dirname(os.path.dirname(t["snapshot"]))
    old = view("od5")["snapshot"]["dir"]
    small_disk(e, parent)
    try:
        e.as_agent("sh", "-c", 'head -c 3000000 /dev/zero > "$1/big"', "sh", f5["mount"])
        r, t = tick("od5")
        v = view("od5")
        text = e.bs("folder", "ls", check_rc=False).stdout
        check("overlaydur_no_room_keeps_the_previous", r.returncode == 0 and "free (min_free_bytes" in t.get("snapshot_error", "") and
              v["snapshot"]["dir"] == old == t.get("snapshot") and "free (min_free_bytes" in v["snapshot_error"]["reason"] and
              e.root("cat", old + "/s.txt").stdout == "small\n",
              "entry=%r view=%r err=%r" % (t, (v["snapshot"], v["snapshot_error"]), r.stderr[-400:]))
        check("overlaydur_ls_text", "\tsnapshot\tno snapshot yet\n" in before and "\tsnapshot\t" + v["snapshot"]["taken"] in text and
              "\tsnapshot failed\t" in text, "before=%r after=%r" % (before[-400:], text[-900:]))
        e.as_agent("rm", f5["mount"] + "/big")
        r, t = tick("od5")
        v = view("od5")
        check("overlaydur_room_again", "snapshot_error" not in t and v["snapshot_error"] is None and v["snapshot"]["dir"] != old,
              "entry=%r view=%r" % (t, (v["snapshot"], v["snapshot_error"])))
        e.as_agent("sh", "-c", 'head -c 3000000 /dev/zero > "$1/big"', "sh", f5["mount"])
        tick("od5")
        e.root("sh", "-c", 'head -c 2000000 /dev/zero > "$1/filler" 2>/dev/null; true', "sh", parent)
        r = e.bs("folder", "release", "od5", check_rc=False)
        check("overlaydur_release_on_a_full_disk", r.returncode == 0 and left_of("od5") == [],
              "rc=%d left=%s err=%r" % (r.returncode, left_of("od5"), r.stderr[-500:]))
    finally:
        e.root("umount", parent, check_rc=False)
        e.root("rm", "-rf", os.path.join(parent, "od5"), check_rc=False)

    # The reaper: an idle folder without work goes with its snapshot, one with work stays mounted.
    f3 = new("od3")
    f4 = new("od4")
    e.as_agent("sh", "-c", 'echo t > "$1/d/t" && rm "$1/d/t"', "sh", f3["mount"])  # leaves d in the upper: no work
    e.as_agent("sh", "-c", 'rm "$1/a.txt"', "sh", f4["mount"])
    changes = [(view(x) or {}).get("changes") for x in ("od3", "od4")]
    time.sleep(12)  # idle_reap_hours: 0.003 is 10.8 s
    since = e.as_svc("systemctl", "--user", "show", "-P", "MainPID", SVC + "-folder@od4.service", check_rc=False).stdout.strip()
    r3, t3 = tick("od3")
    r4, t4 = tick("od4")
    now = e.as_svc("systemctl", "--user", "show", "-P", "MainPID", SVC + "-folder@od4.service", check_rc=False).stdout.strip()
    check("overlaydur_reaper", changes == [{"clean": True}, {"clean": False, "paths": ["a.txt (deleted)"]}] and
          view("od3") is None and left_of("od3") == [] and "a.txt (deleted)" in str(t4.get("reap")) and
          (view("od4") or {}).get("state") == "active" and since == now != "0",
          "changes=%r empty=%r work=%r pids=%s/%s err=%r" % (changes, t3, t4, since, now, (r3.stderr + r4.stderr)[-700:]))

    # Nothing of the folders stands in the way of the base's purge.
    for fid in ("od4", "od9"):
        e.bs("folder", "release", fid, check_rc=False)
    d = e.as_svc(e.service_bs, "down", "-config", e.config, "-project", "od", "-purge", check_rc=False)
    left = e.root("sh", "-c", 'ls -d "$1"/shadow/od "$1"/projects/od 2>/dev/null; true', "sh", e.svc).stdout.split()
    check("overlaydur_purge", d.returncode == 0 and left == [], "purge=%d left=%s err=%r" % (d.returncode, left, d.stderr[-700:]))


def overlay(e):
    """An overlay base from any directory (OVERLAY-DESIGN O3), through the control socket.

    What is checked is the content, not the bookkeeping: every version holds exactly the tree its tar
    carried - a file the next tar drops is gone from the next version, a directory it replaces with a
    file is a file - which is why a version is seeded as a snapshot of its own and not as a layer over
    the one before it. A sweep keeps the versions the base's Roots name (the current one, plus any a
    folder was created on) and collects the rest; a store loss restores the referenced versions from
    their tars. The folder half: a folder on version 1 pins it, keeps its bytes across the import of
    version 2 and across a store loss, and the sweep protects the pinned version until the folder is
    released, when the versions it held become collectable. The folder's own upper is
    overlay_durability's.
    """
    src = e.home + "/ov-src"
    e.as_agent("sh", "-c", 'mkdir -p "$1/d" && printf "a0\n" > "$1/a.txt" && printf "b0\n" > "$1/b.txt" '
               '&& printf "dx\n" > "$1/d/x.txt"', "sh", src)

    work = overlay_work(e)

    def send(tag, source=None, env=(), name="ov"):
        return overlay_send(e, tag, source or src, env=env, name=name)

    def versions(name="ov"):
        r = e.as_svc("cat", e.svc + "/projects/" + name + ".overlay/versions.json", check_rc=False)
        try:
            return [v["key"] for v in json.loads(r.stdout)["versions"]]
        except (ValueError, KeyError):
            return []

    def snapshots():
        return {line.split()[0] for line in e.bs("list").stdout.splitlines() if line.strip()}

    # The manifest of a tree: the type and path of every member, and the sha256 of every file, the
    # same lines whether they are made on the host or inside a sandbox seeded from a generation.
    manifest_script = ('cd "$1" && { find . -mindepth 1 -type d -print | LC_ALL=C sort | sed "s|^|d |"; '
                       'find . -mindepth 1 ! -type d -print | LC_ALL=C sort | sed "s|^|f |"; '
                       'find . -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum; }')

    def host_manifest(source):
        # Root reads both sides: the input tree is the agent's (0700) and the
        # extracted snapshot keeps the tar's modes (0700 for the tree root).
        return e.root("sh", "-c", manifest_script, "sh", source, check_rc=False).stdout

    def version_manifest(key):
        """The stored tree of a committed version: `archive` writes the snapshot as a tar and the tar
        is read on the host. Nothing is mounted and nothing is started, so these are the snapshot's
        own lines, not a view's."""
        tar = os.path.join(work, key + ".archive.tar")
        e.root("rm", "-f", tar)
        r = e.as_svc(e.service_bs, "archive", "-config", e.config, "-o", tar, key, check_rc=False)
        if r.returncode != 0:
            return "archive failed: rc=%d %r %r" % (r.returncode, r.stdout[-300:], r.stderr[-500:])
        xtmp = os.path.join(work, key + ".x")
        e.root("rm", "-rf", xtmp)
        # The manifest is read as the agent: the extraction root must be enterable by it.
        e.root("install", "-d", "-m", "0755", xtmp)
        x = e.root("tar", "-x", "-f", tar, "-C", xtmp, check_rc=False)
        if x.returncode != 0:
            return "extract failed: rc=%d %r %r" % (x.returncode, x.stdout[-300:], x.stderr[-500:])
        return host_manifest(xtmp)

    r = send("v1")
    check("overlay_create_version_1",
          r.returncode == 0 and "is up (version 1" in r.stdout and versions() == ["ov.1.dir-1"],
          "rc=%d out=%r err=%r versions=%s" % (r.returncode, r.stdout[-400:], r.stderr[-800:], versions()))
    check("overlay_create_committed", "ov.1.dir-1" in snapshots(), sorted(snapshots()))
    want1 = host_manifest(src)
    got1 = version_manifest("ov.1.dir-1")
    check("overlay_version_1_matches_its_input",
          "d ./d" in want1 and want1.strip() and want1 == got1,
          "host=%r version=%r" % (want1[-600:], got1[-900:]))

    def view_manifest(path):
        """The tree a folder shows, read as its owner (the FUSE view is the agent's mount; root is
        not admitted to it). The lines are the same ones the host and a snapshot's tar give."""
        return e.as_agent("sh", "-c", manifest_script, "sh", path, check_rc=False).stdout

    # A folder on version 1 pins it: its record names the version and its view is that version's
    # tree. What is checked below is the BASE's recovery and the version's protection; the folder's
    # upper is overlay_durability's.
    created = e.bs("folder", "create", "--project", "ov", "--json", check_rc=False)
    try:
        pin = json.loads(created.stdout)
    except ValueError:
        pin = {}
    fid = pin.get("id", "")
    check("overlay_folder_created_on_version_1",
          created.returncode == 0 and fid != "" and pin.get("generation") == "ov.1.dir-1" and pin.get("mount"),
          "rc=%d seen=%r out=%r err=%r" % (created.returncode,
                                           {k: pin.get(k) for k in ("id", "generation", "mount", "state", "kind")},
                                           created.stdout[:300], created.stderr[-700:]))
    check("overlay_folder_view_is_version_1",
          pin.get("mount") and view_manifest(pin["mount"]) == want1,
          "want=%r got=%r" % (want1[-600:], view_manifest(pin.get("mount", "/nonexistent"))[-800:]))

    # The same tree again: up to date, no second version.
    r = send("v1-again")
    check("overlay_same_tar_is_noop",
          r.returncode == 0 and "up to date" in r.stdout and versions() == ["ov.1.dir-1"],
          "rc=%d out=%r versions=%s" % (r.returncode, r.stdout[-300:], versions()))

    # A changed tree: b.txt changes, a.txt is gone, the directory d/ is a regular file d. A version
    # laid over the one before it keeps a.txt through its lower and still sees d/ as a directory.
    e.as_agent("sh", "-c", 'printf "b1\\n" > "$1/b.txt" && rm "$1/a.txt" && rm -rf "$1/d" && printf "d-as-file\\n" > "$1/d"',
               "sh", src)
    want2 = host_manifest(src)
    r = send("v2")
    got2 = version_manifest("ov.1.dir-2")
    check("overlay_update_version_2",
          r.returncode == 0 and "is up (version 2" in r.stdout and versions() == ["ov.1.dir-1", "ov.1.dir-2"]
          and {"ov.1.dir-1", "ov.1.dir-2"} <= snapshots(),
          "rc=%d out=%r err=%r versions=%s snaps=%s" % (r.returncode, r.stdout[-300:], r.stderr[-700:],
                                                         versions(), sorted(snapshots())))
    check("overlay_version_2_matches_its_input_including_removal_and_dir_to_file",
          "f ./d\n" in got2 and "d ./d\n" not in got2 and "./a.txt" not in got2 and want2 == got2,
          "want=%r got=%r" % (want2[-600:], got2[-900:]))

    # Version 1 keeps its bytes across version 2's import, because the folder pins it: the import
    # does not touch the snapshot, and the folder's record still names it.
    folders_now = e.bs("folder", "ls", "--json", check_rc=False)
    try:
        f1 = next((f for f in (json.loads(folders_now.stdout).get("folders") or []) if f.get("id") == fid), {})
    except (ValueError, KeyError):
        f1 = {}
    check("overlay_folder_keeps_version_1_across_v2_import",
          f1.get("generation") == "ov.1.dir-1" and f1.get("mount") and view_manifest(f1["mount"]) == want1,
          "folder=%r want=%r got=%r" % ({k: f1.get(k) for k in ("id", "generation", "mount", "state")},
                                         want1[-500:], view_manifest(f1.get("mount", "/nonexistent"))[-700:]))

    # The sweep protects the pinned version and the current one: nothing is eligible.
    plan = e.as_svc(e.service_bs, "sweep", "-config", e.config, check_rc=False)
    check("overlay_sweep_protects_the_pinned_version",
          plan.returncode == 0 and "eligible=0" in plan.stdout and "kept=4" in plan.stdout,
          "rc=%d out=%r err=%r" % (plan.returncode, plan.stdout[-400:], plan.stderr[-600:]))
    sw = e.as_svc(e.service_bs, "sweep", "-config", e.config, "-apply", check_rc=False)
    kept = snapshots()
    check("overlay_sweep_keeps_pinned_and_current",
          sw.returncode == 0 and {"ov.1.dir-1", "ov.1.dir-2"} <= kept,
          "rc=%d kept=%s err=%r" % (sw.returncode, sorted(kept), sw.stderr[-400:]))

    # Store loss: the store gone the way a tmpfs reboot leaves it, the daemon back, and both
    # referenced versions back from their own tars - the current one and the one the folder pins.
    e.stop_daemon()
    e.root("rm", "-rf", os.path.join(e.svc, "backend"))
    e.start_daemon()
    back = set()
    for _ in range(300):
        e.as_svc(e.service_bs, "generation", "-config", e.config, "-project", "ov", check_rc=False)
        back = snapshots()
        if {"ov.1.dir-1", "ov.1.dir-2"} <= back:
            break
        time.sleep(0.2)
    check("overlay_store_loss_restores_pinned_and_current", {"ov.1.dir-1", "ov.1.dir-2"} <= back,
          "after=%s" % sorted(back))
    check("overlay_pinned_version_content_after_loss",
          version_manifest("ov.1.dir-1") == want1,
          "want=%r got=%r" % (want1[-600:], version_manifest("ov.1.dir-1")[-900:]))
    restored2 = version_manifest("ov.1.dir-2")
    check("overlay_current_version_content_after_loss", restored2 == want2,
          "want=%r got=%r" % (want2[-600:], restored2[-900:]))
    archive_dir = os.path.join(e.svc, "projects", "ov.overlay")
    retained = e.as_svc("ls", "-1", archive_dir).stdout.splitlines()
    check("overlay_sweep_retains_pinned_archive_before_release",
          {"1.tar", "1.seeded", "2.tar", "2.seeded"} <= set(retained),
          "archive files=%s" % sorted(retained))
    folders_now = e.bs("folder", "ls", "--json", check_rc=False)
    try:
        f1 = next((f for f in (json.loads(folders_now.stdout).get("folders") or []) if f.get("id") == fid), {})
    except (ValueError, KeyError):
        f1 = {}
    check("overlay_folder_record_keeps_its_pin",
          f1.get("generation") == "ov.1.dir-1",
          "folder=%r" % ({k: f1.get(k) for k in ("id", "generation", "state")},))

    # The restored versions are usable: a new tar seeds version 3 - and version 3 holds its own
    # input, not version 2 plus a change.
    e.as_agent("sh", "-c", 'printf "a3\\n" > "$1/a.txt" && rm "$1/d"', "sh", src)
    want3 = host_manifest(src)
    r = send("v3")
    check("overlay_reseeded_version_is_usable",
          r.returncode == 0 and "is up (version 3" in r.stdout and versions()[-1:] == ["ov.1.dir-3"]
          and want3 == version_manifest("ov.1.dir-3"),
          "rc=%d out=%r err=%r" % (r.returncode, r.stdout[-300:], r.stderr[-700:]))

    sw = e.as_svc(e.service_bs, "sweep", "-config", e.config, "-apply", check_rc=False)
    retained = set(e.as_svc("ls", "-1", archive_dir).stdout.splitlines())
    check("overlay_sweep_keeps_superseded_pinned_archive", sw.returncode == 0 and
          {"1.tar", "1.seeded", "3.tar", "3.seeded"} <= retained and
          not ({"2.tar", "2.seeded"} & retained), "archive files=%s" % sorted(retained))

    # Released, the pin is gone: the versions it protected become collectable while the current one
    # stays. That is the reclaim the pin was holding back.
    released = e.bs("folder", "release", fid, check_rc=False)
    gone = []
    for _ in range(50):
        folders_now = e.bs("folder", "ls", "--json", check_rc=False)
        try:
            gone = [f.get("id") for f in (json.loads(folders_now.stdout).get("folders") or [])]
        except (ValueError, KeyError):
            gone = []
        if fid not in gone:
            break
        time.sleep(0.1)
    plan = e.as_svc(e.service_bs, "sweep", "-config", e.config, check_rc=False)
    check("overlay_sweep_offers_the_released_versions",
          released.returncode == 0 and fid not in gone and plan.returncode == 0
          and "eligible=1" in plan.stdout and "kept=2" in plan.stdout,
          "release rc=%d out=%r err=%r folders=%s plan=%r" % (released.returncode, released.stdout[-300:],
                                                            released.stderr[-600:], gone, plan.stdout[-300:]))
    sw = e.as_svc(e.service_bs, "sweep", "-config", e.config, "-apply", check_rc=False)
    left = snapshots()
    remaining = set(e.as_svc("ls", "-1", archive_dir).stdout.splitlines())
    check("overlay_sweep_reclaims_the_released_pin",
          sw.returncode == 0 and "ov.1.dir-1" not in left and "ov.1.dir-3" in left
          and not ({"1.tar", "1.seeded"} & remaining) and {"3.tar", "3.seeded"} <= remaining,
          "rc=%d left=%s archives=%s err=%r" % (sw.returncode, sorted(left), sorted(remaining), sw.stderr[-400:]))

    # A retry reuses a snapshot only when it is proven to be the same input: a seed killed after its
    # commit (overlay-seeded), then a different tar for the same version number, must leave the
    # version holding the new tar - not the killed attempt's tree.
    src_i = e.home + "/iv-src"
    e.as_agent("sh", "-c", 'mkdir -p "$1" && printf "A\\n" > "$1/who.txt"', "sh", src_i)
    once = os.path.join(work, "iv-once")
    e.root("install", "-d", "-m", "0755", "-o", SVC, "-g", SVC, once)
    r = send("iv-killed", source=src_i, name="iv", env=("BUILD_SNAPSHOTTER_TEST_KILL_AT=overlay-seeded",
                                                        "BUILD_SNAPSHOTTER_TEST_KILL_ONCE=" + once))
    killed = os.path.exists(os.path.join(once, "overlay-seeded.killed"))
    e.as_agent("sh", "-c", 'printf "B\\n" > "$1/who.txt"', "sh", src_i)
    want_i = host_manifest(src_i)
    r2 = send("iv-retry", source=src_i, name="iv")
    got_i = version_manifest("iv.1.dir-1")
    check("overlay_retry_reuses_only_the_same_input",
          r.returncode != 0 and killed and r2.returncode == 0 and versions("iv") == ["iv.1.dir-1"]
          and want_i == got_i and "f ./who.txt" in got_i,
          "rc=%d killed=%s rerun_rc=%d versions=%s want=%r got=%r" % (r.returncode, killed, r2.returncode,
                                                                     versions("iv"), want_i[-300:], got_i[-600:]))

    # The four kill points, each reached once by the operator's own process, and a rerun that leaves
    # the base one version richer and whole.
    kv = "kv"
    for point in ("overlay-record", "overlay-tar", "overlay-seeded", "overlay-version"):
        e.as_agent("sh", "-c", 'printf "%s\n" >> "$1/a.txt"', "sh", src, point)
        before = len(versions(kv))
        r = send("kill-" + point, name=kv, env=("BUILD_SNAPSHOTTER_TEST_KILL_AT=" + point,
                                                "BUILD_SNAPSHOTTER_TEST_KILL_ONCE=" + work))
        killed = os.path.exists(os.path.join(work, point + ".killed"))
        r2 = send("kill-" + point + "-again", name=kv)
        now = versions(kv)
        check("overlay_kill_" + point[len("overlay-"):],
              r.returncode != 0 and killed and r2.returncode == 0 and len(now) == before + 1,
              "%s: rc=%d killed=%s rerun_rc=%d versions=%s" % (point, r.returncode, killed, r2.returncode, now))


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--tree", required=True)
    a.add_argument("--fuse", required=True)
    a.add_argument("--bwrap", required=True)
    # Per run: two harnesses on one host (or a run after a killed one) must not share a
    # root -- a shared one means a stale daemon, a leftover unit and a teardown that cannot
    # remove another uid's files (measured: the SIGN run of b6_lifecycle_table).
    a.add_argument("--root", default="/dev/shm/folder-all/acc-%d" % os.getpid())
    a.add_argument("--only", choices=("s1", "s2", "kill", "s4", "restart", "keep", "s5", "reap", "safepath", "restorekill", "b6life", "purgerace", "overlay", "overlaydur"))
    # b6life: where the union of its pictures is written (integration_test.py:b6_lifecycle_table reads it).
    a.add_argument("--picture-out", default="")
    # S4: flatten a chain of this many layers (the landing of k+2 flattens k+1's chain at 2).
    a.add_argument("--checkpoint-depth", default="24")
    a.add_argument("--keep", action="store_true")
    # Half a folder's default cap, which the daemon books against memory: a host with 8 GiB needs less.
    a.add_argument("--worktree-reservation", type=int, default=256 << 20)
    # S5 reaper: the project's folder.idle_reap_hours ("" = absent, the default 24 h).
    a.add_argument("--idle-reap-hours", default="")
    # 0 = no cap: isolates the fork defect max_upper_bytes + re-create of a removed name -> write
    # EBADF (logs/repro_recreate_ebadf.log); S1's cap check then fails by construction.
    a.add_argument("--cap", default="8388608")
    parser = a
    a = parser.parse_args()
    # --only reap measures the reaper over an idle period: without the project's
    # folder.idle_reap_hours the fixture keeps the default 24 h, no folder is ever
    # idle and twelve checks fail looking exactly like an engine regression
    # (measured: a lane ran it without the flag and read 4/16 with kept={} and
    # reaped=[]). Refuse rather than guess, naming the value it is measured with.
    # b6life writes the union of its pictures where integration_test.py's
    # b6_lifecycle_table reads them; without the path the run only fails at its
    # end (open("")), after the whole life has been lived.
    if a.only == "b6life" and not a.picture_out:
        parser.error("--only b6life needs --picture-out FILE (the union of its pictures, which "
                     "integration_test.py:b6_lifecycle_table reads); without it the run fails only at its end")
    for mode in ("reap", "b6life"):
        if a.only == mode and not a.idle_reap_hours:
            parser.error("--only %s needs --idle-reap-hours (run it with 0.005, an 18 s idle period); without it "
                         "the project keeps the default 24 h, no folder becomes idle and its reaper checks fail "
                         "for want of the flag" % mode)
    if a.only == "safepath":
        safepath(a)
        passed = sum(1 for _, ok in results if ok)
        print("total=%d passed=%d failed=%d" % (len(results), passed, len(results) - passed))
        sys.exit(0 if passed == len(results) else 1)
    e = Env(a)
    e.setup()
    try:
        if a.only in (None, "s1"):
            s1(e)
        if a.only in (None, "s2"):
            s2(e)
        if a.only == "kill":
            kills(e)
        if a.only == "s4":
            s4(e)
        if a.only == "restart":
            restart(e)
        if a.only == "keep":
            keep(e)
        if a.only == "s5":
            s5(e)
        if a.only == "reap":
            reap(e)
        if a.only == "restorekill":
            restore_kills(e)
        if a.only == "purgerace":
            purgerace(e)
        if a.only == "b6life":
            b6life(e)
        if a.only == "overlay":
            overlay(e)
        if a.only == "overlaydur":
            overlay_durability(e)
    finally:
        if not a.keep:
            e.teardown()
    passed = sum(1 for _, ok in results if ok)
    print("total=%d passed=%d failed=%d" % (len(results), passed, len(results) - passed))
    sys.exit(0 if passed == len(results) else 1)


if __name__ == "__main__":
    main()

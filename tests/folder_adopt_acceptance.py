#!/usr/bin/env python3
"""Acceptance of `folder adopt` (design/one-folder.md A6, C5, D1, ruling F6): an old-mode worktree
(worktree.py, the client's own FUSE mount over the service's layer chain) converted into an agent
folder of the service.

usage: folder_adopt_acceptance.py --tree DIR --fuse BINARY --bwrap DIR [--root DIR] [--only main|kill] [--keep]

The harness is folder_acceptance.py's (Env: the disposable service and agent users of $FOLDER_SVC, the
daemon as a system unit, the ninja fixture with a submodule), with worktree mode switched on: the service
gets -worktree-layers and the project file a worktree section, so the agent can create old-mode worktrees.

main: a worktree with a staged, an unstaged and an untracked change, a replaced directory (an opaque
directory in its upper), a stash entry, a submodule commit, ignored files outside the build directories
(.env, notes/) and a build is adopted; the folder's view equals `git ls-tree` of the worktree's working
tree for every tracked path, its status, staged and unstaged diffs, stash, submodule HEAD and ignored
files equal the worktree's, the build outputs were deleted from the upper; a commit and a build in the
folder work (the program prints the value of the adopted sources); the old worktree is retired; a second
adopt refuses, naming the folder.

kill (a testhooks build): an adopt killed at every exported point of families folder-adopt and
worktree-adopt (journal-points), then the next start (a daemon restart for its recovery pass, and the
client's settle pass `folder adopt-worktree --settle PATH`) ends in exactly one state: the old worktree
mounted with the same git state and no folder, or the folder adopted with the same git state and the old
worktree retired.

The adopt is the Go client's `workspace folder adopt-worktree PATH` (folder_adopt_worktree.go, --client go,
the default) or, while worktree.py is still shipped, its reference `worktree adopt NAME` (--client py: kill
family client-adopt, settle pass `worktree reap --mounts-only --apply`). Old-mode worktrees are made by
worktree.py (`bs worktree create`), the fixture, in both.

Prints PASS/FAIL lines and `total= passed= failed=`; exit 0 when all pass.
"""
import argparse
import json
import os
import shlex
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import folder_acceptance as fa  # noqa: E402
from folder_acceptance import SVC, check, results, sh  # noqa: E402

# What a worktree's git state is compared by: status, staged and unstaged diffs, stash, submodule HEAD,
# the ignored files that are work. Run in the worktree (host) and in the folder (sandbox) alike.
STATE = ("git status --porcelain=v1 --untracked-files=all --ignore-submodules=none; echo '#staged'; git diff --cached; "
         "echo '#unstaged'; git diff; echo '#stash'; git stash list --format=%gs; git stash show -p 'stash@{0}' 2>&1; "
         "echo '#sub'; git -C sub rev-parse HEAD; echo '#head'; git rev-parse HEAD; echo '#ignored'; cat .env notes/n.txt")


class AdoptEnv(fa.Env):
    """folder_acceptance's Env with worktree mode: -worktree-layers for the service, a worktree section
    in the project file. setup() and fixture() are folder_acceptance's with those two additions."""

    def setup(self):
        self.teardown(quiet=True)
        self.root("install", "-d", "-m", "0755", self.X, self.bin, os.path.join(self.bin, "py"))
        files = ["bs", "worktree.py", "worktree_holders.py", "folder_rechain.py", "folder_safepath.py",
                 "folder_gitstate.py", "folder_adopt.py"]
        for f in files:
            self.root("install", "-m", "0755", os.path.join(self.a.tree, f), os.path.join(self.bin, f))
        self.root("install", "-D", "-m", "0755", self.a.fuse, os.path.join(self.bin, "bin", "fuse-overlayfs"))
        here = os.path.dirname(os.path.abspath(__file__))
        self.root("install", "-m", "0755", os.path.join(here, "folder_sbx.py"), os.path.join(self.bin, "folder_sbx.py"))
        self.root("install", "-m", "0755", os.path.join(os.path.dirname(here), "tests", "agent_sandbox.py"),
                  os.path.join(self.bin, "agent_sandbox.py"))
        # bwrap.so in older builds of bubblewrap, _bwrap.so in current ones (as folder_acceptance's setup).
        mods = [f for f in ("bwrap.so", "_bwrap.so") if os.path.exists(os.path.join(self.a.bwrap, f))]
        if not mods:
            raise SystemExit("folder_adopt_acceptance: neither bwrap.so nor _bwrap.so in --bwrap %s" % self.a.bwrap)
        for f in mods[:1] + ["libbwrap.so.0"]:
            self.root("install", "-m", "0755", os.path.join(self.a.bwrap, f), os.path.join(self.bin, "py", f))
        self.root("install", "-d", "-m", "0755", "-o", SVC, "-g", SVC, self.svc, self.bp)
        self.root("install", "-d", "-m", "0750", "-o", SVC, "-g", SVC, self.svc + "/projects")
        self.root("install", "-d", "-m", "0700", "-o", fa.AGENT, self.home)
        # The worktrees' root: under the project paths the service allows (config project_paths), the agent's.
        self.root("install", "-d", "-m", "0700", "-o", fa.AGENT, self.wtroot)
        # worktree.py makes the per-uid directory with makedirs under the caller's umask (022 under sudo):
        # made 0700 here, as an agent's umask 077 would.
        self.root("install", "-d", "-m", "0700", "-o", fa.AGENT, os.path.dirname(self.uppers()))
        self.as_svc("systemctl", "--user", "reset-failed", check_rc=False)
        self.as_svc(os.path.join(self.bin, "bs"), "init", "-config", self.config, "-root", self.svc + "/backend",
                    "-socket", self.svc + "/run/plugin.sock", "-state", self.svc + "/state", "-view", self.svc + "/view",
                    "-projects", self.svc + "/projects", "-control", fa.RUN + "/control.sock", "-min-free-bytes", "0",
                    "-user-quota", "off", "-project-path", self.bp, "-log-file", self.svc + "/audit.jsonl",
                    "-checkpoint-depth", self.a.checkpoint_depth, "-worktree-layers", self.svc + "/layers")
        self.start_daemon()
        self.fixture()

    def fixture(self):
        S, P = self.home + "/subrepo", self.home + "/src"
        script = r'''
set -eu
git init -q -b main "$S"
printf 'int util_twice(int x) { return 2 * x; }\n' > "$S/util.c"
git -C "$S" add -A; git -C "$S" commit -qm sub-init
git init -q -b main "$P"; mkdir -p "$P/include" "$P/src" "$P/tools"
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
printf 'tool notes\n' > "$P/tools/README"
cat > "$P/overlayfs-pipeline.yml" <<EOF
version: 1
project: p
path: $BP
folder:
  max_upper_bytes: "$CAP"
  trash_max_bytes: "4194304"
  build_dirs: [obj, prog, .ninja_log, .ninja_deps]
  ignored_work: ["obj/*.keep"]
worktree:
  root: $WT
  name: "w-{name}"
  discard_hours: $DH
EOF
git -C "$P" -c protocol.file.allow=always submodule add -q "$S" sub
git -C "$P" add -A; git -C "$P" commit -qm k; git -C "$P" tag k
git -C "$P" checkout -q k
'''
        self.as_agent("env", "S=" + S, "P=" + P, "BP=" + self.path, "CAP=" + self.a.cap, "WT=" + self.wtroot, "DH=" + self.a.discard_hours, "sh", "-c", script)
        self.src = P
        self.oid = {"k": self.as_agent("git", "-C", P, "rev-parse", "k").stdout.strip()}
        r = self.as_agent("sh", "-c", "cd %s && %s up -f overlayfs-pipeline.yml --source ." % (P, os.path.join(self.bin, "bs")), check_rc=False)
        if r.returncode != 0:
            raise SystemExit("folder_adopt_acceptance: up failed rc=%d: %s %s" % (r.returncode, r.stdout[-2000:], r.stderr[-2000:]))

    def wt_env(self, extra=()):
        return ["env", "OVERLAYFS_PIPELINE_PROJECT=p", "OVERLAYFS_PIPELINE_FUSE=" + os.path.join(self.bin, "bin", "fuse-overlayfs")] + list(extra)

    def worktree(self, *args, extra=(), **kw):
        """`bs worktree ARGS` as the agent, in its repository."""
        cmd = " ".join(map(shlex.quote, self.wt_env(extra) + [os.path.join(self.bin, "bs"), "worktree"] + list(args)))
        return self.as_agent("sh", "-c", "cd %s && %s" % (shlex.quote(self.src), cmd), **kw)

    def adopt(self, name, *args, extra=(), **kw):
        """`bs folder adopt-worktree [ARGS] <worktree NAME's path>` as the agent, in its repository
        (--client py: `bs worktree adopt NAME [ARGS]`)."""
        if self.a.client == "py":
            return self.worktree("adopt", name, *args, extra=extra, **kw)
        cmd = " ".join(map(shlex.quote, self.wt_env(extra) + [os.path.join(self.bin, "bs"), "folder", "adopt-worktree"]
                           + list(args) + [self.wt_path(name)]))
        return self.as_agent("sh", "-c", "cd %s && %s" % (shlex.quote(self.src), cmd), **kw)

    def wt_path(self, name):
        return os.path.join(self.wtroot, "w-" + name)

    def uppers(self):
        return os.path.join(self.wtroot, ".overlayfs-pipeline-wt-%d" % self.agent_uid, "p")

    @property
    def wtroot(self):
        return os.path.join(self.bp, "wt")


def shape(e, name, full=True):
    """Create worktree NAME and give it the shapes an adopt carries; returns its STATE text."""
    r = e.worktree("create", name, check_rc=False)
    if r.returncode != 0:
        raise SystemExit("folder_adopt_acceptance: worktree create %s failed rc=%d: %s %s" % (name, r.returncode, r.stdout, r.stderr))
    script = r'''
set -eu
cd "$W"
git -c protocol.file.allow=always submodule update -q --init sub
echo '/* staged */' >> src/lib.c; git add src/lib.c
sed -i '1s/.*/#define AGENT 1/' src/f.c
echo untracked > newfile.txt
echo SECRET=1 > .env; mkdir -p notes; echo note > notes/n.txt
'''
    if full:
        script += r'''
echo '/* stashed */' >> src/main.c; git stash push -q -m adopt-stash -- src/main.c
rm -rf tools; mkdir tools; printf '#!/bin/sh\nexec ninja\n' > tools/seed.sh; chmod +x tools/seed.sh
sed -i 's/2 \* x/3 * x/' sub/util.c; git -C sub -c user.name=agent -c user.email=agent@x commit -qam sub-change
ninja >/dev/null
'''
    e.as_agent("env", "W=" + e.wt_path(name), "sh", "-c", script)
    return state_of_wt(e, name)


def state_of_wt(e, name):
    return e.as_agent("sh", "-c", "cd %s && { %s; }" % (shlex.quote(e.wt_path(name)), STATE), check_rc=False).stdout


def folder_json(e, fid):
    r = e.bs("folder", "ls", "--json", check_rc=False)
    for f in (json.loads(r.stdout).get("folders") or []) if r.returncode == 0 else []:
        if f["id"] == fid:
            return f
    return None


def adopt_state(e, fid):
    r = e.bs("folder", "adopt-state", fid, check_rc=False)
    try:
        return json.loads(r.stdout).get("state")
    except ValueError:
        return "error rc=%d %s" % (r.returncode, r.stderr.strip()[-200:])


def work_tree_oid(e, name):
    """The tree of the worktree's working tree (its index plus `add -A`, through a copy of the index)."""
    script = ('cd %s && i=$(mktemp -p %s) && cp "$(git rev-parse --git-path index)" "$i" && GIT_INDEX_FILE="$i" git add -A '
              '&& GIT_INDEX_FILE="$i" git write-tree; rm -f "$i"' % (shlex.quote(e.wt_path(name)), shlex.quote(e.home)))
    return e.as_agent("sh", "-c", script).stdout.strip()


def main_case(e):
    name, fid = "main", "main"
    before = shape(e, name)
    w_tree = work_tree_oid(e, name)
    upper = os.path.join(e.uppers(), name, "upper")
    had_outputs = e.as_agent("test", "-e", os.path.join(upper, "obj", "f.o"), check_rc=False).returncode == 0
    opaque = e.as_agent("sh", "-c", "getfattr -d -m - --absolute-names %s 2>/dev/null; ls -a %s" % (
        os.path.join(upper, "tools"), os.path.join(upper, "tools")), check_rc=False).stdout
    r = e.adopt(name, check_rc=False)
    out = json.loads(r.stdout) if r.returncode == 0 else {}
    check("adopt_rc", r.returncode == 0 and out.get("folder") == fid,
          "rc=%d out=%s err=%s upper_had_build_outputs=%s opaque_marker=%r" % (r.returncode, r.stdout[-600:], r.stderr[-1500:], had_outputs, opaque[-200:]))
    f = folder_json(e, fid)
    if f is None:
        check("adopt_folder_listed", False, "folder %s not listed" % fid)
        return
    # The view equals `git ls-tree` of the worktree's working tree for every tracked path.
    cmp_script = ("git ls-tree -r %s | while read mode type oid path; do "
                  "case $type in blob) if [ \"$mode\" = 120000 ]; then got=$(printf %%s \"$(readlink \"$path\")\" | git hash-object --stdin); "
                  "else got=$(git hash-object --no-filters -- \"$path\"); fi;; commit) got=$(git -C \"$path\" rev-parse HEAD);; esac; "
                  "[ \"$got\" = \"$oid\" ] || echo \"DIFF $path $oid $got\"; echo CHECKED; done | sort | uniq -c" % w_tree)
    v = e.sandbox(f, cmp_script, check_rc=False)
    diffs = [l for l in v.stdout.splitlines() if "DIFF" in l]
    n = sum(int(l.split()[0]) for l in v.stdout.splitlines() if l.strip().endswith("CHECKED"))
    check("adopt_view_equals_ls_tree", v.returncode == 0 and not diffs and n > 5,
          "tracked_paths=%d diffs=%s rc=%d err=%s" % (n, diffs[:5], v.returncode, v.stderr[-300:]))
    after = e.sandbox(f, STATE, check_rc=False).stdout
    check("adopt_git_state_preserved", after == before, "before=%r after=%r" % (before[-1200:], after[-1200:]))
    rec = fa.record(e, fid)
    store = fa.store_of(e, fid)
    outputs_left = e.root("sh", "-c", "find %s/upper/obj %s/upper/prog %s/upper/.ninja_log %s/upper/.ninja_deps ! -type d 2>/dev/null | head" % (store, store, store, store), check_rc=False).stdout.strip()
    check("adopt_build_outputs_deleted", had_outputs and rec.get("adopted", {}).get("deleted_build_outputs", 0) > 0 and not outputs_left,
          "upper_had=%s deleted=%s left=%r" % (had_outputs, rec.get("adopted", {}).get("deleted_build_outputs"), outputs_left))
    ign = e.root("sh", "-c", "cat %s/upper/.env %s/upper/notes/n.txt" % (store, store), check_rc=False).stdout
    check("adopt_ignored_work_kept", ign == "SECRET=1\nnote\n", repr(ign))
    # A commit and a build in the folder: the program shows the adopted sources (agent line 1, the submodule's 3*x).
    b = e.sandbox(f, "git commit -qm adopted-commit && git log -1 --format=%s && ninja >/dev/null && ./prog && ninja -n | tail -1", check_rc=False)
    check("adopt_commit_and_build", b.returncode == 0 and b.stdout.splitlines()[:2] == ["adopted-commit", "value=104"]
          and "no work to do" in b.stdout, "rc=%d out=%r err=%r" % (b.returncode, b.stdout[-400:], b.stderr[-600:]))
    # The old worktree retired: no registration, no mount, the upper parked, the marker names the folder.
    reg = e.as_agent("git", "-C", e.src, "worktree", "list", "--porcelain").stdout
    mark = e.as_agent("cat", os.path.join(e.uppers(), ".adopted", name + ".json"), check_rc=False).stdout
    gone = e.as_agent("test", "-e", os.path.join(e.uppers(), name), check_rc=False).returncode != 0
    try:
        marked = json.loads(mark).get("folder")
    except ValueError:
        marked = None
    check("adopt_old_worktree_retired", e.wt_path(name) not in reg and marked == fid and gone,
          "registered=%s marker=%r upper_gone=%s" % (e.wt_path(name) in reg, mark, gone))
    # adopt-state waits for the folder's lock within lock_timeout_seconds (slice folder-r4): the folder pass
    # holds it for seconds right after a restart, and folder-main measured adopt-state answering pending then
    # (timeout 0), so a client settle left a finished adopt. Here the lock is held for 2 s by another process.
    lockf = os.path.join(e.svc, "state", "locks", "folder-" + fid)
    holder = subprocess.Popen(["sudo", "-n", "flock", lockf, "sleep", "2"])
    time.sleep(0.5)
    t0 = time.time()
    held = adopt_state(e, fid)
    waited = time.time() - t0
    holder.wait()
    check("adopt_state_waits_for_lock", held == "adopted" and waited >= 1.0, "state=%s waited=%.1fs" % (held, waited))
    r2 = e.adopt(name, check_rc=False)
    check("adopt_second_refused", r2.returncode != 0 and ("folder " + fid) in r2.stderr, "rc=%d err=%r" % (r2.returncode, r2.stderr[-400:]))
    # The same refusal at the service for another worktree aimed at the existing folder id.
    shape(e, "other", full=False)
    r3 = e.adopt("other", "--folder", fid, check_rc=False)
    st = e.worktree("status", "other", check_rc=False)
    check("adopt_existing_folder_refused", r3.returncode != 0 and ("folder " + fid) in r3.stderr and '"health": "ok"' in st.stdout,
          "rc=%d err=%r status=%r" % (r3.returncode, r3.stderr[-400:], st.stdout[-300:]))


def b6adopt(e):
    """B6 (slice b6-leaks): an adopt's whole life with a picture after each step, for
    integration_test.py:b6_lifecycle_table: an old-style worktree created, adopted, the folder released, the
    parked upper expired by the reaper (run with a small --discard-hours) after a maintenance sweep. The
    pictures are folder_acceptance's plus the agent's worktree uppers (named uppers, as the worktree swarm
    names them). Writes the union (each path with the first step that saw it) to --picture-out."""
    seen, mounts = {}, {}
    roots = {n: os.path.join(e.svc, n) for n in ("backend", "state", "view", "run", "projects")}
    roots.update({"run-control": fa.RUN, "run-folders": fa.RUN + "-folders", "uppers": e.uppers()})

    def snap(step):
        p = json.loads(e.root("python3", "-c", fa.PICTURE_WALKER, json.dumps(roots), e.X).stdout)
        # uppers/<name> classed as integration_test.py:b6_upper_classes classes it: <journaled> while an
        # operation journal names it (uppers/<name>.adopting.json), <registered> while its meta.json is there
        # and it is not adopted (the worktree is registered until adopt_finish retires it).
        paths = p["paths"]
        cls = {}
        for k in paths:
            parts = k.split("/")
            if len(parts) >= 2 and parts[0] == "uppers" and not parts[1].startswith(".") and "uppers/%s/meta.json" % parts[1] in paths:
                n = parts[1]
                cls[n] = "<journaled>" if "uppers/%s.adopting.json" % n in paths else \
                    "<registered>" if "uppers/.adopted/%s.json" % n not in paths else n
        p["paths"] = {("/".join(["uppers", cls[k.split("/")[1]]] + k.split("/")[2:]) if k.startswith("uppers/") and len(k.split("/")) >= 2
                       and k.split("/")[1] in cls else k): v for k, v in paths.items()}
        for k in p["paths"]:
            seen.setdefault(k, step)
        for m in p["mounts"]:
            mounts.setdefault(m, step)
        print("b6adopt: picture after %s: %d paths %d mounts" % (step, len(p["paths"]), len(p["mounts"])), flush=True)
        return p

    name = "b6w"
    snap("setup")
    shape(e, name, full=False)
    snap("worktree")
    r = e.adopt(name, check_rc=False)
    check("b6adopt_adopted", r.returncode == 0 and folder_json(e, name) is not None, r.stderr[-400:])
    p = snap("adopt")
    parked = [k for k in p["paths"] if k.startswith("uppers/.adopted/" + name)]
    check("b6adopt_parked", "uppers/.adopted/%s.json" % name in parked and "uppers/.adopted/" + name in parked, str(parked[:5]))
    r = e.bs("folder", "release", name, check_rc=False)
    check("b6adopt_released", r.returncode == 0 and folder_json(e, name) is None, r.stderr[-300:])
    snap("release")
    # The parked upper expires like a parked discard (worktree.discard_hours, after a maintenance sweep).
    time.sleep(max(0.0, float(e.a.discard_hours) * 3600) + 1.0)
    e.as_svc(os.path.join(e.bin, "bs"), "sweep", "-config", e.config, "-apply")
    out = e.worktree("reap", "--apply", check_rc=False).stdout
    exp = [l for l in out.splitlines() if '"adopted-expired"' in l]
    final = snap("expire")
    left = sorted(k for k in final["paths"] if k.startswith("uppers/.adopted/"))
    check("b6adopt_parked_expired", len(exp) == 1 and not left, "expired=%s left=%s reap=%r" % (exp, left, out[-600:]))
    with open(e.a.picture_out, "w") as f:
        json.dump({"seen": seen, "mounts": mounts, "final": final}, f, indent=1, sort_keys=True)


def journal_points(e, family):
    return [l.split("\t")[1] for l in sh([os.path.join(e.bin, "bs"), "journal-points"]).stdout.splitlines()
            if l.startswith(family + "\t")]


FORWARD = {"worktree-adopt-sent", "worktree-adopt-detached", "worktree-adopt-unregistered", "worktree-adopt-parked",
           "adopt-sent", "adopt-unregistered", "adopt-parked"}
# The client's points, in their order (folder_adopt_worktree.go): back before the service has the folder,
# forward from worktree-adopt-sent on (the old mount is detached only after the service adopted).
CLIENT_POINTS = ["worktree-adopt-journaled", "worktree-adopt-state-written", "worktree-adopt-upper-written",
                 "worktree-adopt-sent", "worktree-adopt-detached", "worktree-adopt-unregistered", "worktree-adopt-parked"]


def kills(e):
    py = e.a.client == "py"
    svc_points, client_points = journal_points(e, "folder-adopt"), journal_points(e, "client-adopt" if py else "worktree-adopt")
    check("adopt_kill_points_exported", len(svc_points) == 8 and (len(client_points) == 5 if py else client_points == CLIENT_POINTS),
          str(svc_points + client_points))
    kdir = os.path.join(e.X, "killonce")
    e.root("install", "-d", "-m", "0700", "-o", SVC, kdir)
    for n, point in enumerate(svc_points + client_points):
        name = "k%d" % n
        client = point in client_points
        before = shape(e, name, full=False)
        if not client:
            e.stop_daemon()
            e.start_daemon(env=("BUILD_SNAPSHOTTER_TEST_KILL_AT=" + point, "BUILD_SNAPSHOTTER_TEST_KILL_ONCE=" + kdir))
        hook = "WT_TEST_KILL_AT=" if py else "BUILD_SNAPSHOTTER_TEST_KILL_AT="
        r = e.adopt(name, extra=([hook + point] if client else []), check_rc=False)
        killed = (r.returncode == -9 or r.returncode == 137) if client else \
            e.root("test", "-e", os.path.join(kdir, point + ".killed"), check_rc=False).returncode == 0
        # The next start: the daemon (its recovery pass), then the client's settle pass.
        e.stop_daemon()
        e.start_daemon()
        journal = os.path.join(e.svc, "state", "folders", name + ".create")
        for _ in range(100):
            if e.root("test", "-e", journal, check_rc=False).returncode != 0:
                break
            time.sleep(0.1)
        s = e.worktree("reap", "--mounts-only", "--apply", check_rc=False) if py else e.adopt(name, "--settle", check_rc=False)
        state = adopt_state(e, name)
        pending = e.as_agent("test", "-e", os.path.join(e.uppers(), name + ".adopting.json"), check_rc=False).returncode == 0
        # The adopt's work directory (the two tars) goes with the journal, rolled back or finished.
        pending = pending or e.as_agent("test", "-e", os.path.join(e.uppers(), ".adopt-" + name), check_rc=False).returncode == 0
        if point in FORWARD:
            f = folder_json(e, name)
            after = e.sandbox(f, STATE, check_rc=False).stdout if f else ""
            mark = e.as_agent("test", "-e", os.path.join(e.uppers(), ".adopted", name + ".json"), check_rc=False).returncode == 0
            old = e.as_agent("test", "-e", os.path.join(e.uppers(), name), check_rc=False).returncode == 0
            ok = state == "adopted" and after == before and mark and not old and fa.unit_active(e, name) == "active"
            detail = "state=%s same=%s marker=%s old_upper=%s unit=%s" % (state, after == before, mark, old, fa.unit_active(e, name))
        else:
            after = state_of_wt(e, name)
            mounted = e.as_agent("mountpoint", "-q", e.wt_path(name), check_rc=False).returncode == 0
            ok = state == "absent" and after == before and mounted
            detail = "state=%s same=%s mounted=%s" % (state, after == before, mounted)
        check("kill_adopt_%s" % point, killed and ok and not pending,
              "killed=%s rc=%d %s journal_left=%s want=%s settle=%r adopt_err=%r" % (
                  killed, r.returncode, detail, pending, "forward" if point in FORWARD else "back",
                  s.stdout[-300:], r.stderr[-400:]))


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--tree", required=True)
    a.add_argument("--fuse", required=True)
    a.add_argument("--bwrap", required=True)
    a.add_argument("--root", default="/dev/shm/slice-folder-adopt/acc")
    a.add_argument("--only", choices=("main", "kill", "b6adopt"))
    # Which client adopts: go (`folder adopt-worktree`) or py (worktree.py's reference `worktree adopt`).
    a.add_argument("--client", choices=("go", "py"), default="go")
    a.add_argument("--checkpoint-depth", default="24")
    a.add_argument("--cap", default="67108864")
    a.add_argument("--keep", action="store_true")
    # worktree.discard_hours of the project (b6adopt: small, so the reaper expires the adopted upper).
    a.add_argument("--discard-hours", default="24")
    # b6adopt: where the union of its pictures is written (integration_test.py:b6_lifecycle_table reads it).
    a.add_argument("--picture-out")
    a = a.parse_args()
    e = AdoptEnv(a)
    e.setup()
    try:
        if a.only in (None, "main"):
            main_case(e)
        if a.only in (None, "kill"):
            kills(e)
        if a.only == "b6adopt":
            b6adopt(e)
    finally:
        if not a.keep:
            e.teardown()
    passed = sum(1 for _, ok in results if ok)
    print("total=%d passed=%d failed=%d" % (len(results), passed, len(results) - passed))
    sys.exit(0 if passed == len(results) else 1)


if __name__ == "__main__":
    main()

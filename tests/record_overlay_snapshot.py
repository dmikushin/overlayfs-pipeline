#!/usr/bin/env python3
"""Record what workspaced does with overlay folders' snapshots, and compare Go with C++.

usage: record_overlay_snapshot.py --out DIR --golden FILE [--binary WORKSPACED] [--expected FILE]

Without --binary the Go program is built and recorded: that is how the golden is made. With it (the C++
port's wscore_control) the same cases run on that program and must equal --expected; then the two programs
take turns on one folder, and neither may take a snapshot of an upper whose state the other recorded.

The cases: how `folder ls`, `folder ls -json` and `folder status` show a folder with and without a snapshot,
with a failed one, lost, restored, and with every kind of work in its upper; a record with a snapshot that
is read and written again; the fork's command line; the snapshot and restore jobs on real mounts, with their
refusals; the folder pass: a snapshot of a changed upper, none of an unchanged one, a failure and the
success after it, a killed job, a loss without a snapshot, and the reaper that keeps work; and, with the
program's own snapshotter over a store that holds one version, the restores after a loss, the reaper's
removal and a release. The whole service with its clients is tests/folder_acceptance.py --only overlaydur,
which runs against either program.

Needs the fork's binary (WS_FUSE_BIN or tests/scratch_paths.py), user_allow_other in /etc/fuse.conf and the
caller's systemd user manager. Everything lives under DIR; every daemon started here is stopped by its pid.
"""
import argparse
import hashlib
import json
import os
import pathlib
import re
import shutil
import signal
import stat
import subprocess
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import scratch_paths  # noqa: E402

REPO = pathlib.Path(__file__).resolve().parents[1]
UID, GID = os.geteuid(), os.getegid()


class Fixture:
    """One service's directories, with its records written by hand."""

    def __init__(self, out, name, fuse, project="", **config):
        self.out, self.base = out, out / name
        shutil.rmtree(self.base, ignore_errors=True)
        # The units of a service are named by the directory of its control socket.
        self.service = "ovsnap%d%s" % (os.getpid(), name)
        self.state, self.folders = self.base / "st", self.base / "run"
        for d in (self.state / "folders", self.state / "locks", self.base / "projects", self.folders, self.base / self.service,
                  self.base / "root" / "folders", self.base / "lower", self.base / "private"):
            d.mkdir(parents=True)
        (self.base / "sock").mkdir(mode=0o700)  # serve refuses another mode
        (self.state / "format_version").write_text("1\n")
        (self.base / "projects" / "p.json").write_text(json.dumps(
            {"file": "version: 1\nproject: p\npath: /source/p\n" + project, "epoch": 1, "down": False, "kind": "overlay"}) + "\n")
        self.config = self.base / "config.json"
        self.config.write_text(json.dumps({
            "root": str(self.base / "root"), "state": str(self.state), "view": str(self.base / "view"),
            "projects": str(self.base / "projects"), "shadow_root": str(self.base / "private"), "folders": str(self.folders),
            "socket": str(self.base / "sock" / "plugin.sock"), "control": str(self.base / self.service / "control.sock"),
            "log_file": str(self.base / "audit.jsonl"), "log_max_bytes": 1 << 20, "log_keep": 1, "checkpoint_depth": 2,
            "maintenance_every": 1, "lock_timeout_seconds": 5, "publication_wait_seconds": 5, "sweep_timeout_seconds": 5,
            "reap_interval_seconds": 60, "request_timeout_seconds": 5, "cleanup_timeout_seconds": 5, "max_clients": 2,
            "min_free_bytes": 0, "user_quota": "off", "project_paths": ["/source"], "fuse_overlayfs": str(fuse), **config}) + "\n")
        for path, body in (("deleted", "low"), ("d/x", "low"), ("d/y", "low"), ("opaque/low", "low"), ("build/o", "low")):
            p = self.base / "lower" / path
            p.parent.mkdir(exist_ok=True, mode=0o755)
            p.write_text(body + "\n")
        self.daemons = []
        self.exact = False  # keep the byte counts: they are the fixture's own

    def store(self, fid):
        return self.base / "root" / "folders" / fid

    def record(self, fid, store=True, **fields):
        s = self.store(fid)
        if store:
            for d in ("upper", "work", "trash"):
                (s / d).mkdir(parents=True, mode=0o700)
        r = {"id": fid, "project": "p", "owner_uid": UID, "owner_gid": GID, "kind": "overlay", "generation": "p.1.dir-1",
             "lowers": [str(self.base / "lower")], "view": "folder-%s-1" % fid, "views": 1, "mount": str(self.folders / fid / "p"),
             "parent": str(self.folders / fid), "path_in_container": "/source/p", "store": str(s), "max_upper_bytes": 64 << 20,
             "trash_max_bytes": 1 << 20, "created": "2026-12-01T00:00:00Z", **fields, "git": None}
        self.path(fid).write_text(json.dumps(r, indent=1) + "\n")
        return r

    def path(self, fid):
        return self.state / "folders" / (fid + ".json")

    def load(self, fid):
        return json.loads(self.path(fid).read_text())

    def snapshots(self, fid):
        return self.base / "private" / "p" / "snapshots" / fid

    def run(self, binary, *argv, env=None):
        return subprocess.run([str(binary), argv[0], "-config", str(self.config), *argv[1:]], text=True, capture_output=True, cwd="/",
                              errors="surrogateescape", env=os.environ | (env or {}))

    def mount(self, binary, fid):
        r = self.run(binary, "folder-mount", "-id", fid)
        if r.returncode != 0:
            raise SystemExit("record_overlay_snapshot: mount %s: %s" % (fid, r.stderr))
        self.daemons.append((self.holder(fid), self.folders / fid / "p"))

    def holder(self, fid):
        alive = os.stat(self.store(fid) / "lock.alive").st_ino
        for pid in filter(str.isdigit, os.listdir("/proc")):
            try:
                fds = ["/proc/%s/fd/%s" % (pid, fd) for fd in os.listdir("/proc/%s/fd" % pid)]
                if any(os.stat(fd).st_ino == alive and stat.S_ISREG(os.stat(fd).st_mode) for fd in fds):
                    return int(pid)
            except OSError:
                pass
        raise SystemExit("record_overlay_snapshot: nothing holds %s's lock" % fid)

    def stop(self):
        while self.daemons:
            pid, mnt = self.daemons.pop()
            subprocess.run(["fusermount3", "-u", "-z", str(mnt)], capture_output=True)
            for _ in range(200):
                if not os.path.exists("/proc/%d" % pid):
                    break
                time.sleep(0.02)
            else:
                os.kill(pid, signal.SIGKILL)

    def clean(self, text):
        text = text.replace(str(self.base), "<fixture>").replace(self.service, "<service>").replace(str(self.out), "<out>")
        for pat, to in (
                (r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(?:\.\d+)?(?:Z|[+-]\d\d:\d\d)", "<time>"),
                (r"\b(request|invocation)=[0-9a-f]+", r"\1=<id>"), (r'"(request|invocation)":"[0-9a-f]+"', r'"\1":"<id>"'),
                (r"\bpid=\d+", "pid=<pid>"), (r'"pid":\d+', '"pid":<pid>'),
                (r"(folder-job@[a-z0-9]+\.)[0-9a-f]{6}", r"\1<attempt>"),
                (r'"charged": ?\d+', '"charged":<n>'),
                *(() if self.exact else ((r'"(paused_us|total_us|copied_bytes|reflinked_bytes)": ?\d+', r'"\1":<n>'),)),
                (r"\b(paused_us|total_us|copied_bytes|reflinked_bytes)=\d+", r"\1=<n>"),
                (r'"state": ?"[0-9a-f]{64}"', '"state":"<digest>"'),
                (r"(idle_hours\"?[=:])[0-9.e+-]+", r"\1<hours>"),
                (r"holds \d+ bytes and (\S+) has \d+ free", r"holds <n> bytes and \1 has <n> free"),
                (r"\b%d\b" % UID, "<uid>")):
            text = re.sub(pat, to, text)
        return text

    def audit(self):
        p = self.base / "audit.jsonl"
        text = p.read_text() if p.exists() else ""
        p.unlink(missing_ok=True)
        return text


def tree(root):
    """What a copy of an upper must keep, one line an entry."""
    out = []
    for path in sorted([root, *root.rglob("*")]):
        st = path.lstat()
        line = "%s %o" % (path.relative_to(root), st.st_mode)
        if stat.S_ISREG(st.st_mode):
            line += " %d %s" % (st.st_size, hashlib.sha256(path.read_bytes()).hexdigest()[:12])
        elif stat.S_ISLNK(st.st_mode):
            line += " -> " + os.readlink(path)
        elif stat.S_ISCHR(st.st_mode):
            line += " rdev=%d" % st.st_rdev
        out.append(line + "".join(" " + x for x in sorted(os.listxattr(path, follow_symlinks=False))))
    return out


class Recorder:
    def __init__(self, binary, fuse, out):
        self.binary, self.fuse, self.out, self.lines, self.fixtures = binary, fuse, out, [], []

    def fixture(self, name, project="", fuse=None, **config):
        f = Fixture(self.out, name, fuse or self.fuse, project, **config)
        self.fixtures.append(f)
        return f

    def note(self, name, *lines):
        self.lines += ["[%s]" % name, *lines, ""]

    def step(self, f, name, *argv, after=(), env=None):
        r = f.run(self.binary, *argv, env=env)
        self.note(name, "exit=%d" % r.returncode, "stdout=" + ascii(f.clean(r.stdout)), "stderr=" + ascii(f.clean(r.stderr)),
                  "audit=" + ascii(f.clean(f.audit())), *(f.clean(a() if callable(a) else a) for a in after))
        return r

    # ---------------------------------------------------------------- cases

    def views(self):
        f = self.fixture("v", project="folder:\n  build_dirs: [build, new/build]\n")
        f.exact = True
        snap = {"dir": str(f.snapshots("x") / "3"), "taken": "2026-12-02T03:04:05.678Z", "state": "ab" * 32, "entries": 7,
                "copied_bytes": 12345678901, "reflinked_bytes": 4096, "paused_us": 1500, "mapped_flushed": True, "sockets": ["s/a", "s<b>"]}
        error = {"at": "2026-12-02T04:00:00Z", "reason": "folder x: no snapshot: \"why\"\twith a tab"}
        dirs = {"build_dirs": ["build", "new/build"], "ignored_work": ["*.keep"]}
        f.record("a-fresh")
        f.record("b-snap", snapshot=snap)
        f.record("c-failed", snapshot_error=error)
        f.record("d-stale", snapshot={**snap, "mapped_flushed": False, "sockets": []}, snapshot_error=error)
        f.record("e-lost", store=False, lost={"at": "2026-12-02T05:00:00Z", "reason": "no snapshot of its upper was taken before the loss", "store": "gone"})
        f.record("f-restored", snapshot=snap, restored={
            "at": "2026-12-02T06:00:00Z", "shadow": snap["dir"], "shadow_taken": snap["taken"], "old_base": "p.1.dir-1", "base": "p.1.dir-1",
            "head": "", "written": 7, "kept": ["every change as of the snapshot of T"], "lost": ["changes made after the snapshot of T", "the trash"]})
        f.record("g-gone", store=False)
        f.record("h-pending", snapshot=snap, pending={"op": "snapshot", "dir": str(f.snapshots("x") / "4")})

        def upper(fid, **fields):
            f.record(fid, **fields)
            return f.store(fid) / "upper"

        u = upper("i-file")
        (u / "new\nl\u00efne").write_text("")
        u = upper("j-gone")
        os.mknod(u / "deleted", 0o600 | stat.S_IFCHR, 0)
        os.mknod(u / "never", 0o600 | stat.S_IFCHR, 0)
        (u / ".wh.build").write_text("")
        (u / ".wh.nothing").write_text("")
        u = upper("k-copied")
        shutil.copytree(f.base / "lower" / "d", u / "d", ignore=lambda d, names: names)
        os.setxattr(u / "d", "user.fuseoverlayfs.origin", b"d")
        u = upper("l-below")
        (u / "d").mkdir(mode=0o755)
        os.chmod(u / "d", os.stat(f.base / "lower" / "d").st_mode & 0o7777)
        (u / "d" / "new").write_text("")
        u = upper("m-mode")
        (u / "d").mkdir()
        os.chmod(u / "d", 0o700)
        u = upper("n-attr")
        shutil.copytree(f.base / "lower" / "d", u / "d", ignore=lambda d, names: names)
        os.setxattr(u / "d", "user.mine", b"1")
        u = upper("o-opaque")
        shutil.copytree(f.base / "lower" / "opaque", u / "opaque", ignore=lambda d, names: names)
        (u / "opaque" / ".wh..wh..opq").write_text("")
        u = upper("p-build", **dirs)
        (u / "new" / "build").mkdir(parents=True)
        (u / "new" / "build" / "o.o").write_text("")
        (u / "new" / ".wh..wh..opq").write_text("")
        u = upper("q-keep", **dirs)
        (u / "new" / "build").mkdir(parents=True)
        (u / "new" / "build" / "x.keep").write_text("")
        (u / "new" / "src").write_text("")
        u = upper("r-many")
        for i in range(7):
            (u / ("n%d" % i)).write_text("")
        u = upper("s-shut")
        (u / "shut").mkdir()
        (u / "shut" / "in").write_text("")
        os.chmod(u / "shut", 0)
        u = upper("t-unread")
        os.chmod(u, 0)
        ids = sorted(p.stem for p in (f.state / "folders").glob("*.json"))
        self.step(f, "ls", "folder", "-op", "ls")
        r = f.run(self.binary, "folder", "-op", "ls", "-json")
        # One line a folder: a difference then names it.
        self.note("ls-json", "exit=%d" % r.returncode, *(ascii(f.clean(json.dumps(x, ensure_ascii=False))) for x in json.loads(r.stdout)["folders"]))
        self.note("ls-json-raw", "sha=%s" % hashlib.sha256(f.clean(r.stdout).encode()).hexdigest())
        for fid in ("d-stale", "g-gone", "j-gone"):
            self.step(f, "status-" + fid, "folder", "-op", "status", "-id", fid)
        for fid in ids:
            os.chmod(f.store(fid) / "upper", 0o700) if (f.store(fid) / "upper").exists() else None
        # The record through the program's reader and writer: every field, null and omitted ones as they were.
        for fid in ("b-snap", "d-stale", "f-restored", "h-pending"):
            r = f.load(fid)
            r["lease"] = {"pid": 2 ** 22 - 1, "start": 1, "uid": UID, "label": "h", "at": "2026-12-02T00:00:00Z", "renewed": 1}
            f.path(fid).write_text(json.dumps(r) + "\n")
            self.step(f, "rewrite-" + fid, "folder", "-op", "unlease", "-id", fid, after=[f.path(fid).read_text])
        # A field of the wrong type, in the decoder's words.
        for n, (key, value) in enumerate((("snapshot", 1), ("snapshot", {"entries": -1}), ("snapshot", {"mapped_flushed": "yes"}),
                                          ("snapshot", {"sockets": [1]}), ("snapshot_error", {"at": 1}), ("pending", {"op": "snapshot", "dir": 2}))):
            f.record("bad%d" % n, **{key: value})
            self.step(f, "bad-%s-%d" % (key, n), "folder", "-op", "status", "-id", "bad%d" % n)

    def options(self):
        shim = self.out / "argv-shim"
        shim.write_text('#!/bin/sh\nfor a; do printf "%s\\n" "$a"; done\n')
        shim.chmod(0o755)
        f = self.fixture("o", fuse=shim)
        f.record("o", build_dirs=["build", "out"])
        self.step(f, "mount-argv", "folder-mount", "-id", "o")
        f.record("p", pending={"op": "snapshot", "dir": "/x"})
        self.step(f, "mount-pending-snapshot", "folder-mount", "-id", "p")
        f.record("q", pending={"op": "restore", "dir": "/x"})
        self.step(f, "mount-pending-restore", "folder-mount", "-id", "q")
        # A folder whose store is gone is not given a new empty upper by its next mount.
        f.record("r", store=False)
        self.step(f, "mount-without-a-store", "folder-mount", "-id", "r", after=[lambda: "upper=%s" % (f.store("r") / "upper").exists()])

    def shapes(self, mnt):
        os.unlink(mnt / "deleted")
        shutil.rmtree(mnt / "opaque")
        (mnt / "opaque").mkdir()
        (mnt / "d" / "x").write_text("changed\n")
        (mnt / "new").write_bytes(b"n" * 100000)
        os.link(mnt / "new", mnt / "link")
        os.symlink("nowhere", mnt / "sym")
        os.mkfifo(mnt / "fifo")
        with open(mnt / "sparse", "wb") as s:
            s.truncate(3 << 20)
        os.setxattr(mnt / "new", "user.k", b"v")
        (mnt / "shut").mkdir()
        (mnt / "shut" / "in").write_text("in\n")
        os.chmod(mnt / "shut", 0)

    def jobs(self):
        f = self.fixture("j")
        r = f.record("o")
        f.mount(self.binary, "o")
        self.shapes(f.folders / "o" / "p")
        snaps = f.snapshots("o")
        listing = lambda: "snapshots=%s" % sorted(p.name for p in snaps.iterdir())  # noqa: E731

        def job(name, pending, after=(), **fields):
            f.path("o").write_text(json.dumps({**r, **fields, "pending": pending}) + "\n")
            return self.step(f, name, "folder-job", "-id", "o", after=after)

        for left in ("1", "2.partial", "7"):  # of the recorded snapshot, a killed copy and an unrecorded one
            (snaps / left / "deep").mkdir(parents=True)
            os.chmod(snaps / left / "deep", 0)
        recorded = {"dir": str(snaps / "1"), "taken": "T", "state": "s", "entries": 1, "copied_bytes": 0, "reflinked_bytes": 0,
                    "paused_us": 0, "mapped_flushed": True}
        job("job-snapshot", {"op": "snapshot", "dir": str(snaps / "2")}, snapshot=recorded, after=[listing])
        subprocess.run(["chmod", "u+rwx", str(snaps / "2" / "shut")], check=True)
        copied = tree(snaps / "2")
        self.note("job-snapshot-tree", *copied)
        subprocess.run(["chmod", "0", str(snaps / "2" / "shut")], check=True)
        config = json.loads(f.config.read_text())
        f.config.write_text(json.dumps({**config, "min_free_bytes": 1 << 60}) + "\n")
        job("job-no-room", {"op": "snapshot", "dir": str(snaps / "3")}, snapshot={**recorded, "dir": str(snaps / "2")}, after=[listing])
        f.config.write_text(json.dumps(config) + "\n")
        job("job-inside-the-mount", {"op": "snapshot", "dir": str(f.folders / "o" / "p" / "d" / "s")})
        f.stop()
        job("job-no-daemon", {"op": "snapshot", "dir": str(snaps / "3")}, snapshot={**recorded, "dir": str(snaps / "2")}, after=[listing])
        # The store is gone; the upper comes back whole, once, and a second run leaves it.
        subprocess.run(["chmod", "-R", "u+rwx", str(f.store("o"))], check=True)
        shutil.rmtree(f.store("o"))
        f.store("o").mkdir()
        (f.store("o") / "upper.restore.partial").mkdir()
        job("job-restore-from-nothing", {"op": "restore", "dir": str(snaps / "none")}, after=[lambda: "store=%s" % sorted(p.name for p in f.store("o").iterdir())])
        job("job-restore-unnamed", {"op": "restore"})
        for again in ("", "-again"):
            job("job-restore" + again, {"op": "restore", "dir": str(snaps / "2")}, after=[lambda: "store=%s" % sorted(p.name for p in f.store("o").iterdir())])
        subprocess.run(["chmod", "u+rwx", str(f.store("o") / "upper" / "shut")], check=True)
        if tree(f.store("o") / "upper") != copied:
            raise SystemExit("record_overlay_snapshot: the restored upper differs from the snapshot")
        subprocess.run(["chmod", "0", str(f.store("o") / "upper" / "shut")], check=True)
        job("job-remove", {"op": "remove"}, after=[lambda: "store=%s" % f.store("o").exists()])

    def answers(self):
        """The snapshot and restore jobs with a fork that answers what the case says, or does not start."""
        shim = self.out / "answer-shim"
        shim.write_text('#!/bin/sh\n. "$0.do"\n')
        shim.chmod(0o755)
        f = self.fixture("a", fuse=shim)
        r = f.record("o")
        snaps = f.snapshots("o")
        config = json.loads(f.config.read_text())

        def job(name, do, pending=None, env=None, after=()):
            pathlib.Path(str(shim) + ".do").write_text(do + "\n")
            f.path("o").write_text(json.dumps({**r, "pending": pending or {"op": "snapshot", "dir": str(snaps / "1")}}) + "\n")
            self.step(f, name, "folder-job", "-id", "o", env=env, after=after)

        for name, answer in (
                ("null", "null"), ("array", "[]"), ("nothing", ""), ("cut", '{"ok":true'), ("fraction", '{"ok":true,"entries":1.5}'),
                ("negative", '{"ok":true,"copied_bytes":-1}'), ("text-number", '{"ok":true,"paused_us":"1"}'), ("ok-number", '{"ok":1}'),
                ("socket-number", '{"ok":true,"sockets":[1]}'), ("null-fields", '{"ok":true,"entries":null,"sockets":[null]}'),
                ("other-case", '{"OK":true}'), ("refusal", '{"ok":false,"error":"why"}')):
            job("answer-" + name, "echo '%s'; echo said >&2" % answer)
        job("answer-then-failure", "echo '{\"ok\":true}'; echo said >&2; exit 3")
        job("answer-killed", "kill -KILL $$")
        for name, fuse in (("missing", self.out / "no-such-fork"), ("not-executable", f.config)):
            f.config.write_text(json.dumps({**config, "fuse_overlayfs": str(fuse)}) + "\n")
            job("client-" + name, "")
            shutil.rmtree(f.store("o") / "upper")
            job("restore-client-" + name, "", {"op": "restore", "dir": str(snaps / "x")})
            shutil.rmtree(f.store("o") / "upper.restore")
            (f.store("o") / "upper").mkdir(mode=0o700)
        f.config.write_text(json.dumps(config) + "\n")

        # A pending snapshot whose directory is no absolute path: nothing beside it, the working directory, is touched.
        job("snapshot-unnamed", "echo '{\"ok\":true}'", {"op": "snapshot"})
        job("snapshot-relative", "echo '{\"ok\":true}'", {"op": "snapshot", "dir": "no-such-directory/1"})

        # What cannot be removed: the first failure is named, and the rest goes all the same.
        (snaps / "left" / "a").mkdir(parents=True)
        (snaps / "left" / "b").write_text("")
        os.chmod(snaps, 0o500)
        job("snapshot-beside-one-that-stays", "echo '{\"ok\":true}'", after=[lambda: "left=%s" % sorted(p.name for p in (snaps / "left").iterdir())])
        os.chmod(snaps, 0o700)
        shutil.rmtree(f.store("o") / "upper")
        (f.store("o") / "work" / "work" / "shut" / "in").mkdir(parents=True)
        (f.store("o") / "work" / "work" / "z").write_text("")
        os.chmod(f.store("o") / "work" / "work" / "shut", 0)
        restore = {"op": "restore", "dir": str(snaps / "x")}
        job("restore-work-stays", "", restore, after=[lambda: "work=%s" % sorted(p.name for p in (f.store("o") / "work" / "work").iterdir())])
        os.chmod(f.store("o") / "work" / "work" / "shut", 0o700)

        for kind in ("file", "symlink"):  # in a directory that lets nothing go
            shutil.rmtree(f.store("o") / "work" / "work")
            (f.store("o") / "work" / "work").mkdir()
            entry = f.store("o") / "work" / "work" / "x"
            entry.write_text("") if kind == "file" else entry.symlink_to("nowhere")
            os.chmod(f.store("o") / "work" / "work", 0o500)
            job("restore-work-%s-stays" % kind, "", restore)
            os.chmod(f.store("o") / "work" / "work", 0o700)

        # fusermount3 is the one $PATH names.
        tools, bare = self.out / "tools", self.out / "bare"
        for d in (tools, bare):
            d.mkdir()
            (d / "setfacl").symlink_to(shutil.which("setfacl"))
        (tools / "fusermount3").write_text('#!/bin/sh\necho "the PATH one: $1"\nexit 4\n')
        (tools / "fusermount3").chmod(0o755)
        job("restore-unmount-from-path", "", restore, env={"PATH": str(tools)})
        job("restore-unmount-not-in-path", "", restore, env={"PATH": str(bare)})

        # A number the job's client takes and its report, a float64 in between, does not hold.
        g = self.fixture("b", project="folder:\n  idle_reap_hours: 0\n", fuse=shim)
        g.record("o")
        (g.store("o") / "upper" / "f").write_text("")
        pathlib.Path(str(shim) + ".do").write_text("echo '{\"ok\":true,\"entries\":18446744073709551615}'\n")
        self.step(g, "pass-report-out-of-range", "folder", "-op", "tick", "-id", "o", "-json", after=[
            lambda: "record=" + json.dumps({k: g.load("o").get(k) for k in ("pending", "snapshot", "snapshot_error")})])

    def passes(self):
        f = self.fixture("t", project="folder:\n  idle_reap_hours: 0\n")
        f.record("o")
        f.mount(self.binary, "o")
        mnt, snaps = f.folders / "o" / "p", f.snapshots("o")

        def tick(name, *more, fixture=f, fid="o"):
            def record():
                r = fixture.load(fid)
                return "record=" + json.dumps({k: r.get(k) for k in ("pending", "lost", "restored", "snapshot", "snapshot_error")})
            return self.step(fixture, name, "folder", "-op", "tick", "-id", fid, "-json", after=[
                record, lambda: "snapshots=%s" % (sorted(p.name for p in fixture.snapshots(fid).iterdir()) if fixture.snapshots(fid).exists() else None), *more])

        (mnt / "f").write_text("one\n")
        tick("pass-first", lambda: "f=%r" % (snaps / "1" / "f").read_text())
        tick("pass-unchanged")
        (mnt / "f").write_text("two\n")
        tick("pass-changed", lambda: "f=%r" % (snaps / "2" / "f").read_text())
        r = f.load("o")
        f.path("o").write_text(json.dumps({**r, "pending": {"op": "snapshot", "dir": str(snaps / "3")}}) + "\n")
        tick("pass-after-a-killed-job")
        f.path("o").write_text(json.dumps({**r, "snapshot": {**r["snapshot"], "dir": str(snaps / "odd")}}) + "\n")
        (mnt / "f").write_text("three\n")
        tick("pass-odd-snapshot-name")
        f.path("o").write_text(json.dumps(r) + "\n")
        f.stop()
        tick("pass-without-a-daemon", lambda: "f=%r" % (snaps / "2" / "f").read_text())
        f.mount(self.binary, "o")
        tick("pass-recovers", lambda: "f=%r" % (snaps / "3" / "f").read_text())
        f.stop()

        # Losses: without a snapshot, with one that went while its restore was pending, with one but no snapshotter to dial.
        f.record("none", store=False)
        tick("pass-lost-without-a-snapshot", lambda: "journal=%s" % (f.state / "folders" / "none.restore").exists(), fid="none")
        tick("pass-lost-stays-lost", fid="none")
        gone = {**f.load("o")["snapshot"], "dir": str(snaps / "gone")}
        f.record("half", store=False, snapshot=gone, pending={"op": "restore", "dir": gone["dir"]})
        (f.state / "folders" / "half.restore").write_text('{"why":"its upper went"}\n')
        tick("pass-killed-restore-then-lost", fid="half")
        tick("pass-killed-restore-stays-lost", fid="half")
        f.record("dial", store=False, snapshot=f.load("o")["snapshot"])
        tick("pass-loss-without-the-snapshotter", lambda: "journal=%s" % (f.state / "folders" / "dial.restore").exists(), fid="dial")

        # The reaper keeps a folder with work mounted; one without is stopped and removed as far as the snapshotter is not needed.
        g = self.fixture("r", project="folder:\n  idle_reap_hours: 0.0000001\n  build_dirs: [build]\n")
        g.record("work", build_dirs=["build"])
        g.mount(self.binary, "work")
        os.unlink(g.folders / "work" / "p" / "deleted")
        time.sleep(0.01)
        tick("reaper-keeps-work", lambda: "mounted=%s" % os.path.ismount(g.folders / "work" / "p"), fixture=g, fid="work")
        g.record("idle", build_dirs=["build"])
        g.mount(self.binary, "idle")
        (g.folders / "idle" / "p" / "build" / "o").write_text("built\n")
        time.sleep(0.01)
        tick("reaper-removes-the-rest", lambda: "store=%s journal=%s" % (g.store("idle").exists(), (g.state / "folders" / "idle.remove").exists()), fixture=g, fid="idle")

    def service(self):
        f = self.fixture("s", project="folder:\n  idle_reap_hours: 0\n")
        # One committed version; the store's own files, as tests/formats/snapshot-metadata.golden has them.
        root = f.base / "root"
        shutil.copytree(f.base / "lower", root / "snapshots" / "1" / "fs")
        (root / "metadata.db").write_text(json.dumps({"version": 1, "next": 1, "snaps": [
            {"id": "1", "name": "p.1.dir-1", "parent": "", "kind": "committed", "size": 0, "inodes": 1, "created": 1, "updated": 1}]}))
        log = open(f.base / "serve.log", "w")
        served = subprocess.Popen([str(self.binary), "serve", "-config", str(f.config)], stdout=log, stderr=log, cwd="/")
        for _ in range(500):
            if (f.base / "sock" / "plugin.sock").exists():
                break
            time.sleep(0.02)
        else:
            raise SystemExit("record_overlay_snapshot: serve did not start: " + (f.base / "serve.log").read_text())

        def views():
            return "views=%s" % sorted(x["name"] for x in json.loads((root / "metadata.db").read_text())["snaps"])

        def state(fid):
            r = f.load(fid) if f.path(fid).exists() else {}
            m = f.folders / fid / "p"
            return ["record=" + json.dumps({k: r.get(k) for k in ("view", "views", "lowers", "pending", "lost", "restored", "snapshot", "snapshot_error")}),
                    views(), "snapshots=%s" % (sorted(p.name for p in f.snapshots(fid).iterdir()) if f.snapshots(fid).exists() else None),
                    "journals=%s" % sorted(p.name for p in (f.state / "folders").iterdir() if p.suffix != ".json"),
                    "store=%s mounted=%s" % (f.store(fid).exists(), os.path.ismount(m)),
                    "f=%r" % ((m / "f").read_text() if (m / "f").exists() else None)]

        def step(name, fid, *argv):
            r = f.run(self.binary, "folder", *argv)
            f.audit() if name == "unrecorded" else self.note(
                name, "exit=%d" % r.returncode, "stdout=" + ascii(f.clean(r.stdout)), "stderr=" + ascii(f.clean(r.stderr)),
                "audit=" + ascii(f.clean(f.audit())), *(f.clean(x) for x in state(fid)))
            return r

        try:
            f.record("o")
            f.mount(self.binary, "o")
            mnt = f.folders / "o" / "p"
            self.shapes(mnt)
            (mnt / "f").write_text("kept\n")
            step("unrecorded", "o", "-op", "tick", "-id", "o")
            (mnt / "f").write_text("lost\n")
            f.stop()
            # The version is not back yet: retried by the next pass. Then the folder comes back by its snapshot.
            subprocess.run(["chmod", "-R", "u+rwx", str(f.store("o"))], check=True)
            shutil.rmtree(f.store("o"))
            r = f.load("o")
            f.path("o").write_text(json.dumps({**r, "generation": "p.1.dir-9"}) + "\n")
            step("service-version-not-back", "o", "-op", "tick", "-id", "o", "-json")
            (f.state / "folders" / "o.restore").unlink()
            f.path("o").write_text(json.dumps(r) + "\n")
            step("service-restored", "o", "-op", "tick", "-id", "o", "-json")
            step("service-restored-text", "o", "-op", "ls", "-id", "o")
            # Its layers went, its upper did not.
            r = f.load("o")
            (mnt / "f").write_text("newer than the snapshot\n")
            f.path("o").write_text(json.dumps({**r, "lowers": [str(f.base / "no-such-layer")]}) + "\n")
            step("service-layers-restored", "o", "-op", "tick", "-id", "o", "-json")
            # A restore killed after its journal was written, before its record was saved: what was lost is still said.
            subprocess.run(["chmod", "-R", "u+rwx", str(f.store("o"))], check=True)
            f.stop()
            subprocess.run(["systemctl", "--user", "stop", f.service + "-folder@o.service"])
            shutil.rmtree(f.store("o"))
            step("service-restored-again", "o", "-op", "tick", "-id", "o", "-json")
            subprocess.run(["systemctl", "--user", "stop", f.service + "-folder@o.service"])
            r = f.load("o")
            f.path("o").write_text(json.dumps({**r, "restored": None, "pending": {"op": "restore", "dir": r["snapshot"]["dir"]}}) + "\n")
            (f.state / "folders" / "o.restore").write_text(json.dumps({"why": "a loss", "restored": r["restored"]}) + "\n")
            step("service-restore-killed-before-its-record", "o", "-op", "recover", "-id", "o")
            # A restore killed after its record was saved.
            subprocess.run(["systemctl", "--user", "stop", f.service + "-folder@o.service"])
            r = f.load("o")
            f.path("o").write_text(json.dumps({**r, "restored": None}) + "\n")
            (f.state / "folders" / "o.restore").write_text(json.dumps({"why": "a loss", "restored": r["restored"]}) + "\n")
            step("service-restore-finished-from-its-journal", "o", "-op", "recover", "-id", "o")
            step("service-released", "o", "-op", "release", "-id", "o")
            # A step after the record's removal fails: the journal stays, and the recovery finishes.
            f.record("last")
            (f.state / "folders" / "last.requests" / "x").mkdir(parents=True)
            step("service-release-fails-last", "last", "-op", "release", "-id", "last")
            shutil.rmtree(f.state / "folders" / "last.requests")
            step("service-release-recovered", "last", "-op", "recover", "-id", "last")
            (f.base / "projects" / "p.json").write_text((f.base / "projects" / "p.json").read_text().replace(
                "idle_reap_hours: 0", "idle_reap_hours: 0.0000001"))
            f.record("idle", build_dirs=["build"])
            f.mount(self.binary, "idle")
            (f.folders / "idle" / "p" / "build" / "o").write_text("built\n")
            time.sleep(0.01)
            step("service-reaped", "idle", "-op", "tick", "-id", "idle", "-json")
        finally:
            for fid in ("o", "idle"):
                subprocess.run(["systemctl", "--user", "stop", f.service + "-folder@%s.service" % fid], capture_output=True)
            served.terminate()
            served.wait()
            log.close()

    def interop(self, other):
        """Each program after the other on one folder: the state one recorded is the state the other reads."""
        f = self.fixture("i", project="folder:\n  idle_reap_hours: 0\n")
        f.record("o")
        f.mount(other, "o")
        mnt = f.folders / "o" / "p"
        self.shapes(mnt)
        for n, (writer, reader) in enumerate(((other, self.binary), (self.binary, other)), 1):
            (mnt / "f\u00ef\x01\"").write_text(str(n))
            for who in (writer, reader):
                r = f.run(who, "folder", "-op", "tick", "-id", "o", "-json")
                if r.returncode != 0:
                    raise SystemExit("record_overlay_snapshot: interop: %s: %s" % (who, r.stderr))
            snap = f.load("o")["snapshot"]
            if pathlib.Path(snap["dir"]).name != str(n):
                raise SystemExit("record_overlay_snapshot: interop: %s took a snapshot of an upper whose state %s recorded: %s" % (reader, writer, snap))
        print("interop: each program reads the state the other recorded")


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--out", type=pathlib.Path, required=True)
    a.add_argument("--golden", type=pathlib.Path, required=True)
    a.add_argument("--binary", type=pathlib.Path)
    a.add_argument("--expected", type=pathlib.Path)
    a = a.parse_args()
    out = a.out.resolve()
    if out.exists():
        subprocess.run(["chmod", "-R", "u+rwx", str(out)])
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    fuse = pathlib.Path(os.environ.get("WS_FUSE_BIN") or scratch_paths.fork_binary(REPO)).resolve()
    go = out / "workspaced-go"
    subprocess.run(["go", "build", "-buildvcs=false", "-o", str(go), "./cmd/workspaced"], cwd=REPO, env=os.environ | {"GO111MODULE": "on"}, check=True)
    x = Recorder(a.binary.resolve() if a.binary else go, fuse, out)
    try:
        x.views()
        x.options()
        x.jobs()
        x.answers()
        x.passes()
        x.service()
        if a.binary:
            x.interop(go)
    finally:
        for f in x.fixtures:
            f.stop()
        recorded = "\n".join(x.lines)
        a.golden.write_text(recorded)  # as far as it got
    subprocess.run(["chmod", "-R", "u+rwx", str(out)])
    if a.expected:
        differing, case = [], ""
        got, want = recorded.splitlines(), a.expected.read_text().splitlines()
        for g, w in zip(got, want):
            case = w if w.startswith("[") else case
            if g != w:
                differing.append("%s\n  got  %s\n  want %s" % (case, g, w))
        if len(got) != len(want):
            differing.append("%d lines, want %d" % (len(got), len(want)))
        if differing:
            raise SystemExit("overlay snapshots differ from Go in %d lines:\n%s" % (len(differing), "\n".join(differing)))
        print("overlay snapshots: %d cases equal Go's" % sum(l.startswith("[") for l in got))


if __name__ == "__main__":
    main()

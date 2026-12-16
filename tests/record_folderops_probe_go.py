#!/usr/bin/env python3
"""Record Go `folder -op` lease/recovery-free cases with their state trees.

Derived from the STAGEPASS review probe (probe2.py) and probe3.py. Only cases
whose Go path reaches no unported create/rechain/shadow/tick body are here.
`status` of a record (as `ls` of one) calls folderUnitState, which runs a
transient --user systemd-run unit (folder.go hostCtl). The recover-sock cases
bind a listening socket that never answers the readiness probe.
"""
import argparse, fcntl, json, os, pathlib, re, shutil, signal, socket, subprocess, threading, time

REPO = pathlib.Path(__file__).resolve().parents[1]
PID = os.getpid()
START = int(open(f"/proc/{PID}/stat").read().rsplit(")", 1)[1].split()[19])


def clean(text, fx, binary=None):
    text = text.replace(str(fx), "<fx>")
    if binary is not None:
        text = text.replace(str(binary), "<self>")
        text = text.replace(str(binary.parent), "<bin>")
    text = re.sub(r"time=[^ ]+", "time=<t>", text)
    text = re.sub(r"(-folder-job@[^.]+)\.[0-9a-f]{6}\.service", r"\1.<attempt>.service", text)
    text = re.sub(r"(-folder-ctl@[^.]+)-[0-9a-f]{6}\.service", r"\1-<attempt>.service", text)
    text = re.sub(r"/run/user/[0-9]+", "/run/user/<uid>", text)
    text = re.sub(r'"time":"[^"]+"', '"time":"<t>"', text)
    text = re.sub(r"\b(request|invocation)=[0-9a-f]+", r"\1=<id>", text)
    text = re.sub(r'"(request|invocation)":"[0-9a-f]+"', r'"\1":"<id>"', text)
    text = re.sub(r"\b(pid|holder_pid|holder_uid|by_pid)=[0-9]+", r"\1=<n>", text)
    text = re.sub(r'"(pid|holder_pid|holder_uid|by_pid|start|uid|owner_uid|owner_gid)": ?-?[0-9]+', r'"\1":<n>', text)
    text = re.sub(r"\bpids? [0-9]+(, [0-9]+)*", "pid <n>", text)
    text = re.sub(r"\buid [0-9]+", "uid <n>", text)
    text = re.sub(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(\.\d+)?Z", "<time>", text)
    text = re.sub(r'"renewed": ?[0-9]{15,}', '"renewed":<ns>', text)
    text = re.sub(r'"renewed":"[^"]+"', '"renewed":"<time>"', text)
    text = re.sub(r'idle_hours"?[:=][0-9.eE+-]+', "idle_hours=<f>", text)
    return text


def fixture(fx, project_yaml="version: 1\nproject: p\npath: /source/p\n", lease=None, extra=None,
            record=None, raw_text=None, project_kind="overlay"):
    state = fx / "state"; (state / "folders").mkdir(parents=True)
    (state / "format_version").write_text("1\n")
    (fx / "projects").mkdir()
    (fx / "config.json").write_text(json.dumps({"root": str(fx / "root"), "state": str(state), "view": str(fx / "view"), "projects": str(fx / "projects"), "socket": str(fx / "socket"), "control": str(fx / "control.sock"), "log_file": str(fx / "audit.jsonl"), "log_max_bytes": 1 << 20, "log_keep": 1, "checkpoint_depth": 2, "maintenance_every": 1, "lock_timeout_seconds": 1, "publication_wait_seconds": 1, "sweep_timeout_seconds": 1, "reap_interval_seconds": 1, "request_timeout_seconds": 1, "cleanup_timeout_seconds": 1, "readonly_plugin_timeout_seconds": 1, "max_clients": 1, "user_quota": "off", "project_paths": ["/source"], "shadow_root": str(fx / "shadow")}) + "\n")
    (fx / "projects" / "p.json").write_text(json.dumps({"file": project_yaml, "epoch": 1, "down": False, "kind": project_kind}) + "\n")
    rec = {"project": "p", "owner_gid": os.getegid(), "kind": "overlay", "generation": "", "lowers": [], "view": "", "views": 0, "mount": "", "parent": "", "path_in_container": "", "store": "", "max_upper_bytes": 0, "trash_max_bytes": 0, "created": "", "git": None}
    extra_record = record(fx) if callable(record) else (record or {})
    body = raw_text if raw_text is not None else json.dumps(rec | {"id": "leased", "owner_uid": os.geteuid()} | ({"lease": lease} if lease else {}) | extra_record) + "\n"
    (state / "folders" / "leased.json").write_text(body)
    if extra:
        extra(fx, state, rec)


def journal(name, body):
    def make(fx, state, rec):
        (state / "folders" / name).write_text(json.dumps(body(rec)) + "\n")
    return make


def raw(name, text):
    def make(fx, state, rec):
        (state / "folders" / name).write_text(text)
    return make


def trash_regular_file(fx, state, rec):
    (fx / "store").mkdir(parents=True)
    (fx / "store" / "trash").write_text("x")


def create_store_exists_extra(fx, state, rec):
    (fx / "root" / "folders" / "x").mkdir(parents=True)


def git_project_repo_extra(fx, state, rec):
    repo = fx / "projects" / "p.git"
    subprocess.run(["git", "init", "-q", str(repo)], check=True)
    subprocess.run(["git", "-C", str(repo), "config", "user.email", "t@example"], check=True)
    subprocess.run(["git", "-C", str(repo), "config", "user.name", "t"], check=True)
    (repo / "f").write_text("x\n")
    subprocess.run(["git", "-C", str(repo), "add", "f"], check=True)
    env = os.environ | {"GIT_AUTHOR_DATE": "2026-01-01T00:00:00Z", "GIT_COMMITTER_DATE": "2026-01-01T00:00:00Z"}
    subprocess.run(["git", "-C", str(repo), "commit", "-q", "-m", "m"], check=True, env=env)


def quiet_env(fx):
    return {"PATH": str(fx.parent / "quietbin") + ":" + os.environ.get("PATH", "")}


def overlay_snapshot_extra(fx, state, rec):
    (fx / "root" / "snapshots" / "1" / "fs").mkdir(parents=True)
    (fx / "root" / "metadata.db").write_text(json.dumps({
        "version": 1,
        "next": 2,
        "snaps": [{"id": "1", "name": "p.1.dir-1", "parent": "", "kind": "committed",
                   "size": 0, "inodes": 1, "created": 0, "updated": 0}],
    }) + "\n")
    overlay = fx / "projects" / "p.overlay"
    overlay.mkdir()
    (overlay / "versions.json").write_text(
        json.dumps({"versions": [{"n": 1, "key": "p.1.dir-1"}]}) + "\n")


def unit_env(binname):
    def make(fx):
        return {"PATH": str(fx.parent / binname) + ":" + os.environ.get("PATH", ""),
                "FAKE_LOG": str(fx / "fake.log")}
    return make


def source_pack_extra(fx, state, rec):
    repo = fx / "projects" / "p.git"
    repo.parent.mkdir(parents=True, exist_ok=True)
    env = os.environ | {
        "GIT_CONFIG_GLOBAL": "/dev/null", "GIT_CONFIG_SYSTEM": "/dev/null", "GIT_CONFIG_NOSYSTEM": "1",
        "GIT_AUTHOR_NAME": "a", "GIT_AUTHOR_EMAIL": "a@b",
        "GIT_COMMITTER_NAME": "a", "GIT_COMMITTER_EMAIL": "a@b",
        "GIT_AUTHOR_DATE": "1700000000 +0000", "GIT_COMMITTER_DATE": "1700000000 +0000",
    }
    subprocess.run(["git", "init", "-q", "--bare", str(repo)], check=True, env=env)
    seed = fx / "seed.txt"
    seed.write_text("hello\n")
    blob = subprocess.run(["git", "--git-dir", str(repo), "hash-object", "-w", str(seed)],
                          capture_output=True, text=True, check=True, env=env).stdout.strip()
    tree_in = fx / "tree.txt"
    tree_in.write_text("100644 blob " + blob + "\tfile.txt\n")
    tree = subprocess.run(["git", "--git-dir", str(repo), "mktree"], input=tree_in.read_text(),
                          capture_output=True, text=True, check=True, env=env).stdout.strip()
    commit = subprocess.run(["git", "--git-dir", str(repo), "commit-tree", tree, "-m", "c"],
                            capture_output=True, text=True, check=True, env=env).stdout.strip()
    (repo / "refs" / "heads").mkdir(parents=True, exist_ok=True)
    (repo / "refs" / "heads" / "main").write_text(commit + "\n")
    (repo / "HEAD").write_text("ref: refs/heads/main\n")
    (fx / "commit.txt").write_text(commit + "\n")
    pack = subprocess.run(["git", "--git-dir", str(repo), "pack-objects", "--stdout", "--all"],
                          capture_output=True, check=True, env=env).stdout
    (fx / "pack.bin").write_bytes(pack)
    (fx / "root" / "snapshots" / "1" / "fs").mkdir(parents=True)
    (fx / "root" / "metadata.db").write_text(json.dumps({
        "version": 1,
        "next": 2,
        "snaps": [{"id": "1", "name": "p.1.git-" + commit, "parent": "", "kind": "committed",
                   "size": 0, "inodes": 1, "created": 0, "updated": 0}],
    }) + "\n")


def recover_journal_extra(fx, state, rec):
    lower = str(fx / "root" / "snapshots" / "1" / "fs")
    journal_record = {
        "id": "x", "project": "p", "owner_uid": os.geteuid(), "owner_gid": os.getegid(),
        "kind": "overlay", "generation": "p.1.dir-1", "lowers": [lower],
        "view": "folder-x-1", "views": 1,
        "mount": f"/run/{fx.name}-folders/x/p", "parent": f"/run/{fx.name}-folders/x",
        "path_in_container": "/source/p", "store": str(fx / "root" / "folders" / "x"),
        "max_upper_bytes": 536870912, "trash_max_bytes": 1073741824,
        "created": "2026-01-01T00:00:00Z",
        "pending": {"op": "prepare", "base": "p.1.dir-1"}, "git": None,
    }
    (state / "folders" / "x.create").write_text(json.dumps(journal_record, separators=(",", ":")) + "\n")
    saved = dict(journal_record)
    saved.pop("pending")
    (state / "folders" / "x.json").write_text(json.dumps(saved, indent=1) + "\n")


def snapshot(fx):
    out = []
    for p in sorted((fx / "state").rglob("*")):
        rel = p.relative_to(fx)
        bare = p.is_dir() or rel.parts[-2:-1] in (("locks",), (".reserve",))
        out.append(f"{rel}{'/' if p.is_dir() else ''}" + ("" if bare else " " + p.read_text().strip()))
    return "\n".join(out)


def run(binary, fx, cmd, env, hold=None, silent_socket=False):
    held = None
    if hold:
        (fx / "state" / "locks").mkdir(exist_ok=True)
        held = open(fx / "state" / "locks" / hold, "a+")
        fcntl.flock(held, fcntl.LOCK_EX)
    server = None
    ready_stop = None
    ready_thread = None
    if silent_socket == "ready":
        server = socket.socket(socket.AF_UNIX)
        server.bind(str(fx / "socket"))
        server.listen(8)
        server.settimeout(0.1)
        ready_stop = threading.Event()

        def serve_readiness():
            while not ready_stop.is_set():
                try:
                    conn, _ = server.accept()
                except socket.timeout:
                    continue
                except OSError:
                    break
                try:
                    data = b""
                    while not data.endswith(b"\n"):
                        chunk = conn.recv(64)
                        if not chunk:
                            break
                        data += chunk
                    if data.startswith(b"stat"):
                        conn.sendall(b"notfound\n")
                except OSError:
                    pass
                finally:
                    conn.close()

        ready_thread = threading.Thread(target=serve_readiness, daemon=True)
        ready_thread.start()
    elif silent_socket:
        server = socket.socket(socket.AF_UNIX)
        server.bind(str(fx / "socket"))
        server.listen(8)
    pack_file = None
    resolved_cmd = []
    for arg in cmd:
        if arg == "@COMMIT@":
            resolved_cmd.append((fx / "commit.txt").read_text().strip())
        elif arg == "@OBJECTS_FD@":
            if pack_file is None:
                pack_file = open(fx / "pack.bin", "rb")
            resolved_cmd.append(str(pack_file.fileno()))
        else:
            resolved_cmd.append(arg)
    pass_fds = (pack_file.fileno(),) if pack_file is not None else ()
    r = subprocess.run([str(binary), "folder", "-config", str(fx / "config.json"), *resolved_cmd], cwd=REPO, env=os.environ | {"GO111MODULE": "on"} | env, text=True, capture_output=True, timeout=30, pass_fds=pass_fds)
    if pack_file is not None:
        pack_file.close()
    if ready_stop is not None:
        ready_stop.set()
    if server:
        server.close()
    if ready_thread is not None:
        ready_thread.join(timeout=1)
    if held:
        held.close()
    audit = (fx / "audit.jsonl").read_text() if (fx / "audit.jsonl").exists() else ""
    calls_line = ""
    if env.get("FAKE_LOG"):
        log = pathlib.Path(env["FAKE_LOG"])
        calls_line = f"calls={clean(log.read_text() if log.exists() else '', fx, binary)!r}\n"
    return f"exit={r.returncode}\nstdout={clean(r.stdout, fx, binary)!r}\nstderr={clean(r.stderr, fx, binary)!r}\naudit={clean(audit, fx, binary)!r}\n" + calls_line + f"disk:\n{clean(snapshot(fx), fx, binary)}\n"


def run_term(binary, fx, cmd, env, fake):
    log = fx / "fake.log"
    started = fx / "job.started"
    full = os.environ | {"GO111MODULE": "on"} | env
    full["PATH"] = str(fake) + ":" + full.get("PATH", "")
    full["FAKE_LOG"] = str(log)
    full["FAKE_JOB_STARTED"] = str(started)
    full["FAKE_SLEEP"] = "1"
    pr = subprocess.Popen([str(binary), "folder", "-config", str(fx / "config.json"), *cmd], cwd=REPO, env=full, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    deadline = time.time() + 60
    while not started.exists() and pr.poll() is None and time.time() < deadline:
        time.sleep(0.01)
    if pr.poll() is None:
        pr.send_signal(signal.SIGTERM)
    out, err = pr.communicate(timeout=60)
    audit = (fx / "audit.jsonl").read_text() if (fx / "audit.jsonl").exists() else ""
    calls = log.read_text() if log.exists() else ""
    return f"exit={pr.returncode}\nstdout={clean(out, fx, binary)!r}\nstderr={clean(err, fx, binary)!r}\naudit={clean(audit, fx, binary)!r}\ncalls={clean(calls, fx, binary)!r}\ndisk:\n{clean(snapshot(fx), fx, binary)}\n"


live = {"pid": PID, "start": START, "uid": os.geteuid(), "label": "h", "at": "2026-12-16T00:00:00Z", "renewed": time.time_ns()}


def tick_pending_extra(fx, state, rec):
    (state / "folders" / "leased.json").write_text(
        json.dumps(rec | {"id": "leased", "owner_uid": os.geteuid(), "pending": {"op": "remove"}}) + "\n")


def shadow_no_repo_extra(fx, state, rec):
    store = fx / "root" / "folders" / "leased"
    (store / "upper").mkdir(parents=True)
    (state / "folders" / "leased.json").write_text(
        json.dumps(rec | {"id": "leased", "owner_uid": os.geteuid(), "kind": "git",
                          "store": str(store), "git": {}}) + "\n")


EUID = os.geteuid()


def gitrec(store_upper=True, repo=True, symlink=False, shadow_stamp=None, lowers=(), pending=None, lease=None,
           lost=None, files=0, kind="git"):
    def make(fx, state, rec):
        store = fx / "root" / "folders" / "leased"
        store.mkdir(parents=True, exist_ok=True)
        if store_upper:
            (store / "upper").mkdir(exist_ok=True)
            for i in range(files):
                (store / "upper" / f"f{i}").write_text("dirty\n")
        g = {}
        if repo:
            r = store / "repo"
            subprocess.run(["git", "init", "-q", str(r)], check=True)
            if symlink:
                os.symlink("/etc", r / "evil")
            g = {"repo": str(r), "empty_hooks": str(store / "hooks")}
            if shadow_stamp is not None:
                g["shadow"] = {"commit": "c0ffee", "taken": "t", "checked": "x", "stamp": shadow_stamp,
                               "clean": True}
        body = rec | {"id": "leased", "owner_uid": EUID, "kind": kind, "store": str(store),
                      "git": g if kind == "git" else None, "lowers": list(lowers)}
        if pending:
            body["pending"] = pending
        if lease:
            body["lease"] = lease
        if lost:
            body["lost"] = lost
        (state / "folders" / "leased.json").write_text(json.dumps(body) + "\n")
    return make


def both(*fs):
    def make(fx, state, rec):
        for f in fs:
            f(fx, state, rec)
    return make


def cfg_patch(**kv):
    def make(fx, state, rec):
        c = json.loads((fx / "config.json").read_text())
        c.update(kv)
        (fx / "config.json").write_text(json.dumps(c) + "\n")
    return make


TINY = "version: 1\nproject: p\npath: /source/p\nfolder:\n  idle_reap_hours: 0.0000001\n"
BADSIZE = "version: 1\nproject: p\npath: /source/p\nfolder:\n  max_upper_bytes: lots\n  trash_max_bytes: 3MiB\n"


CASES = [
    ("lease-json-renewed", ["-op", "lease", "-id", "leased", "-pid", str(PID), "-json"], {}, {}, None, False),
    ("lease-prev-dead", ["-op", "lease", "-id", "leased", "-pid", str(PID)], {}, {"lease": live | {"pid": 999999999}}, None, False),
    ("hostprocs-empty", ["-op", "lease", "-id", "leased", "-pid", str(PID)], {"BUILD_SNAPSHOTTER_HOST_PROCS": ""}, {}, None, False),
    ("idle-0-never-expires", ["-op", "lease", "-id", "leased", "-pid", str(os.getppid())], {}, {"lease": live | {"renewed": 1}, "project_yaml": "version: 1\nproject: p\npath: /source/p\nfolder:\n  lease_idle_seconds: 0\n"}, None, False),
    ("lock-busy-lease", ["-op", "lease", "-id", "leased", "-pid", str(PID)], {}, {}, "folder-leased", False),
    ("status-leased", ["-op", "status", "-id", "leased"], {}, {}, None, False),
    ("status-trash-file", ["-op", "status", "-id", "leased"], {}, {"record": lambda fx: {"store": str(fx / "store")}, "extra": trash_regular_file}, None, False),
    ("status-owner-mismatch-idfield", ["-op", "status", "-id", "leased"], {"BUILD_SNAPSHOTTER_PEER_PID": str(PID), "BUILD_SNAPSHOTTER_PEER_UID": str(os.geteuid() + 1)}, {"record": {"id": "other", "owner_uid": 4242}}, None, False),
    ("status-unknown-kind", ["-op", "status", "-id", "leased"], {}, {"record": lambda fx: {"store": str(fx / "store"), "kind": "cache", "zzz": 1}}, None, False),
    ("status-malformed-garbage", ["-op", "status", "-id", "leased"], {}, {"raw_text": "garbage\n"}, None, False),
    ("status-malformed-type", ["-op", "status", "-id", "leased"], {}, {"raw_text": json.dumps({"id": "leased", "owner_uid": "zero", "kind": "overlay"}) + "\n"}, None, False),
    ("status-malformed-empty", ["-op", "status", "-id", "leased"], {}, {"raw_text": ""}, None, False),
    ("status-malformed-top-array", ["-op", "status", "-id", "leased"], {}, {"raw_text": "[]\n"}, None, False),
    ("status-malformed-nested", ["-op", "status", "-id", "leased"], {}, {"raw_text": '{"id":"leased","owner_uid":1000,"kind":"overlay","git":{"repo":1}}\n'}, None, False),
    ("status-malformed-uint64", ["-op", "status", "-id", "leased"], {}, {"raw_text": '{"id":"leased","owner_uid":1000,"kind":"overlay","max_upper_bytes":-1}\n'}, None, False),
    ("status-order-probe", ["-op", "status", "-id", "leased"], lambda fx: {"PATH": str(fx.parent / "fakebin") + ":" + os.environ.get("PATH", ""), "FAKE_LOG": str(fx / "fake.log")}, {"record": lambda fx: {"store": str(fx / "store")}, "extra": trash_regular_file}, None, False),
    ("op-absent", ["-id", "leased"], {}, {}, None, False),
    ("unlease-dead-holder-peer", ["-op", "unlease", "-id", "leased"], {"BUILD_SNAPSHOTTER_PEER_PID": str(PID), "BUILD_SNAPSHOTTER_PEER_UID": str(os.geteuid())}, {"lease": live | {"pid": 999999999}}, None, False),
    ("lease-pid-zero", ["-op", "lease", "-id", "leased", "-pid", "0"], {}, {}, None, False),
    ("create-no-project", ["-op", "create", "-id", "x"], {}, {}, None, False),
    ("create-pathless", ["-op", "create", "-project", "p", "-id", "x"], {}, {"project_yaml": "version: 1\nproject: p\n"}, None, False),
    ("create-missing-project", ["-op", "create", "-project", "missing", "-id", "x"], {}, {}, None, False),
    ("create-bad-id", ["-op", "create", "-project", "p", "-id", "Bad_Name"], {}, {}, None, False),
    ("create-exists", ["-op", "create", "-project", "p", "-id", "leased"], {}, {}, None, False),
    ("create-lock-busy", ["-op", "create", "-project", "p", "-id", "leased"], {}, {}, "folder-leased", False),
    ("create-bad-kind", ["-op", "create", "-project", "p", "-id", "x"], {}, {"project_kind": "cache"}, None, False),
    ("create-bad-work-rule", ["-op", "create", "-project", "p", "-id", "x"], {}, {"project_yaml": "version: 1\nproject: p\npath: /source/p\nfolder:\n  ignored_work:\n    - \"a,b\"\n"}, None, False),
    ("create-invalid-size", ["-op", "create", "-project", "p", "-id", "x"], unit_env("activebin"), {"project_yaml": BADSIZE, "extra": both(overlay_snapshot_extra, cfg_patch(user_quota="required", default_worktree_reservation_bytes=1 << 20))}, None, "ready"),
    ("create-no-socket", ["-op", "create", "-project", "p", "-id", "x"], {}, {}, None, False),
    ("create-store-exists", ["-op", "create", "-project", "p", "-id", "x"], {}, {"extra": create_store_exists_extra}, None, False),
    ("create-overlay-base-flag", ["-op", "create", "-project", "p", "-id", "x", "-base", "a" * 40], lambda fx: {"PATH": str(fx.parent / "quietbin") + ":" + os.environ.get("PATH", "")}, {}, None, "ready"),
    ("create-overlay-no-version", ["-op", "create", "-project", "p", "-id", "x"], lambda fx: {"PATH": str(fx.parent / "quietbin") + ":" + os.environ.get("PATH", "")}, {}, None, "ready"),
    ("create-git-no-published", ["-op", "create", "-project", "p", "-id", "x"], quiet_env, {"project_kind": "git"}, None, "ready"),
    ("create-git-base-not-commit", ["-op", "create", "-project", "p", "-id", "x", "-base", "a" * 40], quiet_env, {"project_kind": "git", "extra": git_project_repo_extra}, None, "ready"),
    ("create-git-objects-no-base", ["-op", "create", "-project", "p", "-id", "x", "-objects-fd", "@OBJECTS_FD@"], unit_env("activebin"), {"project_kind": "git", "extra": source_pack_extra}, None, "ready"),
    ("create-overlay-active", ["-op", "create", "-project", "p", "-id", "x"], unit_env("activebin"), {"extra": overlay_snapshot_extra}, None, "ready"),
    ("create-overlay-mount-fail", ["-op", "create", "-project", "p", "-id", "x"], unit_env("failbin"), {"extra": overlay_snapshot_extra}, None, "ready"),
    ("create-overlay-undo-fail", ["-op", "create", "-project", "p", "-id", "x"], unit_env("stopfailbin"), {"extra": overlay_snapshot_extra}, None, "ready"),
    ("recover-created-journal", ["-op", "recover"], unit_env("failbin"), {"extra": recover_journal_extra}, None, "ready"),
    ("create-git-source-pack", ["-op", "create", "-project", "p", "-id", "x", "-base", "@COMMIT@", "-objects-fd", "@OBJECTS_FD@"], unit_env("activebin"), {"project_kind": "git", "extra": source_pack_extra}, None, "ready"),
    ("recover-sock", ["-op", "recover"], {}, {"extra": journal("x.create", lambda r: r | {"id": "x", "owner_uid": os.geteuid()})}, None, True),
    ("recover-sock-busy", ["-op", "recover"], {}, {"extra": journal("x.create", lambda r: r | {"id": "x", "owner_uid": os.geteuid()})}, "folder-x", True),
    ("recover-sock-bad", ["-op", "recover"], {}, {"extra": journal("x.create", lambda r: "garbage")}, None, True),
    ("remove-garbage", ["-op", "recover"], {}, {"extra": raw("x.remove", "garbage\n")}, None, False),
    ("restore-garbage", ["-op", "recover"], {}, {"extra": raw("leased.restore", "garbage\n")}, None, False),
    ("restore-array", ["-op", "recover"], {}, {"extra": raw("leased.restore", "[]\n")}, None, False),
    ("restore-no-record", ["-op", "recover"], {}, {"extra": raw("z.restore", '{"why":"w"}\n')}, None, False),
    ("recover-id-nojournal", ["-op", "recover", "-id", "leased"], {}, {}, None, False),
    ("recover-id-other", ["-op", "recover", "-id", "q"], {}, {"extra": raw("x.remove", "garbage\n")}, None, False),
    ("rechain-garbage", ["-op", "recover"], {}, {"extra": raw("leased.rechain", "garbage\n")}, None, False),
    ("rechain-garbage-id", ["-op", "recover", "-id", "leased"], {}, {"extra": raw("leased.rechain", "garbage\n")}, None, False),
    ("two-bad", ["-op", "recover"], {}, {"extra": lambda fx, state, rec: (
        raw("a.remove", "garbage\n")(fx, state, rec), raw("b.restore", "{}\n")(fx, state, rec))}, None, False),
    ("busy-release", ["-op", "release", "-id", "leased"], {}, {}, "folder-leased", False),
    ("tick-pending", ["-op", "tick"], {}, {"extra": tick_pending_extra}, None, False),
    ("tick-busy", ["-op", "tick", "-json"], {}, {}, "folder-leased", False),
    ("tick-no-upper", ["-op", "tick"], {}, {}, None, False),
    ("tick-none-json", ["-op", "tick", "-id", "q", "-json"], {}, {}, None, False),
    ("tick-no-repo", ["-op", "tick", "-json"], {}, {"extra": shadow_no_repo_extra}, None, False),
    ("shadow-missing", ["-op", "shadow", "-id", "missing"], {}, {}, None, False),
    ("shadow-no-upper", ["-op", "shadow", "-id", "leased"], {}, {}, None, False),
    ("shadow-no-repo", ["-op", "shadow", "-id", "leased"], {}, {"extra": shadow_no_repo_extra}, None, False),
    ("t-joblock-deferred", ["-op", "tick"], {}, {"extra": gitrec()}, "job-leased", False),
    ("t-pending-shadow-joblock", ["-op", "tick"], {}, {"extra": gitrec(pending={"op": "shadow"})}, "job-leased", False),
    ("t-lease-tiny-hours", ["-op", "tick", "-json"], {}, {"project_yaml": TINY,
        "extra": gitrec(shadow_stamp=9000000000000000000, lease=live)}, "job-leased", False),
    ("t-lost-upper-git", ["-op", "tick"], {}, {"extra": gitrec(store_upper=False)}, "job-leased", False),
    ("t-lost-lower", ["-op", "tick"], {}, {"extra": gitrec(lowers=["/nonexistent/lower"])}, "job-leased", False),
    ("s-leased", ["-op", "shadow", "-id", "leased"], {}, {"extra": gitrec(lease=live)}, "job-leased", False),
    ("s-pending", ["-op", "shadow", "-id", "leased"], {}, {"extra": gitrec(pending={"op": "remove"})}, "job-leased", False),
    ("s-dirty", ["-op", "shadow", "-id", "leased"], {}, {"extra": gitrec(files=3)}, "job-leased", False),
    ("s-json", ["-op", "shadow", "-id", "leased", "-json"], {}, {"extra": gitrec()}, "job-leased", False),
    ("s-symlink", ["-op", "shadow", "-id", "leased"], {}, {"extra": gitrec(symlink=True)}, None, False),
    ("s-bad-record", ["-op", "shadow", "-id", "leased"], {}, {"extra": raw("leased.json", "garbage\n")}, None, False),
]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", type=pathlib.Path, required=True)
    parser.add_argument("--golden", type=pathlib.Path, required=True)
    parser.add_argument("--binary", type=pathlib.Path)
    parser.add_argument("--expected", type=pathlib.Path)
    parser.add_argument("--fuse", type=pathlib.Path)
    args = parser.parse_args()
    out = args.out.resolve()
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    if args.binary:
        binary = args.binary.resolve()
    else:
        binary = out / "workspaced"
        subprocess.run(["go", "build", "-o", str(binary), "./cmd/workspaced"], cwd=REPO, env=os.environ | {"GO111MODULE": "on"}, check=True)
    fuse = args.fuse
    if fuse is None:
        try:
            from scratch_paths import fork_binary
            fuse = pathlib.Path(fork_binary())
        except Exception:
            fuse = None
    remove_journal = json.dumps({"id": "leased", "project": "p", "owner_uid": os.geteuid(),
                                 "kind": "overlay", "view": "v1"}) + "\n"
    def remove_valid_extra(fx, state, rec):
        (state / "folders" / "leased.remove").write_text(remove_journal)
    def remove_valid_fuse_extra(fx, state, rec):
        c = json.loads((fx / "config.json").read_text())
        c["fuse_overlayfs"] = str(fuse)
        (fx / "config.json").write_text(json.dumps(c) + "\n")
        (state / "folders" / "leased.remove").write_text(remove_journal)
    cases = list(CASES) + [
        ("remove-valid", ["-op", "recover"], {}, {"extra": remove_valid_extra}, None, False),
        ("remove-valid-fuse", ["-op", "recover"], {}, {"extra": remove_valid_fuse_extra}, None, False),
    ]
    lines = []
    # probe7's term-while-waiting: a fake systemd-run keeps the job unit
    # running until the folder command receives SIGTERM and stops it through
    # hostCtl's folder-ctl unit. The marker removes any timing dependence.
    # status-order-probe reuses it with FAKE_JOB_STARTED unset: its log shows
    # folderView's hostCtl ran before trashEntries failed.
    fake = out / "fakebin"
    fake.mkdir()
    (fake / "systemd-run").write_text("""#!/bin/sh
echo "$@" >> "$FAKE_LOG"
case "$*" in
*"/usr/bin/systemctl"*)
  if [ -e "$FAKE_JOB_STARTED" ]; then echo "fake job stopped" >&2; exit 143; fi
  exit 0 ;;
*-folder-job@*)
  touch "$FAKE_JOB_STARTED"; sleep "$FAKE_SLEEP"; echo "fake job stopped" >&2; exit 143 ;;
esac
exit 0
""")
    os.chmod(fake / "systemd-run", 0o755)
    quiet = out / "quietbin"
    quiet.mkdir()
    (quiet / "systemd-run").write_text("#!/bin/sh\nexit 0\n")
    os.chmod(quiet / "systemd-run", 0o755)
    active = out / "activebin"
    active.mkdir()
    (active / "systemd-run").write_text("""#!/bin/sh
echo "$@" >> "$FAKE_LOG"
case "$*" in
*"/usr/bin/systemctl"*)
  case "$*" in *"is-active"*) echo active ;; esac
  exit 0 ;;
*-folder-job@*) echo '{"mode":"prepare","written":[]}'; exit 0 ;;
esac
exit 0
""")
    os.chmod(active / "systemd-run", 0o755)
    failing = out / "failbin"
    failing.mkdir()
    (failing / "systemd-run").write_text("""#!/bin/sh
echo "$@" >> "$FAKE_LOG"
case "$*" in
*"/usr/bin/systemctl"*) exit 0 ;;
*folder-mount*) echo "fake mount failed" >&2; exit 1 ;;
*-folder-job@*) echo '{"mode":"prepare","written":[]}'; exit 0 ;;
esac
exit 0
""")
    os.chmod(failing / "systemd-run", 0o755)
    stopfail = out / "stopfailbin"
    stopfail.mkdir()
    (stopfail / "systemd-run").write_text("""#!/bin/sh
echo "$@" >> "$FAKE_LOG"
case "$*" in
*"/usr/bin/systemctl"*)
  case "$*" in *"is-active"*) exit 0 ;; esac
  echo "fake stop refused" >&2; exit 1 ;;
*folder-mount*) echo "fake mount failed" >&2; exit 1 ;;
*-folder-job@*) echo '{"mode":"prepare","written":[]}'; exit 0 ;;
esac
exit 0
""")
    os.chmod(stopfail / "systemd-run", 0o755)
    for name, cmd, env, opts, hold, silent in cases:
        fx = out / name
        fx.mkdir()
        fixture(fx, **opts)
        resolved_env = env(fx) if callable(env) else env
        lines.append(f"[{name}]\n" + run(binary, fx, cmd, resolved_env, hold, silent))
    fx = out / "term-while-waiting"
    fx.mkdir()
    fixture(fx, extra=remove_valid_extra)
    lines.append("[term-while-waiting]\n" + run_term(binary, fx, ["-op", "recover"], {}, fake))
    recorded = "\n".join(lines)
    args.golden.write_text(recorded)
    if args.expected is not None:
        expected = args.expected.read_text()
        if recorded != expected:
            for number, (got, want) in enumerate(zip(recorded.splitlines(), expected.splitlines()), 1):
                if got != want:
                    raise SystemExit(f"folderops probe differs at line {number}: got {got!r}; want {want!r}")
            raise SystemExit(f"folderops probe line count differs: got {len(recorded.splitlines())}; want {len(expected.splitlines())}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

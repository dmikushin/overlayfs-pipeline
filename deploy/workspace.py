#!/usr/bin/env python3
"""Workspace containers over named base volumes of the overlayfs-pipeline service.

usage: workspace.py volume create NAME DIRECTORY
       workspace.py cache create NAME SOCKET
       workspace.py cache rm NAME
       workspace.py up -f FILE --name NAME
       workspace.py down NAME
       workspace.py ps

A named base volume is a project of the service: `volume create` imports HEAD of the Git checkout
DIRECTORY with the existing `up --source` path (compose.go), so the service checks the tree out into
its source snapshot. No project code runs. The volume's build path is <volume root>/NAME (the
service needs a path under its project_paths; the root comes from --volume-root or
$WORKSPACE_VOLUME_ROOT).

A container is a native bubblewrap configuration (bwrap.parse_config / bwrap.spawn_config) with one
extra key, `volumes: [{name, target}]`, that this tool removes before passing the remainder to the
module unchanged. Each attachment is a folder of the service (folder.go): a private, persistent
upper over the volume's snapshot, owned by the calling uid, with the deterministic id
w<sha256(uid, container, volume)[:20]>. The folder outlives `down`; the next `up` of the same
container reattaches the same upper. Two containers never share a writable layer.

`up` reserves the container's identity (its record, under an exclusive lock) and its attachments
(folders created, then leased) BEFORE anything of the container runs; the container runs as the
caller, in the caller's own systemd user manager (unit overlayfs-workspace-NAME.service), whose main
process is this file's `bridge`: it waits for `up` to lease the folders on its pid, binds each
folder's mount at its target after the native options, spawns the sandbox and reports READY. A
failed start is undone: the unit is stopped and waited for, the leases dropped, folders created by
this attempt released, and a record made by this attempt removed. `down` stops the unit and waits
for its exit before the leases are dropped; uppers are kept.

A named cache is a Unix socket of a shared cache service that the operator runs outside Workspace
(for instance a Redis-compatible server listening only on that socket). `cache create` records an
operator-approved socket under a name for the caller: its resolved path and its inode. It refuses the
storage service's control socket (the configured $BUILD_SNAPSHOTTER_CONTROL and the default), also
through another path to the same socket. A container file names the cache in a second extra key,
`caches: [{name, target}]`, and the bridge binds that one socket at the target, so every container
naming the cache reaches the same service, while the service's directory and database files stay
outside the container. The bind is read-only only in that the target cannot be replaced: connecting
to a socket ignores the read-only mount, so a container has every right the service grants its
clients. All containers naming one cache are one writable trust domain. Workspace does not start,
stop or configure the cache service; `down` of one container leaves it to the others.

Nothing here runs as the service's uid: native options are applied with the caller's credentials.
"""
import argparse
import hashlib
import json
import os
import re
import select
import shutil
import signal
import socket
import threading
import subprocess
import sys
import time


NAME = re.compile(r"^[a-z0-9][a-z0-9-]{0,47}$")   # container names (a unit name part)
VOLUME = re.compile(r"^[a-z0-9][a-z0-9-]{0,63}$")  # volume names = project names (project.go projectName)
UNIT_PREFIX = "overlayfs-workspace-"


def die(msg):
    raise SystemExit("workspace: " + msg)


# ------------------------------------------------------------------ taken from the retired launcher
# (deploy/agent_sandbox.py at 5348a13): the folder API, the lease (design S5), the module import,
# the sandbox's run.
class Lease:
    """`sandbox holds folder`: the service records the lease (`folder lease ID --pid PID --json`), with
    the launcher's pid as the holder, before the sandbox starts; a thread renews it at a third of
    the lease's idle_seconds while the launcher lives, and `folder unlease` gives it up when the
    sandbox has ended. A launcher killed outright needs no cleanup: the service treats a lease
    whose holder pid is gone as free. A lease held by another live launcher is refused by the
    service, naming the holder."""

    def __init__(self, client, folder_id):
        self.client = client
        self.folder_id = folder_id
        self.held = False
        self.stop = threading.Event()
        self.renewer = None
        self.label = "workspace@" + socket.gethostname()[:100]

    def _call(self, op):
        return subprocess.run([self.client, "folder", op, self.folder_id, "--pid", str(os.getpid())]
                              + (["--label", self.label, "--json"] if op == "lease" else []), capture_output=True, text=True)

    def acquire(self):
        p = self._call("lease")
        if p.returncode != 0:
            raise SystemExit("workspace: folder %s: lease refused (exit %d): %s. One sandbox per folder: "
                             "refusing a second one" % (self.folder_id, p.returncode, p.stderr.strip()[-1000:]))
        lease = json.loads(p.stdout).get("lease") or {}
        self.held = True
        idle = float(lease.get("idle_seconds") or 0)
        if idle > 0:
            self.renewer = threading.Thread(target=self._renew, args=(max(idle / 3, 0.5),), daemon=True)
            self.renewer.start()

    def _renew(self, every):
        while not self.stop.wait(every):
            p = self._call("lease")
            if p.returncode != 0:
                print("workspace: folder %s: lease renewal failed (exit %d): %s" % (
                    self.folder_id, p.returncode, p.stderr.strip()[-500:]), file=sys.stderr)

    def release(self):
        if not self.held:
            return
        self.stop.set()
        if self.renewer is not None:
            self.renewer.join()
        self.held = False
        p = self._call("unlease")
        if p.returncode != 0:
            print("workspace: folder %s: unlease failed (exit %d): %s" % (
                self.folder_id, p.returncode, p.stderr.strip()[-500:]), file=sys.stderr)


def service(client, *args):
    """Run `CLIENT folder ARGS` (the folder JSON API) and parse its one JSON object."""
    p = subprocess.run([client, "folder"] + list(args), capture_output=True, text=True)
    if p.returncode != 0:
        raise SystemExit("workspace: `%s folder %s` failed (exit %d): %s" % (
            client, " ".join(args), p.returncode, p.stderr.strip()[-2000:]))
    try:
        return json.loads(p.stdout)
    except ValueError:
        raise SystemExit("workspace: `%s folder %s` printed no JSON: %r" % (client, " ".join(args), p.stdout[-500:]))


STOP_SIGNALS = (signal.SIGTERM, signal.SIGHUP)


BWRAP_MODULE_NAMES = ("bwrap", "_bwrap")



def import_bwrap(path, debug=False):
    """The bubblewrap Python module from PATH, under either of its names: `bwrap` (the package of
    the current build, bwrap/__init__.py + bwrap/_bwrap.so, or an older flat bwrap.so) or `_bwrap`
    (the bare extension of the current build, _bwrap.so, as installed flat beside libbwrap.so.0)."""
    import importlib
    sys.path.insert(0, path)
    for name in BWRAP_MODULE_NAMES:
        try:
            mod = importlib.import_module(name)
        except ModuleNotFoundError as e:
            if e.name != name:
                raise
            continue
        if debug:
            print("workspace: imported the bubblewrap module as %s from %s" % (name, getattr(mod, "__file__", "?")), file=sys.stderr)
        return mod
    raise SystemExit("workspace: no bubblewrap Python module named %s in %s (--bwrap-python / BWRAP_PYTHON)"
                     % (" or ".join(BWRAP_MODULE_NAMES), path))


def run_sandbox(bwrap, command, opts, gate=None, *, config=None):
    """Spawn the sandbox and wait for it; the caller gives the lease up. A stop signal terminates
    the sandbox's supervisor (the PID namespace takes everything inside with it) and waits for it,
    so the sandbox is gone when the launcher exits; the exit status is then 128 + the signal."""
    stopped = []
    sb = None

    def stop(signum, _frame):
        stopped.append(signum)
        if sb is not None:
            sb.terminate()

    old = {s: signal.signal(s, stop) for s in STOP_SIGNALS}
    old[signal.SIGINT] = signal.signal(signal.SIGINT, lambda *_: None)
    try:
        sb = bwrap.spawn_config(config) if config is not None else bwrap.spawn(command, opts)
        if gate is not None:
            gate.open()
        if stopped:
            sb.terminate()
        # The wait runs in a thread so the main thread stays in Python code that a signal handler
        # can interrupt (a C-level wait would retry EINTR and never return to the handler).
        result = []
        waiter = threading.Thread(target=lambda: result.append(sb.wait()), daemon=True)
        waiter.start()
        while waiter.is_alive():
            waiter.join(1.0)
        status = result[0] if result else 1
        return 128 + stopped[0] if stopped else status
    finally:
        if sb is not None and sb.poll() is None:
            sb.kill()
            sb.wait()
        for s, h in old.items():
            signal.signal(s, h)


# ------------------------------------------------------------------ paths of the caller
def state_dir():
    base = os.environ.get("XDG_STATE_HOME") or os.path.join(os.path.expanduser("~"), ".local", "state")
    d = os.path.join(base, "overlayfs-pipeline", "workspaces")
    os.makedirs(d, mode=0o700, exist_ok=True)
    return d


def runtime_dir():
    base = os.environ.get("XDG_RUNTIME_DIR") or "/run/user/%d" % os.getuid()
    d = os.path.join(base, "overlayfs-workspace")
    os.makedirs(d, mode=0o700, exist_ok=True)
    return d


def record_path(name):
    return os.path.join(state_dir(), name + ".json")


def unit_of(name):
    return UNIT_PREFIX + name + ".service"


DEFAULT_CONTROL = "/run/overlayfs-pipeline/control.sock"   # cmd/workspace/daemon.go defaultControl


def control_sockets():
    """The storage service's control sockets a cache must never be: the configured one and the default."""
    return [p for p in (os.environ.get("BUILD_SNAPSHOTTER_CONTROL"), DEFAULT_CONTROL) if p]


def refuse_control(sock, st, where):
    """Refuse SOCK if it is a control socket: by resolved path, or by inode when the caller can stat it
    (a symlink, bind mount or hard link is another path to the same socket)."""
    real = os.path.realpath(sock)
    for control in control_sockets():
        same = os.path.realpath(control) == real
        if not same:
            try:
                c = os.stat(control)
                same = (c.st_dev, c.st_ino) == (st.st_dev, st.st_ino)
            except OSError:
                pass
        if same:
            die("%s: %s is the storage service's control socket %s; a cache must be a separate service's socket"
                % (where, sock, control))


def cache_path(name):
    base = os.environ.get("XDG_STATE_HOME") or os.path.join(os.path.expanduser("~"), ".local", "state")
    d = os.path.join(base, "overlayfs-pipeline", "caches")
    os.makedirs(d, mode=0o700, exist_ok=True)
    return os.path.join(d, name + ".json")


def stat_socket(sock, where):
    import stat
    try:
        st = os.stat(sock)
    except OSError as exc:
        die("%s: socket %s is unavailable: %s" % (where, sock, exc))
    if not stat.S_ISSOCK(st.st_mode):
        die("%s: %s is not a Unix socket" % (where, sock))
    refuse_control(sock, st, where)
    return st


def cache_socket(name, where):
    """The resolved socket path recorded for the named cache. It must still be the same socket (inode)
    that `cache create` recorded, and not a control socket."""
    try:
        with open(cache_path(name)) as f:
            rec = json.load(f)
    except FileNotFoundError:
        die("%s: cache %s does not exist (workspace cache create)" % (where, name))
    sock = rec["socket"]
    st = stat_socket(sock, "%s: cache %s" % (where, name))
    if os.path.realpath(sock) != sock or [st.st_dev, st.st_ino] != rec.get("inode"):
        die("%s: cache %s: %s is no longer the socket recorded by cache create; create the cache again"
            % (where, name, sock))
    return sock


def folder_id(name, volume):
    h = hashlib.sha256(("%d\0%s\0%s" % (os.getuid(), name, volume)).encode()).hexdigest()
    return "w" + h[:20]


class Locked:
    """The container's record lock (flock on NAME.lock): up and down of one name never interleave."""

    def __init__(self, name):
        import fcntl
        self.fd = os.open(os.path.join(state_dir(), name + ".lock"), os.O_RDWR | os.O_CREAT | os.O_CLOEXEC, 0o600)
        try:
            fcntl.flock(self.fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            os.close(self.fd)
            die("container %s: another workspace up/down holds its lock" % name)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        os.close(self.fd)


def load_record(name):
    try:
        with open(record_path(name)) as f:
            return json.load(f)
    except FileNotFoundError:
        return None


def save_record(rec):
    path = record_path(rec["name"])
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(rec, f, indent=1)
        f.write("\n")
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


# ------------------------------------------------------------------ the caller's user manager
def user_env():
    env = dict(os.environ)
    run = "/run/user/%d" % os.getuid()
    env.setdefault("XDG_RUNTIME_DIR", run)
    env.setdefault("DBUS_SESSION_BUS_ADDRESS", "unix:path=%s/bus" % env["XDG_RUNTIME_DIR"])
    return env


def systemctl(*args, check=False):
    p = subprocess.run(["systemctl", "--user"] + list(args), capture_output=True, text=True, env=user_env())
    if check and p.returncode != 0:
        die("systemctl --user %s failed (exit %d): %s" % (" ".join(args), p.returncode, p.stderr.strip()))
    return p


def unit_show(unit):
    p = systemctl("show", "-p", "ActiveState,SubState,MainPID,Result,ExecMainStatus,LoadState", unit)
    out = dict(line.split("=", 1) for line in p.stdout.splitlines() if "=" in line)
    if p.returncode != 0 and out.get("LoadState") != "not-found":
        die("cannot inspect unit %s: systemctl exited %d: %s" % (unit, p.returncode, p.stderr.strip()))
    if out.get("LoadState") != "not-found" and not out.get("ActiveState"):
        die("cannot inspect unit %s: systemctl returned no ActiveState" % unit)
    return out


def unit_running(unit):
    return unit_show(unit).get("ActiveState") in ("active", "activating", "deactivating", "reloading")


def stop_unit(unit):
    """Stop the unit and return once it has exited: `systemctl stop` waits for the stop job; the
    loop then confirms the state, so a detach never happens while the sandbox can still write."""
    result = systemctl("stop", unit)
    st = unit_show(unit)
    if st.get("LoadState") == "not-found" or (
            st.get("ActiveState") in ("inactive", "failed") and st.get("MainPID") == "0"):
        return st
    die("cannot confirm unit %s stopped (state %s, pid %s, stop exit %d): %s" % (
        unit, st.get("ActiveState"), st.get("MainPID"), result.returncode, result.stderr.strip()))


# ------------------------------------------------------------------ the service (folder API)
def client_run(client, *args, check=True):
    p = subprocess.run([client] + list(args), capture_output=True, text=True)
    if check and p.returncode != 0:
        die("`%s %s` failed (exit %d): %s" % (client, " ".join(args), p.returncode, p.stderr.strip()[-2000:]))
    return p


def folders_by_id(client):
    return {f["id"]: f for f in service(client, "ls", "--json").get("folders") or []}


def unlease_free(client, fid):
    """Drop a lease whose holder has gone (the service refuses to drop a live lease of another pid)."""
    client_run(client, "folder", "unlease", fid, "--pid", str(os.getpid()), check=False)


# ------------------------------------------------------------------ container file
def load_container(filename):
    """The container YAML: `volumes` is taken out; the remainder is returned for bwrap.parse_config
    as it was written (YAML BaseLoader: every scalar stays the string the file holds, mapping order is
    kept, so the native parser decides their meaning)."""
    import yaml

    class ContainerLoader(yaml.BaseLoader):
        def compose_node(self, parent, index):
            event = self.peek_event()
            if getattr(event, "anchor", None) is not None or getattr(event, "tag", None) is not None:
                raise yaml.composer.ComposerError(
                    None, None, "YAML aliases, anchors and explicit tags are not supported", event.start_mark)
            return super().compose_node(parent, index)

        def construct_mapping(self, node, deep=False):
            result = {}
            for key_node, value_node in node.value:
                key = self.construct_object(key_node, deep=deep)
                if not isinstance(key, str) or key in result:
                    raise yaml.constructor.ConstructorError(
                        None, None, "invalid or duplicate mapping key %r" % (key,), key_node.start_mark)
                result[key] = self.construct_object(value_node, deep=deep)
            return result

    try:
        with open(filename, encoding="utf-8") as stream:
            doc = yaml.load(stream, Loader=ContainerLoader)
    except (OSError, yaml.YAMLError) as exc:
        die("cannot read container YAML %s: %s" % (filename, exc))
    if not isinstance(doc, dict):
        die("%s: container YAML must be a mapping" % filename)
    volumes = doc.pop("volumes", [])
    if not isinstance(volumes, list):
        die("%s: volumes must be a list" % filename)
    attachments, targets = [], []
    for volume in volumes:
        if not isinstance(volume, dict) or set(volume) != {"name", "target"}:
            die("%s: each volume has exactly name and target" % filename)
        name, target = volume["name"], volume["target"]
        if not isinstance(name, str) or not VOLUME.match(name) or any(a["volume"] == name for a in attachments):
            die("%s: invalid or repeated volume name %r" % (filename, name))
        if (not isinstance(target, str) or not target.startswith("/") or target.startswith("//")
                or target == "/" or os.path.normpath(target) != target or "\0" in target):
            die("%s: volume %s: target must be a canonical absolute path other than /" % (filename, name))
        if any(target == t or target.startswith(t + "/") or t.startswith(target + "/") for t in targets):
            die("%s: volume %s: overlapping mount target %r" % (filename, name, target))
        targets.append(target)
        attachments.append({"volume": name, "target": target})
    caches = doc.pop("caches", [])
    if not isinstance(caches, list):
        die("%s: caches must be a list" % filename)
    endpoints = []
    for cache in caches:
        if not isinstance(cache, dict) or set(cache) != {"name", "target"}:
            die("%s: each cache has exactly name and target" % filename)
        name, target = cache["name"], cache["target"]
        if not isinstance(name, str) or not NAME.match(name) or any(c["cache"] == name for c in endpoints):
            die("%s: invalid or repeated cache name %r" % (filename, name))
        if (not isinstance(target, str) or not target.startswith("/") or target.startswith("//")
                or target == "/" or os.path.normpath(target) != target or "\0" in target):
            die("%s: cache %s: target must be a canonical absolute path other than /" % (filename, name))
        if any(target == t or target.startswith(t + "/") or t.startswith(target + "/") for t in targets):
            die("%s: cache %s: overlapping mount target %r" % (filename, name, target))
        targets.append(target)
        endpoints.append({"cache": name, "target": target})
    return doc, attachments, endpoints


def native_spec(bwrap, doc, where):
    if not hasattr(bwrap, "parse_config") or not hasattr(bwrap, "spawn_config"):
        die("the bubblewrap module has no parse_config/spawn_config (bubblewrap 54d7fe3a6ca9 or later)")
    try:
        spec = bwrap.parse_config(doc)
    except (TypeError, ValueError, RuntimeError) as exc:
        die("%s: %s" % (where, exc))
    if not spec.get("command"):
        die("%s: the native configuration has no command to launch" % where)
    return spec


# ------------------------------------------------------------------ volume create
def cmd_volume_create(o):
    if not VOLUME.match(o.name):
        die("volume name %r must match %s" % (o.name, VOLUME.pattern))
    if not o.volume_root:
        die("volume create needs the volume root (--volume-root or WORKSPACE_VOLUME_ROOT): a directory "
            "under the service's project_paths where the volume's build path is made")
    root = o.volume_root.rstrip("/")
    src = os.path.abspath(o.directory)
    if not os.path.isdir(src):
        die("volume create: %s is not a directory" % src)
    rt = runtime_dir()
    pf = os.path.join(rt, "volume-%s-%d.yml" % (o.name, os.getpid()))
    with open(pf, "w") as f:
        f.write("version: 1\nproject: %s\npath: %s/%s\n" % (o.name, root, o.name))
    try:
        p = subprocess.run([o.client, "up", "-f", pf, "--source", src], cwd=src)
    finally:
        os.unlink(pf)
    return p.returncode


# ------------------------------------------------------------------ cache create
def cmd_cache_create(o):
    if not NAME.match(o.name):
        die("cache name %r must match %s" % (o.name, NAME.pattern))
    path = cache_path(o.name)
    st = stat_socket(o.socket, "cache create")
    sock = os.path.realpath(o.socket)
    try:
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_CLOEXEC, 0o600)
    except FileExistsError:
        die("cache %s already exists (%s)" % (o.name, path))
    with os.fdopen(fd, "w") as f:
        json.dump({"name": o.name, "socket": sock, "inode": [st.st_dev, st.st_ino]}, f)
        f.write("\n")
    print("cache %s -> %s" % (o.name, sock))
    return 0


def cmd_cache_rm(o):
    """Forget the name; the service and its socket are the operator's. Retained containers that
    name the cache fail their next `up` until the name is created again."""
    try:
        os.unlink(cache_path(o.name))
    except FileNotFoundError:
        die("cache %s does not exist" % o.name)
    print("cache %s removed" % o.name)
    return 0


# ------------------------------------------------------------------ up
def cmd_up(o):
    if not NAME.match(o.name):
        die("container name %r must match %s" % (o.name, NAME.pattern))
    bwrap = import_bwrap(o.bwrap_python)
    doc, attachments, caches = load_container(o.file)
    for c in caches:
        c["socket"] = cache_socket(c["cache"], o.file)
    native_spec(bwrap, json.loads(json.dumps(doc)), o.file)  # validated before anything is reserved
    unit = unit_of(o.name)
    with Locked(o.name):
        old = load_record(o.name)
        if unit_running(unit):
            die("container %s is already up (unit %s)" % (o.name, unit))
        systemctl("reset-failed", unit)
        for a in attachments:
            a["folder"] = folder_id(o.name, a["volume"])
        rec = {"name": o.name, "uid": os.getuid(), "unit": unit, "file": os.path.abspath(o.file),
               "native": doc, "attachments": attachments, "caches": caches,
               "folders": sorted(set((old or {}).get("folders", [])) | {a["folder"] for a in attachments})}
        created, leased, started = [], [], False
        fifo = os.path.join(runtime_dir(), o.name + ".go")
        ready = os.path.join(runtime_dir(), o.name + ".ready")
        try:
            if os.path.lexists(ready):
                os.unlink(ready)
            save_record(rec)                                     # identity reserved
            existing = folders_by_id(o.client)
            for a in attachments:                                # attachments reserved
                f = existing.get(a["folder"])
                if f is None:
                    service(o.client, "create", "--project", a["volume"], "--name", a["folder"], "--json")
                    created.append(a["folder"])
                elif f.get("project") != a["volume"]:
                    die("folder %s belongs to project %s, not to volume %s" % (a["folder"], f.get("project"), a["volume"]))
            if os.path.lexists(fifo):
                os.unlink(fifo)
            os.mkfifo(fifo, 0o600)
            env = []
            for k in ("BWRAP_PYTHON", "LD_LIBRARY_PATH", "BUILD_SNAPSHOTTER_CONTROL", "PATH", "HOME",
                      "XDG_STATE_HOME", "XDG_RUNTIME_DIR"):
                if os.environ.get(k):
                    env += ["-E", "%s=%s" % (k, os.environ[k])]
            p = subprocess.run(["systemd-run", "--user", "--quiet", "--collect", "--unit=" + unit,
                                "-p", "Type=exec", "-p", "KillMode=mixed", "-p", "TimeoutStopSec=30"] + env +
                               [sys.executable, os.path.abspath(__file__), "--client", o.client,
                                "--bwrap-python", o.bwrap_python, "bridge", o.name, "--up-pid", str(os.getpid())],
                               capture_output=True, text=True, env=user_env())
            if p.returncode != 0:
                die("systemd-run --user %s failed (exit %d): %s" % (unit, p.returncode, p.stderr.strip()))
            started = True
            st = unit_show(unit)
            pid = int(st.get("MainPID") or 0)
            if pid == 0:
                die("unit %s has no main process after its start (%s/%s)" % (unit, st.get("ActiveState"), st.get("Result")))
            for a in attachments:
                client_run(o.client, "folder", "lease", a["folder"], "--pid", str(pid),
                           "--label", "workspace:%s" % o.name, "--json")
                leased.append(a["folder"])
            with open(fifo, "w") as g:
                g.write("go\n")
            while not os.path.exists(ready):
                st = unit_show(unit)
                if st.get("ActiveState") != "active" or int(st.get("MainPID") or 0) != pid:
                    die("container %s failed to start (unit %s: %s/%s status %s); journalctl --user -u %s" % (
                        o.name, unit, st.get("ActiveState"), st.get("Result"), st.get("ExecMainStatus"), unit))
                time.sleep(0.05)
        except BaseException:
            # Unwind: the sandbox first (wait for its exit), then the leases, then what this attempt made.
            if started:
                stop_unit(unit)
                systemctl("reset-failed", unit)
            for fid in leased:
                unlease_free(o.client, fid)
            for fid in created:
                client_run(o.client, "folder", "release", fid, check=False)
            if old is None:
                os.unlink(record_path(o.name))
            else:
                save_record(old)
            raise
        finally:
            for f in (fifo, ready):
                if os.path.lexists(f):
                    os.unlink(f)
    print("container %s is up (unit %s)" % (o.name, unit))
    return 0


# ------------------------------------------------------------------ bridge (the unit's main process)
def wait_go(name, up_pid):
    """Block until `up` has leased the folders on this pid (it writes go); give up when `up` dies."""
    fifo = os.path.join(runtime_dir(), name + ".go")
    fd = os.open(fifo, os.O_RDONLY | os.O_NONBLOCK | os.O_CLOEXEC)
    try:
        pidfd = os.pidfd_open(up_pid)
    except ProcessLookupError:
        die("bridge %s: workspace up (pid %d) is gone before the start" % (name, up_pid))
    try:
        buf = b""
        while True:
            r, _, _ = select.select([fd, pidfd], [], [])
            if fd in r:
                chunk = os.read(fd, 16)
                buf += chunk
                if buf.startswith(b"go\n"):
                    return
                if chunk == b"" and pidfd not in r:
                    time.sleep(0.02)   # no writer yet (EOF on an unopened FIFO)
            if pidfd in r:
                die("bridge %s: workspace up (pid %d) exited before it released the start" % (name, up_pid))
    finally:
        os.close(fd)
        os.close(pidfd)


def cmd_bridge(o):
    rec = load_record(o.name)
    if rec is None or rec.get("uid") != os.getuid():
        die("bridge %s: no record of this caller" % o.name)
    bwrap = import_bwrap(o.bwrap_python)
    wait_go(o.name, o.up_pid)
    leases = []
    try:
        for a in rec["attachments"]:
            lease = Lease(o.client, a["folder"])   # renews the lease `up` took on this pid
            lease.label = "workspace:%s" % o.name
            lease.acquire()
            leases.append(lease)
        spec = native_spec(bwrap, rec["native"], "container %s" % o.name)
        folders = folders_by_id(o.client)
        attachments = rec["attachments"]
        chdir = next((op["chdir"][0] for op in reversed(spec["options"]) if "chdir" in op), "")
        for a in attachments:
            f = folders.get(a["folder"])
            if f is None or not f.get("mount"):
                die("bridge %s: volume %s: folder %s has no mount" % (o.name, a["volume"], a["folder"]))
            lease = (f.get("lease") or {})
            if lease.get("pid") != os.getpid() or not lease.get("live"):
                die("bridge %s: folder %s is not leased by this bridge: %r" % (o.name, a["folder"], lease))
            spec["options"].append({"bind": [f["mount"], a["target"]]})
        # The folder's gitfile names its protected repository at an absolute path;
        # its alternates use the single /git-store mount. With multiple volumes,
        # supply that mount for the worktree containing the initial directory.
        normalized = os.path.normpath(chdir)
        worktree = next((a for a in attachments if len(attachments) == 1 or
                         normalized == a["target"] or normalized.startswith(a["target"] + "/")), None)
        if worktree is not None:
            f = folders[worktree["folder"]]
            repo = f["repo"]
            store = f["git_store"]
            objects = os.path.join(store["target"], "objects")
            for a in attachments:
                target = a["target"]
                if any(dest == target or dest.startswith(target + "/") or target.startswith(dest + "/")
                       for dest in (repo, objects)):
                    die("bridge %s: volume %s overlaps a managed Git mount" % (o.name, a["volume"]))
            spec["options"].extend([
                {"bind": [f["repo_mount"], repo]},
                {"ro-bind": [os.path.join(store["source"], "objects"), objects]},
            ])
        for c in rec.get("caches", []):
            if cache_socket(c["cache"], "bridge %s" % o.name) != c["socket"]:
                die("bridge %s: cache %s now names another socket than at up" % (o.name, c["cache"]))
            # Only the socket itself: the service's directory and data stay outside the container.
            # ro-bind keeps the target from being replaced; it does not limit what clients send.
            spec["options"].append({"ro-bind": [c["socket"], c["target"]]})
        ready = os.path.join(runtime_dir(), o.name + ".ready")

        class Ready:
            """bwrap with spawn_config reporting the start to `up` (the ready file) once the sandbox runs."""
            def __getattr__(self, k):
                return getattr(bwrap, k)

            def spawn_config(self, config):
                sb = bwrap.spawn_config(config)
                with open(ready, "w") as f:
                    f.write("%d\n" % os.getpid())
                return sb

        status = run_sandbox(Ready(), None, None, config=spec)
        print("workspace bridge %s: sandbox exited with status %d" % (o.name, status), file=sys.stderr)
        return status
    finally:
        for lease in reversed(leases):
            lease.release()


# ------------------------------------------------------------------ down, ps
def cmd_down(o):
    with Locked(o.name):
        rec = load_record(o.name)
        if rec is None:
            die("container %s does not exist" % o.name)
        st = stop_unit(rec["unit"])          # the unit has exited before anything is detached
        systemctl("reset-failed", rec["unit"])
        folders = folders_by_id(o.client)
        for a in rec["attachments"]:
            lease = (folders.get(a["folder"]) or {}).get("lease") or {}
            if lease:
                unlease_free(o.client, a["folder"])
        print("container %s is down (unit %s %s); uppers kept: %s" % (
            o.name, rec["unit"], st.get("ActiveState") or "gone", " ".join(a["folder"] for a in rec["attachments"])))
    return 0


def cmd_ps(o):
    d = state_dir()
    rows = []
    for fn in sorted(os.listdir(d)):
        if not fn.endswith(".json"):
            continue
        with open(os.path.join(d, fn)) as f:
            rec = json.load(f)
        st = unit_show(rec["unit"])
        state = st.get("ActiveState") if st.get("LoadState") == "loaded" else "down"
        vols = ",".join("%s:%s=%s" % (a["volume"], a["target"], a["folder"]) for a in rec["attachments"])
        caches = ",".join("%s:%s" % (c["cache"], c["target"]) for c in rec.get("caches", []))
        rows.append("%s\t%s\t%s\t%s" % (rec["name"], state, vols, caches or "-"))
    print("NAME\tSTATE\tVOLUMES\tCACHES")
    for r in rows:
        print(r)
    return 0


def main(argv=None):
    a = argparse.ArgumentParser(prog="workspace", description=__doc__.split("\n")[0])
    sibling = os.path.join(os.path.dirname(os.path.realpath(__file__)), "build-snapshotter")
    a.add_argument("--client", default=sibling if os.access(sibling, os.X_OK)
                   else shutil.which("build-snapshotter") or "build-snapshotter")
    a.add_argument("--bwrap-python", default=os.environ.get("BWRAP_PYTHON", "/opt/bwrap/python"))
    a.add_argument("--volume-root", default=os.environ.get("WORKSPACE_VOLUME_ROOT"))
    sub = a.add_subparsers(dest="cmd", required=True)
    v = sub.add_parser("volume")
    vs = v.add_subparsers(dest="vcmd", required=True)
    vc = vs.add_parser("create")
    vc.add_argument("name")
    vc.add_argument("directory")
    c = sub.add_parser("cache")
    cs = c.add_subparsers(dest="ccmd", required=True)
    cc = cs.add_parser("create")
    cc.add_argument("name")
    cc.add_argument("socket")
    cs.add_parser("rm").add_argument("name")
    u = sub.add_parser("up")
    u.add_argument("-f", dest="file", required=True)
    u.add_argument("--name", required=True)
    dn = sub.add_parser("down")
    dn.add_argument("name")
    sub.add_parser("ps")
    b = sub.add_parser("bridge", help=argparse.SUPPRESS)
    b.add_argument("name")
    b.add_argument("--up-pid", type=int, required=True)
    o = a.parse_args(argv)
    if os.getuid() == 0 or os.getuid() != os.geteuid():
        a.error("workspace runs with the caller's own, ordinary credentials")
    if o.cmd == "volume":
        return cmd_volume_create(o)
    if o.cmd == "cache":
        return cmd_cache_create(o) if o.ccmd == "create" else cmd_cache_rm(o)
    return {"up": cmd_up, "down": cmd_down, "ps": cmd_ps, "bridge": cmd_bridge}[o.cmd](o)


if __name__ == "__main__":
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)
    sys.exit(main())

#!/usr/bin/env python3
"""Run an agent's command in the sandbox of one working folder (design/one-folder.md section 4,
amendments A3, D2, D3, S1-S4, S6, C7; slice S3).

usage: agent_sandbox.py --project P [--name N] [--base REV] [--release] [options] [-- CMD...]
       agent_sandbox.py --folder FOLDER.json [options] [-- CMD...]

With --project the launcher asks the service for the folder through the folder JSON API of the
client (--client): `folder ls --json` finds folder N, `folder create --project P [--name N]
[--base REV] --json` makes it when it does not exist (no --name: a new folder every time), and
`folder release` gives it back after the sandbox when --release is given. CMD defaults to the
agent's login shell.

One sandbox per folder: the launcher takes the folder's lease from the service (`folder lease ID
--pid <launcher pid>`; design S5) before the sandbox starts, renews it while the sandbox runs, and
gives it up (`folder unlease`) when the sandbox has ended, on SIGTERM and SIGHUP too (the sandbox is
terminated first). While the lease is live, `folder release` refuses and the folder reaper keeps
the folder. A launcher that is killed outright leaves a lease whose holder pid is gone, which the
service treats as free. A second launcher for a leased folder is refused by the service, naming the
holder.

FOLDER.json is what `build-snapshotter folder create --json` (or `folder ls --json`, one entry)
prints. The sandbox is built with bwrap.Options and bwrap.spawn (never docker_image() or
interactive(), which cannot unshare the network from Python):

  /usr, /etc                       read-only host binds (the root filesystem)
  dir(path_in_container)           the folder's parent (bind["source"]): the folder appears at
                                   path_in_container; the parent, not the mountpoint, so a remount
                                   is seen (A3, S4)
  dir(repo)                        the parent of the folder's repository mount (repo_bind): the
                                   folder's `.git` file names <repo>, the same path as on the host
  <repo>/config, <repo>/hooks      bound read-only over the repository mount (D3, S1): the fork
                                   protects them (protect=), but still lets files be created inside
                                   hooks/
  /git-store                       the canonical repository, read-only (D2): the repository's
                                   objects/info/alternates names /git-store/objects
  /run/agent.sock                  a symlink to the agent channel in the folder's parent (a bind of
                                   the socket file itself would go stale when the daemon restarts)
  /opt/agent/bs                    the client (--client), read-only; `bs agent ...` talks to the
                                   channel
  /tmp                             a tmpfs of --tmp-size bytes (default 1 GiB)
  network                          unshared (S3); with the project's sandbox.network: true (from the
                                   folder API's sandbox.network, or --project-file), outbound
                                   through pasta (A7), never the host's loopback services
  caches                           each landing.caches volume outside the build path from the
                                   agent's own --cache-root/<project>/<name> (C6)
  seccomp                          mount, umount2, pivot_root, the new mount API, ptrace,
                                   process_vm_writev, keyctl, add_key, request_key: EPERM (S6)
  the rest                         the forced PID namespace and die-with-supervisor come from
                                   spawn() itself (C7); clearenv (S6); disable_userns (S6)

Never bound: the control socket, docker.sock, /run/user, the store or uppers, /dev/fuse (the /dev
is bwrap's minimal one) and the owner's $HOME; `--print` shows the plan, and check_plan() refuses
any of them.

Exit status: the sandbox's; 128 + N when the launcher was stopped by signal N.
"""
import argparse
import json
import os
import pwd
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading

FORBIDDEN = ("/run/user", "/var/run/docker.sock", "/run/docker.sock", "/dev/fuse")


def plan(folder, client=None, caches=()):
    """The binds, read-only binds and symlinks of FOLDER's sandbox: a list of (kind, source, target).
    CACHES: (agent's directory, the cache's path) pairs from agent_caches()."""
    path = folder["path_in_container"]
    steps = [("ro-bind", "/usr", "/usr"), ("ro-bind", "/etc", "/etc")]
    for name, target in (("/bin", "usr/bin"), ("/sbin", "usr/bin"), ("/lib", "usr/lib"), ("/lib64", "usr/lib")):
        steps.append(("symlink", target, name))
    steps.append(("bind", folder["bind"]["source"], os.path.dirname(path)))
    repo = folder["repo"]
    steps.append(("bind", folder["repo_bind"]["source"], folder["repo_bind"]["target"]))
    for name in ("config", "hooks"):
        steps.append(("ro-bind", os.path.join(folder["repo_mount"], name), os.path.join(repo, name)))
    steps.append(("ro-bind", folder["git_store"]["source"], folder["git_store"]["target"]))
    steps.append(("symlink", os.path.join(os.path.dirname(path), os.path.basename(folder["agent_socket"])), "/run/agent.sock"))
    if client:
        steps.append(("ro-bind", client, "/opt/agent/bs"))
    for source, target in caches:
        steps.append(("bind", source, target))
    return steps


# ------------------------------------------------------------------ the project's sandbox policy
def project_policy(path):
    """What the project file at PATH (the file given to `up -f`) says about an agent's sandbox:
    {"network": bool or None, "build_path": str, "caches": {name: dir}}. `sandbox.network`, when the
    file sets it, overrides what the folder API says (design A7, S3); None: the file does not set
    it. No file: no override, no caches."""
    policy = {"network": None, "build_path": None, "caches": {}}
    if not path:
        return policy
    import yaml
    with open(path) as f:
        doc = yaml.safe_load(f) or {}
    sb = doc.get("sandbox") or {}
    net = sb.get("network")
    if net is not None and not isinstance(net, bool):
        raise SystemExit("agent_sandbox: %s: sandbox.network must be true or false, got %r" % (path, net))
    policy["network"] = net
    landing = doc.get("landing") or {}
    policy["build_path"] = landing.get("path")
    for name, c in (landing.get("caches") or {}).items():
        policy["caches"][name] = c["path"] if isinstance(c, dict) else c
    return policy


def agent_caches(policy, project, cache_root):
    """The agent's own cache namespace (design C6): each of the project's cache volumes outside the
    build path gets <cache_root>/<project>/<name>, bound at the cache's path; the landing train's
    directory itself is never bound. A cache inside the build path is part of the folder already."""
    out = []
    bp = (policy["build_path"] or "").rstrip("/")
    for name, path in sorted(policy["caches"].items()):
        if bp and (path == bp or path.startswith(bp + "/")):
            continue
        source = os.path.join(cache_root, project, name)
        if os.path.realpath(source) == os.path.realpath(path):
            raise SystemExit("agent_sandbox: the agent's cache %s would be the landing train's cache %s" % (source, path))
        out.append((source, path))
    return out


def check_plan(steps, control=None, home=None, train_caches=()):
    """Refuse a plan that would bind something no sandbox may see: the control socket, docker.sock,
    /run/user, /dev/fuse, $HOME, an upper, the landing train's caches."""
    bad = list(FORBIDDEN) + list(train_caches)
    if control:
        bad.append(control)
        bad.append(os.path.dirname(control))
    if home:
        bad.append(home)
    for kind, src, dst in steps:
        if kind == "symlink":
            continue
        for b in bad:
            if src == b or src.startswith(b.rstrip("/") + "/") or b.startswith(src.rstrip("/") + "/") and src not in ("/usr", "/etc"):
                raise SystemExit("agent_sandbox: refusing to bind %s (%s at %s): it is or contains %s" % (src, kind, dst, b))
        if "/folders/" in src and "/upper" in src:
            raise SystemExit("agent_sandbox: refusing to bind an upper directory: %s" % src)


def options(bwrap, folder, steps, env, tmp_size):
    """The bwrap.Options of the sandbox. The network is always unshared: with sandbox.network the
    launcher gives the new namespace outbound access through pasta (attach_pasta)."""
    o = bwrap.Options()
    # /proc, /dev and /tmp first: a later mount over a bind target's parent would hide the bind
    # (a build path under /dev/shm).
    o.proc("/proc")
    o.dev("/dev")
    o.next_size(tmp_size)
    o.tmpfs("/tmp")
    for kind, src, dst in steps:
        if kind == "bind":
            o.bind(src, dst)
        elif kind == "ro-bind":
            o.ro_bind(src, dst)
        elif kind == "symlink":
            o.symlink(src, dst)
    o.unshare(bwrap.UNSHARE_NET)
    o.unshare(bwrap.UNSHARE_USER)
    o.disable_userns()
    o.die_with_parent()
    o.clearenv()
    for k, v in env.items():
        o.setenv(k, v)
    o.set_chdir(folder["path_in_container"])
    o.seccomp_fd(seccomp_fd())
    return o




# ------------------------------------------------------------------ seccomp (design S6)
# Denied inside the sandbox with EPERM: the mount family (the classic calls and the new mount API,
# which reaches the same effect), ptrace and writes into another process's memory, and the kernel
# keyring. Numbers from the kernel's syscall tables (arch/x86/entry/syscalls/syscall_64.tbl,
# include/uapi/asm-generic/unistd.h).
DENIED = ("mount", "umount2", "pivot_root", "ptrace", "process_vm_writev", "keyctl",
          "add_key", "request_key", "open_tree", "move_mount", "fsopen", "fsconfig", "fsmount", "mount_setattr")
SYSCALLS = {
    # machine: (AUDIT_ARCH_*, {name: number})
    "x86_64": (0xC000003E, {"mount": 165, "umount2": 166, "pivot_root": 155, "ptrace": 101, "process_vm_writev": 311,
                            "keyctl": 250, "add_key": 248, "request_key": 249, "open_tree": 428, "move_mount": 429,
                            "fsopen": 430, "fsconfig": 431, "fsmount": 432, "mount_setattr": 442}),
    "aarch64": (0xC00000B7, {"mount": 40, "umount2": 39, "pivot_root": 41, "ptrace": 117, "process_vm_writev": 271,
                             "keyctl": 219, "add_key": 217, "request_key": 218, "open_tree": 428, "move_mount": 429,
                             "fsopen": 430, "fsconfig": 431, "fsmount": 432, "mount_setattr": 442}),
}
X32_BIT = 0x40000000


def seccomp_program(machine=None):
    """The classic BPF program (struct sock_filter[]) bwrap loads with --seccomp: a foreign
    architecture is killed (a 32-bit entry would otherwise reach the same calls under other
    numbers), x32 calls on x86_64 get EPERM, every DENIED call gets EPERM, the rest is allowed."""
    machine = machine or os.uname().machine
    if machine not in SYSCALLS:
        raise SystemExit("agent_sandbox: no seccomp table for machine %s; refusing to start a sandbox without the filter" % machine)
    arch, numbers = SYSCALLS[machine]
    LD_W_ABS, JEQ_K, JGE_K, RET_K = 0x20, 0x15, 0x35, 0x06
    KILL_PROCESS, ALLOW, ERRNO_EPERM = 0x80000000, 0x7FFF0000, 0x00050000 | 1
    nrs = [numbers[n] for n in DENIED]
    prog = [(LD_W_ABS, 0, 0, 4),            # seccomp_data.arch
            (JEQ_K, 1, 0, arch),
            (RET_K, 0, 0, KILL_PROCESS),
            (LD_W_ABS, 0, 0, 0)]            # seccomp_data.nr
    # The deny return is the last instruction: from instruction i, a jump of (last - i - 1) lands there.
    body = []
    if machine == "x86_64":
        body.append((JGE_K, None, 0, X32_BIT))
    for nr in nrs:
        body.append((JEQ_K, None, 0, nr))
    body.append((RET_K, 0, 0, ALLOW))
    deny_at = len(body)
    for i, (code, jt, jf, k) in enumerate(body):
        if jt is None:
            body[i] = (code, deny_at - i - 1, jf, k)
    prog += body + [(RET_K, 0, 0, ERRNO_EPERM)]
    return b"".join(struct.pack("=HBBI", *ins) for ins in prog)


def seccomp_fd(machine=None):
    """A memfd holding the program, positioned at 0, inheritable (bwrap reads it)."""
    fd = os.memfd_create("agent-sandbox-seccomp", 0)
    os.write(fd, seccomp_program(machine))
    os.lseek(fd, 0, os.SEEK_SET)
    os.set_inheritable(fd, True)
    return fd


# ------------------------------------------------------------------ outbound network (sandbox.network)
PASTA = ("pasta", "--config-net", "--quiet", "--no-map-gw", "-t", "none", "-u", "none", "-T", "none", "-U", "none")


class NetworkGate:
    """With sandbox.network the sandbox starts in its own network namespace as always, and its
    command waits (bwrap's block fd) until pasta, attached to the namespaces of bwrap's child (the
    pid comes from the info fd), has configured an interface with the host's addresses and routes.
    --no-map-gw keeps the host's loopback services out of reach; no port is forwarded inward."""

    def __init__(self, o):
        self.info_r, self.info_w = os.pipe()
        self.block_r, self.block_w = os.pipe()
        for fd in (self.info_w, self.block_r):
            os.set_inheritable(fd, True)
        o.set_info_fd(self.info_w)
        o.set_block_fd(self.block_r)

    def open(self):
        """After spawn: attach pasta, then let the command run."""
        os.close(self.info_w)
        os.close(self.block_r)
        data = b""
        while True:
            chunk = os.read(self.info_r, 4096)
            if not chunk:
                break
            data += chunk
            try:
                info = json.loads(data)
                break
            except ValueError:
                continue
        os.close(self.info_r)
        try:
            pid = int(json.loads(data)["child-pid"])
        except (ValueError, KeyError):
            raise SystemExit("agent_sandbox: bwrap's info fd gave no child pid: %r" % data[:300])
        p = subprocess.run(list(PASTA) + [str(pid)], capture_output=True, text=True)
        if p.returncode != 0:
            raise SystemExit("agent_sandbox: pasta could not attach to the sandbox (child pid %d), exit %d: %s" % (
                pid, p.returncode, p.stderr.strip()[-1000:]))
        os.write(self.block_w, b"x")
        os.close(self.block_w)


# ------------------------------------------------------------------ the lease (design S5)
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
        self.label = "agent_sandbox@" + socket.gethostname()[:100]

    def _call(self, op):
        return subprocess.run([self.client, "folder", op, self.folder_id, "--pid", str(os.getpid())]
                              + (["--label", self.label, "--json"] if op == "lease" else []), capture_output=True, text=True)

    def acquire(self):
        p = self._call("lease")
        if p.returncode != 0:
            raise SystemExit("agent_sandbox: folder %s: lease refused (exit %d): %s. One sandbox per folder: "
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
                print("agent_sandbox: folder %s: lease renewal failed (exit %d): %s" % (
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
            print("agent_sandbox: folder %s: unlease failed (exit %d): %s" % (
                self.folder_id, p.returncode, p.stderr.strip()[-500:]), file=sys.stderr)


# ------------------------------------------------------------------ the folder, from the service
def service(client, *args):
    """Run `CLIENT folder ARGS` (the folder JSON API) and parse its one JSON object."""
    p = subprocess.run([client, "folder"] + list(args), capture_output=True, text=True)
    if p.returncode != 0:
        raise SystemExit("agent_sandbox: `%s folder %s` failed (exit %d): %s" % (
            client, " ".join(args), p.returncode, p.stderr.strip()[-2000:]))
    try:
        return json.loads(p.stdout)
    except ValueError:
        raise SystemExit("agent_sandbox: `%s folder %s` printed no JSON: %r" % (client, " ".join(args), p.stdout[-500:]))


def find_folder(client, folder_id):
    for f in service(client, "ls", "--json").get("folders") or []:
        if f.get("id") == folder_id:
            return f
    return None


def create_folder(client, project, name, base):
    args = ["create", "--project", project, "--json"]
    if name:
        args += ["--name", name]
    if base:
        args += ["--base", base]
    return service(client, *args)


def agent_shell():
    """The agent's login shell; /bin/sh when it has none that runs commands (nologin, false)."""
    shell = pwd.getpwuid(os.getuid()).pw_shell or ""
    if os.path.basename(shell) in ("", "nologin", "false") or not os.access(shell, os.X_OK):
        return ["/bin/sh"]
    return [shell]


# ------------------------------------------------------------------ run
# SIGINT is not one: a Ctrl-C at the terminal reaches the launcher and the sandbox's foreground job
# alike, and belongs to the job; the launcher only does not die of it.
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
            print("agent_sandbox: imported the bubblewrap module as %s from %s" % (name, getattr(mod, "__file__", "?")), file=sys.stderr)
        return mod
    raise SystemExit("agent_sandbox: no bubblewrap Python module named %s in %s (--bwrap-python / BWRAP_PYTHON)"
                     % (" or ".join(BWRAP_MODULE_NAMES), path))


def run_sandbox(bwrap, command, opts, gate=None):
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
        sb = bwrap.spawn(command, opts)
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


def main(argv=None):
    a = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    src = a.add_mutually_exclusive_group(required=True)
    src.add_argument("--project", help="ask the service for a folder of project P (folder create/ls)")
    src.add_argument("--folder", help="a folder's JSON (folder create --json, or one entry of folder ls --json); - for stdin")
    a.add_argument("--name", help="the folder's id: launched again if it exists, created otherwise")
    a.add_argument("--base", help="base revision when the folder is created (a revision of the repository in the current directory)")
    a.add_argument("--release", action="store_true", help="`folder release` the folder after the sandbox ends")
    a.add_argument("--client", default=shutil.which("build-snapshotter") or "build-snapshotter",
                   help="the build-snapshotter client: runs the folder API and is bound read-only at /opt/agent/bs")
    a.add_argument("--project-file", help="the project file (as given to `up -f`): landing.caches; its sandbox.network, when set, overrides the folder API's")
    a.add_argument("--cache-root", default="/var/tmp/overlayfs-pipeline-agent-%d" % os.getuid(),
                   help="the agent's own cache volumes live under DIR/<project>/<name> (default: %(default)s)")
    a.add_argument("--tmp-size", type=int, default=1 << 30, help="bytes of the sandbox's /tmp (default 1 GiB)")
    a.add_argument("--env", action="append", default=[], help="K=V for the command (after clearenv)")
    a.add_argument("--control", default=os.environ.get("BUILD_SNAPSHOTTER_CONTROL", "/run/overlayfs-pipeline/control.sock"),
                   help="the control socket, refused as a bind")
    a.add_argument("--bwrap-python", default=os.environ.get("BWRAP_PYTHON", "/usr/lib/bwrap/python"),
                   help="directory holding the bubblewrap module, named bwrap or _bwrap")
    a.add_argument("--debug", action="store_true", help="say on stderr which bubblewrap module was imported")
    a.add_argument("--print", action="store_true", help="print the plan as JSON and exit (no lease, no sandbox)")
    a.add_argument("command", nargs=argparse.REMAINDER, help="-- CMD...: what to run (default: the agent's shell)")
    o = a.parse_args(argv)
    command = o.command[1:] if o.command[:1] == ["--"] else o.command
    if o.folder and (o.name or o.base):
        a.error("--name and --base go with --project")

    lease = None
    if o.folder:
        folder = json.load(sys.stdin if o.folder == "-" else open(o.folder))
    elif o.name:
        folder = find_folder(o.client, o.name)
        if folder is None:
            try:
                folder = create_folder(o.client, o.project, o.name, o.base)
            except SystemExit:
                # Another launcher of the same name may have created it meanwhile; the lease
                # below decides which of the two runs.
                folder = find_folder(o.client, o.name)
                if folder is None:
                    raise
        elif folder.get("project") != o.project:
            raise SystemExit("agent_sandbox: folder %s belongs to project %s, not %s" % (o.name, folder.get("project"), o.project))
        elif o.base:
            print("agent_sandbox: folder %s exists (base %s); --base applies only when it is created" % (o.name, folder.get("base")), file=sys.stderr)
    else:
        folder = create_folder(o.client, o.project, None, o.base)
    try:
        policy = project_policy(o.project_file)
        caches = agent_caches(policy, folder["project"], o.cache_root)
        steps = plan(folder, o.client if os.path.exists(o.client) else None, caches)
        check_plan(steps, o.control, os.environ.get("HOME"), policy["caches"].values())
        net = policy["network"]
        if net is None:
            net = (folder.get("sandbox") or {}).get("network", False) is True
        network = "pasta" if net else "unshared"
        if o.print:
            print(json.dumps({"folder": folder["id"], "steps": steps, "tmp_size": o.tmp_size, "network": network}, indent=1))
            return 0
        for source, _ in caches:
            os.makedirs(source, mode=0o700, exist_ok=True)
        lease = Lease(o.client, folder["id"])
        lease.acquire()
        bwrap = import_bwrap(o.bwrap_python, o.debug)
        env = {"PATH": "/opt/agent:/usr/bin", "HOME": "/tmp", "BUILD_SNAPSHOTTER_AGENT": "/run/agent.sock",
               "GIT_CONFIG_NOSYSTEM": "1", "LANG": "C.UTF-8",
               # Amendment N1: after a commit the folder's new objects go to the service (`bs agent sync`), so
               # work deferred for them (a shadow, a rechain) resumes without a landing. A config-based hook (git
               # 2.54+), beside the repository's own hooks, which stay as they are.
               "GIT_CONFIG_COUNT": "2", "GIT_CONFIG_KEY_0": "hook.overlayfs-pipeline-sync.event",
               "GIT_CONFIG_VALUE_0": "post-commit", "GIT_CONFIG_KEY_1": "hook.overlayfs-pipeline-sync.command",
               "GIT_CONFIG_VALUE_1": "bs agent sync >/dev/null"}
        for kv in o.env:
            k, v = kv.split("=", 1)
            env[k] = v
        opts = options(bwrap, folder, steps, env, o.tmp_size)
        gate = NetworkGate(opts) if net else None
        status = run_sandbox(bwrap, command or agent_shell(), opts, gate)
    finally:
        if lease is not None:
            lease.release()
    if o.release:
        p = subprocess.run([o.client, "folder", "release", folder["id"]], capture_output=True, text=True)
        if p.returncode != 0:
            print("agent_sandbox: folder release %s failed (exit %d): %s" % (folder["id"], p.returncode, p.stderr.strip()[-1000:]), file=sys.stderr)
            return status or p.returncode
    return status


if __name__ == "__main__":
    sys.exit(main())

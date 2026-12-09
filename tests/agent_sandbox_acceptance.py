#!/usr/bin/env python3
"""Acceptance of slice S6 of design/one-folder.md: the launcher deploy/agent_sandbox.py, run as the
agent with --project/--name, which asks the service for the folder, holds its lease and starts the
sandbox (bwrap.Options + spawn, seccomp, network policy, the agent's own caches).

usage: agent_sandbox_acceptance.py --tree DIR --fuse BINARY --bwrap DIR --bwrap-package DIR
                                   [--root DIR] [--only unit|main] [--keep]

--bwrap: what tests/folder_acceptance.py installs for its own sandboxes (bwrap.so, libbwrap.so.0);
--bwrap-package: the directory holding the bwrap package of the current module (bwrap/__init__.py,
bwrap/_bwrap.so) and libbwrap.so.0, which the launcher here imports. Environment, fixture and
helpers: tests/folder_acceptance.py (Env). `--only unit` needs no service, users or sudo.

Prints PASS/FAIL lines and `total= passed= failed=`; exit 0 when all pass.
"""
import argparse
import json
import os
import shlex
import socket
import struct
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "deploy"))
import agent_sandbox as A  # noqa: E402
import folder_acceptance as fa  # noqa: E402
from folder_acceptance import AGENT, RUN, check, results  # noqa: E402

IDENTITY = ("GIT_AUTHOR_NAME=agent", "GIT_AUTHOR_EMAIL=agent@x", "GIT_COMMITTER_NAME=agent", "GIT_COMMITTER_EMAIL=agent@x")


# ------------------------------------------------------------------ unit: the seccomp program
def run_bpf(prog, nr, arch):
    """Interpret the classic BPF program on seccomp_data {nr, arch}: the four opcodes it uses."""
    ins = [struct.unpack("=HBBI", prog[i:i + 8]) for i in range(0, len(prog), 8)]
    data = struct.pack("=iI", nr, arch) + b"\0" * 56
    acc, pc = 0, 0
    while True:
        code, jt, jf, k = ins[pc]
        if code == 0x20:
            acc = struct.unpack_from("=I", data, k)[0]
            pc += 1
        elif code == 0x15:
            pc += 1 + (jt if acc == k else jf)
        elif code == 0x35:
            pc += 1 + (jt if acc >= k else jf)
        elif code == 0x06:
            return k
        else:
            raise ValueError("opcode %#x" % code)


def unit_tests():
    for machine, (arch, numbers) in sorted(A.SYSCALLS.items()):
        prog = A.seccomp_program(machine)
        denied = {n: run_bpf(prog, numbers[n], arch) for n in A.DENIED}
        # getpid, read, openat, clone3 (x86_64: 39, 0, 257, 435; aarch64: 172, 63, 56, 435).
        allowed = (39, 0, 257, 435) if machine == "x86_64" else (172, 63, 56, 435)
        ok_allowed = all(run_bpf(prog, nr, arch) == 0x7FFF0000 for nr in allowed)
        check("unit_seccomp_denies_%s" % machine, all(v == 0x50001 for v in denied.values()) and ok_allowed,
              "denied=%s allowed_ok=%s" % ({k: hex(v) for k, v in denied.items()}, ok_allowed))
        check("unit_seccomp_foreign_arch_killed_%s" % machine, run_bpf(prog, 39, 0x40000003) == 0x80000000, "")
    x86 = A.seccomp_program("x86_64")
    check("unit_seccomp_x32_denied", run_bpf(x86, 0x40000000 | 39, 0xC000003E) == 0x50001, "")
    six = ("mount", "umount2", "pivot_root", "ptrace", "process_vm_writev", "keyctl")
    check("unit_seccomp_brief_six_listed", all(n in A.DENIED for n in six), str(A.DENIED))
    # The project policy and the agent's caches.
    d = os.environ.get("TMPDIR") or "/dev/shm"
    pf = os.path.join(d, "s6-unit-project.yml")
    with open(pf, "w") as f:
        f.write("version: 1\nproject: p\nlanding:\n  path: /b/proj\n  caches:\n    cc: /var/cache/p-cc\n"
                "    inner: /b/proj/.cache\n    big: {path: /srv/p-big, soft_bytes: '1G'}\nsandbox:\n  network: true\n")
    pol = A.project_policy(pf)
    try:
        caches = A.agent_caches(pol, "p", "/agent/caches")
    except SystemExit as x:
        caches = str(x)
    check("unit_policy_network", pol["network"] is True and A.project_policy(None)["network"] is None, str(pol))
    check("unit_agent_caches", caches == [("/agent/caches/p/big", "/srv/p-big"), ("/agent/caches/p/cc", "/var/cache/p-cc")], str(caches))
    try:
        A.agent_caches({"network": False, "build_path": "/b/proj", "caches": {"cc": "/x/p/cc"}}, "p", "/x")
        refused = ""
    except SystemExit as x:
        refused = str(x)
    check("unit_train_cache_never_agent_cache", "would be the landing train's cache" in refused, refused)
    try:
        A.check_plan([("bind", "/var/cache/p-cc", "/var/cache/p-cc")], train_caches=["/var/cache/p-cc"])
        refused = ""
    except SystemExit as x:
        refused = str(x)
    check("unit_check_plan_refuses_train_cache", "refusing to bind /var/cache/p-cc" in refused, refused)
    os.unlink(pf)


# ------------------------------------------------------------------ live
class Launcher:
    def __init__(self, e, a):
        self.e = e
        self.pkg = os.path.join(e.bin, "pkg")
        self.cache_root = os.path.join(e.X, "agent-caches")

    def install(self):
        e = self.e
        e.root("rm", "-rf", self.pkg)
        e.root("install", "-d", "-m", "0755", self.pkg, os.path.join(self.pkg, "bwrap"))
        for f in ("__init__.py", "_bwrap.so"):
            e.root("install", "-m", "0755", os.path.join(e.a.bwrap_package, "bwrap", f), os.path.join(self.pkg, "bwrap", f))
        e.root("install", "-m", "0755", os.path.join(e.a.bwrap_package, "libbwrap.so.0"), os.path.join(self.pkg, "libbwrap.so.0"))
        e.root("install", "-d", "-m", "0700", "-o", AGENT, self.cache_root)

    def argv(self, name, script, extra=()):
        e = self.e
        env = ["sudo", "-n", "-u", AGENT, "/usr/bin/env", "-i", "PATH=/usr/bin", "HOME=" + e.home, "GOMEMLIMIT=6GiB",
               "BUILD_SNAPSHOTTER_CONTROL=%s/control.sock" % RUN, "GIT_CONFIG_NOSYSTEM=1", "BWRAP_PYTHON=" + self.pkg,
               "LD_LIBRARY_PATH=" + self.pkg]
        cmd = ["python3", os.path.join(e.bin, "agent_sandbox.py"), "--project", "p", "--name", name,
               "--client", os.path.join(e.bin, "bs"), "--control", RUN + "/control.sock",
               "--cache-root", self.cache_root]
        for kv in IDENTITY:
            cmd += ["--env", kv]
        return env + cmd + list(extra) + ["--", "sh", "-c", script]

    def run(self, name, script, extra=()):
        return subprocess.run(self.argv(name, script, extra), capture_output=True, text=True, cwd="/")

    def start(self, name, script, extra=()):
        """A launcher in the background whose command prints READY first; returns it once READY."""
        p = subprocess.Popen(self.argv(name, "echo READY; " + script, extra), stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                             text=True, cwd="/")
        line = p.stdout.readline()
        if line.strip() != "READY":
            raise SystemExit("agent_sandbox_acceptance: launcher of %s did not start: %r %r" % (name, line, p.stderr.read()[-2000:]))
        return p

    def folder(self, name):
        for f in json.loads(self.e.bs("folder", "ls", "--json").stdout)["folders"] or []:
            if f["id"] == name:
                return f
        return None

    def lease(self, name):
        """The service's record of the folder's lease (folder ls --json), None without one."""
        return (self.folder(name) or {}).get("lease")

    def lease_free(self, name):
        """True when the service holds no live lease of the folder."""
        lease = self.lease(name)
        return lease is None or lease.get("live") is False

    def tick(self, name):
        """The service's folder pass for one folder (as the daemon runs it): its JSON entry."""
        r = self.e.as_svc(os.path.join(self.e.bin, "bs"), "folder", "-config", self.e.config, "-op", "tick", "-id", name, "-json", check_rc=False)
        try:
            return (json.loads(r.stdout).get("folders") or [{}])[0]
        except ValueError:
            return {"error": "rc=%d %r %r" % (r.returncode, r.stdout[-300:], r.stderr[-300:])}


def descendants(pid):
    """Every live process below PID (by /proc/*/stat ppid)."""
    children = {}
    for d in os.listdir("/proc"):
        if d.isdigit():
            try:
                with open("/proc/%s/stat" % d) as f:
                    ppid = int(f.read().rsplit(")", 1)[1].split()[1])
            except (OSError, IndexError, ValueError):
                continue
            children.setdefault(ppid, []).append(int(d))
    out, todo = [], [pid]
    while todo:
        for c in children.get(todo.pop(), []):
            out.append(c)
            todo.append(c)
    return out


def alive(pids):
    return [p for p in pids if os.path.exists("/proc/%d" % p)]


SECCOMP_PROBE = r'''
import ctypes, os
libc = ctypes.CDLL(None, use_errno=True)
def call(name, nr, *args):
    r = libc.syscall(nr, *args); e = ctypes.get_errno()
    print(name, "ok" if r >= 0 else os.strerror(e))
call("ptrace", 101, 0, 0, 0, 0)
call("keyctl", 250, 0, -3, 0)
call("mount", 165, b"none", b"/tmp", b"tmpfs", 0, None)
call("umount2", 166, b"/tmp", 0)
call("pivot_root", 155, b"/tmp", b"/tmp")
call("process_vm_writev", 311, os.getpid(), 0, 0, 0, 0, 0)
print("seccomp=" + [l for l in open("/proc/self/status") if l.startswith("Seccomp:")][0].split()[1])
'''


def main_tests(e, L):
    pub = lambda: e.as_svc("git", "-C", os.path.join(e.svc, "projects", "p.git"), "log", "-1", "--format=%T %s", "refs/heads/published").stdout.strip()
    # 1. Launch by name: the folder is created through the API; git status, git commit, ninja -n and a
    #    land through the agent socket.
    r = L.run("s6a", "set -e; git status --porcelain; echo '/* s6 */' >> src/lib.c; git commit -qam 's6: agent commit'; "
                     "ninja -n >/dev/null && echo NINJA_OK; bs agent land HEAD >/dev/null; git log -1 --format='TREE %T %s'")
    tree = [l for l in r.stdout.splitlines() if l.startswith("TREE ")]
    ls = [f["id"] for f in json.loads(e.bs("folder", "ls", "--json").stdout)["folders"]]
    check("s6_launch_creates_folder", r.returncode == 0 and "s6a" in ls, "rc=%d ls=%s err=%r" % (r.returncode, ls, r.stderr[-600:]))
    check("s6_git_commit_ninja_in_sandbox", r.returncode == 0 and "NINJA_OK" in r.stdout and tree, "out=%r err=%r" % (r.stdout[-300:], r.stderr[-300:]))
    check("s6_land_publishes", bool(tree) and pub() == tree[0][5:], "published=%r folder=%r" % (pub(), tree[:1]))
    check("s6_lease_released_after_exit", L.lease("s6a") is None, "record=%r" % L.lease("s6a"))
    # 2. Launched again: the same folder (the commit is there), not a new one.
    r = L.run("s6a", "git log -1 --format=%s")
    n = len(json.loads(e.bs("folder", "ls", "--json").stdout)["folders"])
    check("s6_relaunch_same_folder", r.returncode == 0 and r.stdout.strip() == "s6: agent commit" and n == len(ls),
          "rc=%d out=%r folders=%d->%d err=%r" % (r.returncode, r.stdout, len(ls), n, r.stderr[-300:]))
    # 3. What no sandbox may see; each exists on the host (else its absence would prove nothing).
    f = [x for x in json.loads(e.bs("folder", "ls", "--json").stdout)["folders"] if x["id"] == "s6a"][0]
    store = os.path.join(e.svc, "backend", "folders", "s6a")
    paths = [RUN + "/control.sock", RUN, "/run/docker.sock", "/var/run/docker.sock", "/run/user", "/run/user/%d" % e.svc_uid,
             store, os.path.join(store, "upper"), os.path.join(e.svc, "backend"), "/dev/fuse", e.home, os.path.expanduser("~marcusmae")]
    on_host = [p for p in paths if e.root("test", "-e", p, check_rc=False).returncode == 0]
    r = L.run("s6a", "for p in %s; do if test -e \"$p\"; then echo PRESENT \"$p\"; else echo absent \"$p\"; fi; done; "
                     "grep -c -e backend/folders -e docker.sock -e control.sock /proc/self/mountinfo; true" % " ".join(map(shlex.quote, on_host)))
    present = [l for l in r.stdout.splitlines() if l.startswith("PRESENT")]
    check("s6_forbidden_absent", r.returncode == 0 and len(on_host) >= 10 and present == [] and r.stdout.strip().endswith("0"),
          "on_host=%d present=%s out_tail=%r err=%r" % (len(on_host), present, r.stdout[-200:], r.stderr[-300:]))
    # 4. The rest of the recipe: agent socket, read-only /git-store, bounded /tmp, PID namespace,
    #    clearenv, no nested user namespace.
    r = L.run("s6a", "test -S /run/agent.sock && echo SOCK; touch /git-store/x 2>/dev/null || echo GITSTORE_RO; "
                     "df -B1 --output=size /tmp | tail -1; echo PID=$$; env | cut -d= -f1 | sort | tr '\\n' ' '; echo; "
                     "unshare -U true 2>/dev/null || echo NO_USERNS", ("--tmp-size", str(64 << 20)))
    out = r.stdout.split("\n")
    envkeys = set(out[4].split()) if len(out) > 4 else set()
    expect = {"PATH", "HOME", "BUILD_SNAPSHOTTER_AGENT", "GIT_CONFIG_NOSYSTEM", "LANG", "PWD", "OLDPWD", "SHLVL", "_",
              "GIT_AUTHOR_NAME", "GIT_AUTHOR_EMAIL", "GIT_COMMITTER_NAME", "GIT_COMMITTER_EMAIL",
              # the launcher's config-based post-commit hook `bs agent sync` (slice-folder-n1n2, N1 (e))
              "GIT_CONFIG_COUNT", "GIT_CONFIG_KEY_0", "GIT_CONFIG_VALUE_0", "GIT_CONFIG_KEY_1", "GIT_CONFIG_VALUE_1"}
    check("s6_recipe_properties", r.returncode == 0 and "SOCK" in out and "GITSTORE_RO" in out and out[2].strip() == str(64 << 20)
          and out[3] in ("PID=1", "PID=2") and envkeys <= expect and "NO_USERNS" in out,
          "out=%r extra_env=%s err=%r" % (out, sorted(envkeys - expect), r.stderr[-300:]))
    # 5. seccomp: the denied calls get EPERM inside; ptrace and keyctl work for the same user on the host
    #    (the positive control: their EPERM inside is the filter's, not a missing capability).
    host = e.as_agent("python3", "-c", SECCOMP_PROBE.replace('call("mount"', '#').replace('call("umount2"', '#')
                      .replace('call("pivot_root"', '#').replace('call("process_vm_writev"', '#'), check_rc=False)
    r = L.run("s6a", "python3 -c %s" % shlex.quote(SECCOMP_PROBE))
    res = dict(l.split(" ", 1) for l in r.stdout.splitlines() if " " in l)
    hres = dict(l.split(" ", 1) for l in host.stdout.splitlines() if " " in l)
    check("s6_seccomp_denies", r.returncode == 0 and "seccomp=2" in r.stdout
          and all(res.get(n) == "Operation not permitted" for n in ("ptrace", "keyctl", "mount", "umount2", "pivot_root", "process_vm_writev")),
          "sandbox=%s host=%s err=%r" % (res, hres, r.stderr[-300:]))
    check("s6_seccomp_control_on_host", hres.get("ptrace") == "ok" and hres.get("keyctl") == "ok", "host=%s %r" % (hres, host.stderr[-300:]))
    check("s6b_api_network_default_false", (L.folder("s6a") or {}).get("sandbox") == {"network": False}, str((L.folder("s6a") or {}).get("sandbox")))
    # 6. Network: loopback only by default; the host's loopback services are unreachable either way.
    srv = socket.socket()
    srv.bind(("127.0.0.1", 0))
    srv.listen(1)
    port = srv.getsockname()[1]
    probe = ("cut -d: -f1 /proc/net/dev | tail -n +3 | tr -d ' ' | tr '\\n' ' '; echo; python3 -c \"import socket\n"
             "try:\n socket.create_connection(('127.0.0.1', %d), 2); print('HOSTLOOP_REACHED')\nexcept OSError as x: print('HOSTLOOP', x.errno)\"" % port)
    r = L.run("s6a", probe)
    ifs = r.stdout.splitlines()[0].split() if r.stdout else []
    check("s6_network_default_loopback_only", r.returncode == 0 and ifs == ["lo"] and "HOSTLOOP_REACHED" not in r.stdout,
          "ifs=%s out=%r err=%r" % (ifs, r.stdout[-200:], r.stderr[-300:]))
    pf = os.path.join(e.home, "project-net.yml")
    e.as_agent("sh", "-c", "cat > " + pf, inp="version: 1\nproject: p\nlanding:\n  path: %s\n  caches:\n    cc: %s\nsandbox:\n  network: true\n"
               % (e.path, os.path.join(e.X, "train-cc")))
    # pasta maps the gateway's address to the host's loopback unless --no-map-gw: the listener must not
    # be reachable through the gateway either.
    gw = ("python3 -c \"import socket, subprocess\ngw = subprocess.run(['ip', '-4', 'route', 'show', 'default'], capture_output=True, text=True).stdout.split()[2]\n"
          "try:\n socket.create_connection((gw, %d), 2); print('GATEWAY_REACHED_HOST')\nexcept OSError as x: print('GATEWAY', x.errno)\"" % port)
    r = L.run("s6a", probe + "; ip -4 route | grep -c default; " + gw + "; echo cached > %s/mark" % os.path.join(e.X, "train-cc"),
              ("--project-file", pf))
    lines = r.stdout.splitlines()
    ifs = lines[0].split() if lines else []
    check("s6_network_allowed_by_project", r.returncode == 0 and len(ifs) >= 2 and "HOSTLOOP_REACHED" not in r.stdout
          and "GATEWAY_REACHED_HOST" not in r.stdout and "GATEWAY " in r.stdout
          and len(lines) > 2 and lines[2].strip() != "0", "ifs=%s out=%r err=%r" % (ifs, r.stdout[-300:], r.stderr[-400:]))
    srv.close()
    # 7. The agent's own cache: what the sandbox writes at the cache's path lands under --cache-root,
    #    never in the train's directory.
    agent_mark = e.root("cat", os.path.join(L.cache_root, "p", "cc", "mark"), check_rc=False).stdout.strip()
    train = e.root("test", "-e", os.path.join(e.X, "train-cc"), check_rc=False).returncode
    check("s6_agent_cache_namespace", agent_mark == "cached" and train != 0, "agent_mark=%r train_dir_exists=%s" % (agent_mark, train == 0))
    # 8. A second launcher of a held folder is refused, naming the holder.
    p = L.start("s6a", "exec sleep 600")
    holder = L.lease("s6a") or {}
    r = L.run("s6a", "echo SHOULD_NOT_RUN")
    check("s6_second_launcher_refused", r.returncode != 0 and "SHOULD_NOT_RUN" not in r.stdout
          and "leased by pid %s" % holder.get("pid") in r.stderr and holder.get("live") is True,
          "rc=%d holder=%s err=%r" % (r.returncode, holder, r.stderr[-400:]))
    if not holder.get("pid"):
        e.root("kill", "-TERM", str(p.pid), check_rc=False)  # sudo forwards it to the launcher
        p.wait()
        raise SystemExit("no live lease of s6a recorded while its launcher runs: %r" % holder)
    # 9. SIGTERM: the sandbox goes, the lease is released, the folder launches again.
    below = descendants(holder["pid"])
    e.root("kill", "-TERM", str(holder["pid"]))
    rc = p.wait()
    gone = alive(below)
    check("s6_sigterm_releases_lease", rc == 128 + 15 and L.lease_free("s6a") and gone == [],
          "rc=%d free=%s alive=%s below=%d err=%r" % (rc, L.lease_free("s6a"), gone, len(below), p.stderr.read()[-300:]))
    r = L.run("s6a", "git status --porcelain >/dev/null && echo AGAIN")
    check("s6_launch_again_after_sigterm", r.returncode == 0 and "AGAIN" in r.stdout, "rc=%d %r" % (r.returncode, r.stderr[-300:]))
    # 10. SIGKILL of the launcher: the supervisor sees it gone, tears the sandbox down, and the lease's
    #     last descriptor closes with it. Measured: the time until the lease is free.
    p = L.start("s6a", "exec sleep 600")
    holder = L.lease("s6a") or {}
    below = descendants(holder["pid"])
    t0 = time.monotonic()
    e.root("kill", "-KILL", str(holder["pid"]))
    p.wait()
    free_after = None
    for _ in range(100):  # 10 s at most: a lease still held then is a defect, not slowness
        if L.lease_free("s6a"):
            free_after = time.monotonic() - t0
            break
        time.sleep(0.1)
    gone = alive(below)
    check("s6_sigkill_releases_lease", free_after is not None and gone == [],
          "free_after_s=%s alive=%s below=%d" % (free_after and round(free_after, 2), gone, len(below)))
    r = L.run("s6a", "echo AGAIN")
    check("s6_launch_again_after_sigkill", r.returncode == 0 and "AGAIN" in r.stdout, "rc=%d %r" % (r.returncode, r.stderr[-300:]))
    # 11. --release gives the folder back after the sandbox.
    r = L.run("s6r", "true", ("--release",))
    ids = [x["id"] for x in json.loads(e.bs("folder", "ls", "--json").stdout)["folders"]]
    check("s6_release_flag", r.returncode == 0 and "s6r" not in ids, "rc=%d ids=%s err=%r" % (r.returncode, ids, r.stderr[-300:]))
    s6b_tests(e, L, probe)


def s6b_tests(e, L, probe):
    """Slice S6b: the service-side lease and sandbox.network in the project file."""
    # 12. `up` again with sandbox.network: true, a short lease idle time and an idle reap time the
    #     folders exceed at once (section 18).
    pf = os.path.join(e.home, "project-s6b.yml")
    r = e.as_agent("sh", "-c", "cat %s/overlayfs-pipeline.yml > %s && printf '  lease_idle_seconds: 4\n"
                   "sandbox:\n  network: true\n' >> %s && cd %s && %s up -f %s --source ." % (
                       e.src, pf, pf, e.src, os.path.join(e.bin, "bs"), pf), check_rc=False)
    check("s6b_up_accepts_sandbox_network", r.returncode == 0, "rc=%d out=%r err=%r" % (r.returncode, r.stdout[-300:], r.stderr[-600:]))
    bad = e.as_agent("sh", "-c", "cat %s > %s.bad && printf '  bogus: 1\n' >> %s.bad && cd %s && %s up -f %s.bad --source ." % (
        pf, pf, pf, e.src, os.path.join(e.bin, "bs"), pf), check_rc=False)
    check("s6b_up_still_rejects_unknown_sandbox_key", bad.returncode != 0 and "bogus" in bad.stderr, "rc=%d err=%r" % (bad.returncode, bad.stderr[-300:]))
    # 13. The launcher, given no --project-file, takes the policy from the folder API.
    p = L.start("s6l", "exec sleep 600")
    f = L.folder("s6l") or {}
    check("s6b_api_network_true", f.get("sandbox") == {"network": True}, str(f.get("sandbox")))
    r = L.run("s6a", probe)
    ifs = r.stdout.splitlines()[0].split() if r.stdout else []
    check("s6b_network_from_api", r.returncode == 0 and len(ifs) >= 2 and "HOSTLOOP_REACHED" not in r.stdout,
          "ifs=%s out=%r err=%r" % (ifs, r.stdout[-200:], r.stderr[-300:]))
    pfoff = os.path.join(e.home, "project-off.yml")
    e.as_agent("sh", "-c", "printf 'version: 1\nproject: p\nsandbox:\n  network: false\n' > " + pfoff)
    r = L.run("s6a", probe, ("--project-file", pfoff))
    ifs = r.stdout.splitlines()[0].split() if r.stdout else []
    check("s6b_project_file_overrides_api", r.returncode == 0 and ifs == ["lo"], "ifs=%s err=%r" % (ifs, r.stderr[-300:]))
    # 16. The lease API directly: a second holder is refused; a lease not renewed expires after
    #     lease_idle_seconds; another holder may then take it, and unlease by its holder clears it.
    h1 = subprocess.Popen(["sudo", "-n", "-u", AGENT, "sleep", "600"])
    h2 = subprocess.Popen(["sudo", "-n", "-u", AGENT, "sleep", "600"])
    time.sleep(0.3)
    pid1, pid2 = descendants(h1.pid)[-1], descendants(h2.pid)[-1]  # sudo, its monitor, then sleep
    r1 = e.bs("folder", "lease", "s6a", "--pid", str(pid1), "--label", "h1", "--json", check_rc=False)
    r2 = e.bs("folder", "lease", "s6a", "--pid", str(pid2), "--label", "h2", "--json", check_rc=False)
    check("s6b_second_holder_refused", r1.returncode == 0 and r2.returncode != 0 and "leased by pid %d" % pid1 in r2.stderr,
          "r1=%d %r r2=%d %r" % (r1.returncode, r1.stderr[-200:], r2.returncode, r2.stderr[-300:]))
    rk = e.bs("folder", "lease", "s6a", "--pid", "1", "--json", check_rc=False)
    check("s6b_foreign_holder_pid_refused", rk.returncode != 0 and "belongs to uid 0" in rk.stderr, "rc=%d %r" % (rk.returncode, rk.stderr[-300:]))
    time.sleep(5)
    exp = L.lease("s6a") or {}
    r2 = e.bs("folder", "lease", "s6a", "--pid", str(pid2), "--label", "h2", "--json", check_rc=False)
    check("s6b_lease_expires_without_renewal", exp.get("live") is False and "not renewed" in str(exp.get("expired")) and r2.returncode == 0,
          "lease=%s r2=%d %r" % (exp, r2.returncode, r2.stderr[-300:]))
    ru = e.bs("folder", "unlease", "s6a", "--pid", str(pid1), check_rc=False)
    ru2 = e.bs("folder", "unlease", "s6a", "--pid", str(pid2), check_rc=False)
    check("s6b_unlease_by_holder_only", ru.returncode != 0 and ru2.returncode == 0 and L.lease("s6a") is None,
          "other=%d %r holder=%d %r" % (ru.returncode, ru.stderr[-200:], ru2.returncode, ru2.stderr[-200:]))
    for h in (h1, h2):
        e.root("kill", str(descendants(h.pid)[-1]), check_rc=False)
        h.wait()
    # 17. Renewal: a launcher outlives lease_idle_seconds several times over and keeps its lease.
    p = L.start("s6a", "exec sleep 600")
    time.sleep(9)
    kept = L.lease("s6a") or {}
    r = e.bs("folder", "release", "s6a", check_rc=False)
    check("s6b_launcher_renews", kept.get("live") is True and r.returncode != 0, "lease=%s release_rc=%d" % (kept, r.returncode))
    e.root("kill", "-TERM", str(kept.get("pid")))
    p.wait()
    check("s6b_unleased_after_launcher_exit", L.lease("s6a") is None, str(L.lease("s6a")))
    # 18. `up` again with an idle reap time every folder exceeds at once: the folder pass (the
    #     daemon's, and the one run here) reaps each clean folder it sees, except a leased one.
    r = e.as_agent("sh", "-c", "sed 's/lease_idle_seconds: 4/lease_idle_seconds: 4\\n  idle_reap_hours: 0.0001/' %s > %s.reap && cd %s && %s up -f %s.reap --source ." % (
        pf, pf, e.src, os.path.join(e.bin, "bs"), pf), check_rc=False)
    check("s6b_up_idle_reap", r.returncode == 0, "rc=%d err=%r" % (r.returncode, r.stderr[-400:]))
    time.sleep(3)
    # 14. A leased folder: ls names the holder, release refuses naming it, the folder pass keeps it.
    holder = L.lease("s6l") or {}
    text = e.bs("folder", "ls").stdout
    check("s6b_ls_shows_holder", holder.get("live") is True and holder.get("uid") == e.agent_uid
          and "leased\tpid %s" % holder.get("pid") in text, "lease=%s text=%r" % (holder, text[-400:]))
    r = e.bs("folder", "release", "s6l", check_rc=False)
    check("s6b_release_refused_while_leased", r.returncode != 0 and "leased by pid %s" % holder.get("pid") in r.stderr and L.folder("s6l"),
          "rc=%d err=%r" % (r.returncode, r.stderr[-400:]))
    t = L.tick("s6l")
    gone_a = L.folder("s6a") is None
    check("s6b_reaper_keeps_leased", str(t.get("reap", "")).startswith("kept: leased by pid %s" % holder.get("pid")) and L.folder("s6l") and gone_a,
          "tick=%s unleased_s6a_reaped=%s" % (t, gone_a))
    # 15. Holder killed: the lease is free at once, and the folder pass reaps the folder.
    e.root("kill", "-KILL", str(holder.get("pid")))
    p.wait()
    after = L.lease("s6l") or {}
    check("s6b_lease_free_after_holder_killed", after.get("live") is False and "no longer exists" in str(after.get("expired")), str(after))
    t = L.tick("s6l")
    # The daemon's own pass may reap it first; either way it is gone, and was kept while leased.
    check("s6b_reaped_after_holder_killed", L.folder("s6l") is None and t.get("reap") in ("removed", None), "tick=%s" % t)


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--tree")
    a.add_argument("--fuse")
    a.add_argument("--bwrap")
    a.add_argument("--bwrap-package")
    a.add_argument("--root", default="/dev/shm/slice-folder-s6/acc")
    a.add_argument("--only", choices=("unit", "main"))
    a.add_argument("--keep", action="store_true")
    a.add_argument("--cap", default="8388608")
    a.add_argument("--checkpoint-depth", default="24")
    a = a.parse_args()
    unit_tests()
    if a.only != "unit":
        for need in ("tree", "fuse", "bwrap", "bwrap_package"):
            if not getattr(a, need):
                raise SystemExit("agent_sandbox_acceptance: --%s is required for the live tests" % need.replace("_", "-"))
        e = fa.Env(a)
        e.setup()
        try:
            L = Launcher(e, a)
            L.install()
            try:
                main_tests(e, L)
            except SystemExit as x:
                check("harness_completed", False, str(x)[-600:])
        finally:
            if not a.keep:
                e.teardown()
    passed = sum(1 for _, ok in results if ok)
    print("total=%d passed=%d failed=%d" % (len(results), passed, len(results) - passed))
    sys.exit(0 if passed == len(results) else 1)


if __name__ == "__main__":
    main()

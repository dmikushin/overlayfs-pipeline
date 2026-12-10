#!/usr/bin/env python3
"""Acceptance of deploy/workspace.py: named base volumes and workspace containers.

usage: FOLDER_SVC=overlayfs-pipeline-exp-ws workspace_acceptance.py --tree DIR --fuse BINARY --bwrap DIR
                                                                    [--root DIR] [--keep]

DIR holds a built `bs` and the repository's scripts; --bwrap holds _bwrap.so and libbwrap.so.0 of
bubblewrap 54d7fe3a6ca9 or later (parse_config, spawn_config). Environment, disposable service and
users: tests/folder_acceptance.py (Env). The agent user must linger (its own systemd user manager
runs the containers).

Scenario: two volumes (vola, volb) from two Git checkouts; containers c1 and c2 attach both. Each
writes its own files; the writes stay private; `down c1` leaves c2 running and intact; `up c1`
again sees c1's earlier writes; the volumes' published commits, a fresh attachment and the source
checkouts are unchanged. Failed starts leave no record, unit, lease or new folder behind.

Prints PASS/FAIL lines and `total= passed= failed=`; exit 0 when all pass.
"""
import argparse
import json
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import folder_acceptance as fa  # noqa: E402
from folder_acceptance import AGENT, check, results  # noqa: E402

CONTAINER = """\
volumes:
  - name: vola
    target: /a
  - name: volb
    target: /b
options:
  - ro-bind: [/usr, /usr]
  - symlink: [usr/bin, /bin]
  - symlink: [usr/lib, /lib]
  - symlink: [usr/lib, /lib64]
  - proc: [/proc]
  - dev: [/dev]
  - setenv: [WHO, {who}]
command: [/usr/bin/sh, -c, '{script}']
"""

FIRST = ('test "$(cat /a/a.txt)" = A0 && test "$(cat /b/b.txt)" = B0 && echo $WHO > /a/who && '
         'echo $WHO > /b/who && mkdir -p /a/mine-$WHO && echo x > /a/mine-$WHO/f && exec sleep infinity')
AGAIN = ('test "$(cat /a/who)" = $WHO && test "$(cat /b/who)" = $WHO && test -f /a/mine-$WHO/f && '
         'echo again > /a/again && exec sleep infinity')


class WsEnv(fa.Env):
    def fixture(self):
        script = r'''
set -eu
for v in a b; do
  d="$H/src-$v"; git init -q -b main "$d"; echo "${v}0" | tr a-z A-Z > "$d/$v.txt"
  git -C "$d" add -A; git -C "$d" commit -qm "base $v"
done
'''
        self.as_agent("env", "H=" + self.home, "sh", "-c", script)
        self.root("install", "-m", "0755", os.path.join(os.path.dirname(HERE), "deploy", "workspace.py"),
                  os.path.join(self.bin, "workspace.py"))
        self.agent_xdg = "/run/user/%d" % self.agent_uid

    def ws(self, *args, **kw):
        py = os.path.join(self.bin, "py")
        return self.as_agent("env", "XDG_RUNTIME_DIR=" + self.agent_xdg,
                             "DBUS_SESSION_BUS_ADDRESS=unix:path=%s/bus" % self.agent_xdg,
                             "BWRAP_PYTHON=" + py, "LD_LIBRARY_PATH=" + py, "WORKSPACE_VOLUME_ROOT=" + self.bp,
                             "python3", os.path.join(self.bin, "workspace.py"), "--client", os.path.join(self.bin, "bs"),
                             *args, **kw)

    def unit(self, name):
        return self.as_agent("env", "XDG_RUNTIME_DIR=" + self.agent_xdg,
                             "DBUS_SESSION_BUS_ADDRESS=unix:path=%s/bus" % self.agent_xdg,
                             "systemctl", "--user", "is-active", "overlayfs-workspace-%s.service" % name,
                             check_rc=False).stdout.strip()

    def folders(self):
        return {f["id"]: f for f in json.loads(self.bs("folder", "ls", "--json").stdout).get("folders") or []}

    def cat(self, path):
        r = self.as_agent("cat", path, check_rc=False)
        return r.stdout.strip() if r.returncode == 0 else None

    def write_container(self, name, who, script):
        path = os.path.join(self.home, name + ".yml")
        self.as_agent("sh", "-c", 'cat > "$1"', "sh", path, inp=CONTAINER.format(who=who, script=script))
        return path

    def teardown(self, quiet=False):
        if hasattr(self, "agent_xdg"):
            for name in ("c1", "c2", "c3", "c4", "hello", "hello-split"):
                self.ws("down", name, check_rc=False)
        super().teardown(quiet)


def wait_file(e, path, present=True):
    for _ in range(200):
        if (e.cat(path) is not None) == present:
            return True
        time.sleep(0.05)
    return False


def attachment(e, name, volume):
    rec = json.loads(e.as_agent("cat", os.path.join(e.home, ".local/state/overlayfs-pipeline/workspaces", name + ".json")).stdout)
    fid = [a["folder"] for a in rec["attachments"] if a["volume"] == volume][0]
    return fid, e.folders()[fid]["mount"]


def scenario(e):
    canon = {}
    for v in ("a", "b"):
        r = e.ws("volume", "create", "vol" + v, os.path.join(e.home, "src-" + v), check_rc=False)
        check("volume_create_vol%s" % v, r.returncode == 0, (r.stdout + r.stderr)[-400:])
        canon[v] = e.as_svc("git", "--git-dir", os.path.join(e.svc, "projects", "vol%s.git" % v),
                            "rev-parse", "refs/heads/published").stdout.strip()
    heads = {v: e.as_agent("git", "-C", os.path.join(e.home, "src-" + v), "rev-parse", "HEAD").stdout.strip() for v in "ab"}
    check("volume_published_is_source_head", canon == heads, "%s %s" % (canon, heads))

    for name in ("c1", "c2"):
        r = e.ws("up", "-f", e.write_container(name, name, FIRST), "--name", name, check_rc=False)
        check("up_%s" % name, r.returncode == 0 and e.unit(name) == "active", (r.stdout + r.stderr)[-600:])
    m = {(n, v): attachment(e, n, v) for n in ("c1", "c2") for v in ("vola", "volb")}
    check("four_distinct_uppers", len({fid for fid, _ in m.values()}) == 4, str(m))
    for n in ("c1", "c2"):
        ok = wait_file(e, m[(n, "vola")][1] + "/who") and wait_file(e, m[(n, "volb")][1] + "/who")
        check("private_write_%s" % n, ok and e.cat(m[(n, "vola")][1] + "/who") == n and e.cat(m[(n, "volb")][1] + "/who") == n,
              "a=%s b=%s" % (e.cat(m[(n, "vola")][1] + "/who"), e.cat(m[(n, "volb")][1] + "/who")))
    check("c1_write_invisible_to_c2", e.cat(m[("c2", "vola")][1] + "/mine-c1/f") is None
          and e.cat(m[("c1", "vola")][1] + "/mine-c2/f") is None, "")
    f = e.folders()
    check("leases_live_while_up", all((f[fid].get("lease") or {}).get("live") for fid, _ in m.values()),
          str({fid: f[fid].get("lease") for fid, _ in m.values()}))
    ps = e.ws("ps").stdout
    check("ps_lists_both_active", all(any(l.startswith(n + "\t") and "\tactive\t" in l for l in ps.splitlines()) for n in ("c1", "c2")), ps)

    r = e.ws("down", "c1", check_rc=False)
    f = e.folders()
    check("down_c1", r.returncode == 0 and e.unit("c1") in ("inactive", "unknown")
          and all(not (f[m[("c1", v)][0]].get("lease") or {}) for v in ("vola", "volb")), (r.stdout + r.stderr)[-400:])
    check("down_c1_keeps_uppers", all(m[("c1", v)][0] in f for v in ("vola", "volb"))
          and e.cat(m[("c1", "vola")][1] + "/mine-c1/f") == "x", "")
    check("c2_unaffected_by_down_c1", e.unit("c2") == "active" and e.cat(m[("c2", "volb")][1] + "/who") == "c2"
          and all((f[m[("c2", v)][0]].get("lease") or {}).get("live") for v in ("vola", "volb")), e.unit("c2"))
    check("ps_after_down", any(l.startswith("c1\t") and "\tactive\t" not in l for l in e.ws("ps").stdout.splitlines()), "")

    r = e.ws("up", "-f", e.write_container("c1", "c1", AGAIN), "--name", "c1", check_rc=False)
    again = wait_file(e, m[("c1", "vola")][1] + "/again")
    check("restart_preserves_data", r.returncode == 0 and again and e.unit("c1") == "active"
          and attachment(e, "c1", "vola")[0] == m[("c1", "vola")][0], (r.stdout + r.stderr)[-400:])
    r = e.ws("up", "-f", e.write_container("c1", "c1", AGAIN), "--name", "c1", check_rc=False)
    check("second_up_refused_while_up", r.returncode != 0 and "already up" in r.stderr and e.unit("c1") == "active", r.stderr[-300:])

    # Failed starts unwind: a missing volume after a good one, and a native configuration the
    # bubblewrap parser refuses (nothing reserved at all).
    before = set(e.folders())
    bad = e.write_container("c3", "c3", FIRST).replace("c3.yml", "c3bad.yml")
    e.as_agent("sh", "-c", 'sed "s/name: volb/name: nosuchvol/" "$1" > "$2"', "sh", os.path.join(e.home, "c3.yml"), bad)
    r = e.ws("up", "-f", bad, "--name", "c3", check_rc=False)
    rec = e.as_agent("test", "-e", os.path.join(e.home, ".local/state/overlayfs-pipeline/workspaces/c3.json"), check_rc=False)
    check("failed_up_unwinds", r.returncode != 0 and set(e.folders()) == before and rec.returncode != 0
          and e.unit("c3") in ("inactive", "unknown"), r.stderr[-400:])
    e.as_agent("sh", "-c", 'sed "s/ro-bind:/no-such-option:/" "$1" > "$2"', "sh", os.path.join(e.home, "c3.yml"), bad)
    r = e.ws("up", "-f", bad, "--name", "c3", check_rc=False)
    check("native_parse_error_refused", r.returncode != 0 and set(e.folders()) == before, r.stderr[-300:])
    # A sandbox that dies at once: the start is unwound (unit gone, leases dropped, new folders released).
    e.as_agent("sh", "-c", 'sed "s|command: .*|command: [/nonexistent]|" "$1" > "$2"', "sh", os.path.join(e.home, "c3.yml"), bad)
    r = e.ws("up", "-f", bad, "--name", "c4", check_rc=False)
    for _ in range(200):
        if e.unit("c4") not in ("active", "activating", "deactivating"):
            break
        time.sleep(0.05)
    f = e.folders()
    c4 = [fid for fid in f if fid not in before]
    check("dying_sandbox_drops_leases", e.unit("c4") in ("inactive", "unknown", "failed")
          and len(c4) == 2 and all(not (f[fid].get("lease") or {}).get("live") for fid in c4),
          "rc=%d unit=%s c4=%s" % (r.returncode, e.unit("c4"), {fid: f[fid].get("lease") for fid in c4}))
    e.ws("down", "c4")

    for v, mark in (("a", "A0"), ("b", "B0")):
        now = e.as_svc("git", "--git-dir", os.path.join(e.svc, "projects", "vol%s.git" % v), "rev-parse", "refs/heads/published").stdout.strip()
        clean = e.as_agent("git", "-C", os.path.join(e.home, "src-" + v), "status", "--porcelain").stdout
        fresh = json.loads(e.bs("folder", "create", "--project", "vol" + v, "--name", "fresh" + v, "--json").stdout)
        names = sorted(os.path.basename(p) for p in e.as_agent("ls", "-A", fresh["mount"]).stdout.split())
        content = e.cat(fresh["mount"] + "/%s.txt" % v)
        e.bs("folder", "release", "fresh" + v)
        check("base_vol%s_unchanged" % v, now == canon[v] and clean == "" and content == mark
              and not any(n in names for n in ("who", "again", "mine-c1", "mine-c2")),
              "published=%s source_clean=%r fresh=%s %s" % (now == canon[v], clean, content, names))

    for n in ("c1", "c2"):
        e.ws("down", n)
    f = e.folders()
    check("all_down_no_leases_uppers_kept", all(fid in f and not f[fid].get("lease") for fid, _ in m.values())
          and e.unit("c2") in ("inactive", "unknown"), "")


def example_hello(e):
    """examples/hello as its README runs it: volume, container, down, restart sees the marker."""
    repo = os.path.dirname(HERE)
    d = os.path.join(e.home, "hello")
    e.root("cp", "-r", os.path.join(repo, "examples", "hello"), d)
    e.root("chown", "-R", "%d:%d" % (e.agent_uid, e.agent_uid), d)
    e.as_agent("sh", "-ec", 'cd "$1"; git init -q -b main; git add .; git commit -qm "Initial example"', "sh", d)
    r = e.ws("volume", "create", "example-hello", d, check_rc=False)
    check("example_volume_create", r.returncode == 0, r.stderr[-300:])
    yml = os.path.join(d, "container.yml")
    r = e.ws("up", "-f", yml, "--name", "hello", check_rc=False)
    fid, mount = attachment(e, "hello", "example-hello")
    built = wait_file(e, mount + "/build/demo-marker")
    check("example_builds_in_container", r.returncode == 0 and built and e.as_agent("test", "-x", mount + "/build/hello", check_rc=False).returncode == 0
          and e.as_agent("test", "!", "-e", d + "/build", check_rc=False).returncode == 0, r.stderr[-300:])
    e.ws("down", "hello")
    e.as_agent("rm", mount + "/build/hello")  # the restart must rebuild it, and still find the marker
    r = e.ws("up", "-f", yml, "--name", "hello", check_rc=False)
    rebuilt = False
    for _ in range(400):
        if e.as_agent("test", "-x", mount + "/build/hello", check_rc=False).returncode == 0:
            rebuilt = True
            break
        time.sleep(0.05)
    log = e.as_agent("env", "XDG_RUNTIME_DIR=" + e.agent_xdg, "journalctl", "--user", "-u", "overlayfs-workspace-hello.service",
                     "--no-pager", "-o", "cat", check_rc=False).stdout
    check("example_restart_keeps_marker", r.returncode == 0 and rebuilt and e.cat(mount + "/build/demo-marker") == "Saved in the hello container",
          "journal_tail=%r" % log[-300:])
    e.ws("down", "hello")


def example_hello_two_volumes(e):
    """Rebuild in a fresh /tmp and verify the compiler cache survives down/up."""
    examples = os.path.join(os.path.dirname(HERE), "examples")
    src, cache = os.path.join(e.home, "hello-src"), os.path.join(e.home, "hello-ccache")
    e.as_agent("mkdir", src, cache)
    for name in ("CMakeLists.txt", "hello.c"):
        e.root("install", "-m", "0644", os.path.join(examples, "hello-two-volumes", name), os.path.join(src, name))
    for base in (src, cache):
        e.as_agent("git", "-C", base, "init", "-q", "-b", "main")
        e.as_agent("git", "-C", base, "add", ".")
        e.as_agent("git", "-C", base, "commit", "-qm", "Base", "--allow-empty")
    e.ws("volume", "create", "hello-src", src)
    e.ws("volume", "create", "hello-ccache", cache)
    yml = os.path.join(e.home, "hello-split.yml")
    e.root("install", "-m", "0644", os.path.join(examples, "hello-two-volumes", "container.yml"), yml)
    prev_mount = None
    for stage in ("cold", "warm"):
        e.ws("up", "-f", yml, "--name", "hello-split")
        _, mount = attachment(e, "hello-split", "hello-ccache")
        report = mount + "/demo-stats"
        if not wait_file(e, report):
            raise AssertionError("hello-split: build did not produce ccache statistics")
        stats = dict(line.split() for line in e.cat(report).splitlines())
        hits = int(stats["direct_cache_hit"]) + int(stats["preprocessed_cache_hit"])
        misses = int(stats["cache_miss"])
        check("hello_split_" + stage, misses == 1 and hits == int(stage == "warm")
              and (prev_mount is None or mount == prev_mount), "hits=%d misses=%d" % (hits, misses))
        prev_mount = mount
        e.ws("down", "hello-split")
        e.as_agent("rm", report)
    _, source_mount = attachment(e, "hello-split", "hello-src")
    clean = all(e.as_agent("test", "!", "-e", path, check_rc=False).returncode == 0
                for path in (source_mount + "/CMakeCache.txt", source_mount + "/build", cache + "/demo-stats"))
    check("hello_split_outputs_stay_off_source", clean, "")


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--tree", required=True)
    a.add_argument("--fuse", required=True)
    a.add_argument("--bwrap", required=True)
    a.add_argument("--root", default="/dev/shm/ws-acc")
    a.add_argument("--keep", action="store_true")
    a.add_argument("--cap", default="67108864")
    a.add_argument("--checkpoint-depth", default="24")
    a = a.parse_args()
    if AGENT != "overlayfs-pipeline-exp-ws-agent" and not os.environ.get("FOLDER_SVC"):
        raise SystemExit("workspace_acceptance: set FOLDER_SVC to the disposable service user")
    e = WsEnv(a)
    e.setup()
    try:
        try:
            scenario(e)
        except (SystemExit, Exception) as x:
            check("harness_completed", False, str(x)[-800:])
    finally:
        if not a.keep:
            e.teardown()
    passed = sum(1 for _, ok in results if ok)
    print("total=%d passed=%d failed=%d" % (len(results), passed, len(results) - passed))
    sys.exit(0 if passed == len(results) else 1)


if __name__ == "__main__":
    main()

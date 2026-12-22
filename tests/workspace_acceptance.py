#!/usr/bin/env python3
"""Acceptance of the workspace command (internal/engine, the workspace program): named git bases and workspace containers.

usage: FOLDER_SVC=overlayfs-pipeline-exp-ws workspace_acceptance.py --tree DIR --fuse BINARY --bwrap DIR --bwrap-bin BIN
                                                                    [--redis-server BIN --storage-helper BIN --demo-home DIR]
                                                                    [--root DIR] [--keep]

DIR holds a built `bs` and the repository's scripts; the same binary is installed as `workspace`,
which is what the scenario runs. --bwrap holds _bwrap.so and libbwrap.so.0 for the fixture's
sandboxes; --bwrap-bin is the bwrap executable the workspace commands validate with `--check` and
run the containers with (bubblewrap b1-config-check 4e6a68f or later). Environment, disposable
service and users: tests/folder_acceptance.py (Env). The agent user must linger (its own systemd
user manager runs the containers).

Scenario: two git bases (vola, volb) from two Git checkouts; containers c1 and c2 attach both. Each
writes its own files; the writes stay private; `down c1` leaves c2 running and intact; `up c1`
again sees c1's earlier writes; the git bases' published commits, a fresh attachment and the source
checkouts are unchanged. Failed starts leave no record, unit, lease or new folder behind.

Then examples/hello-two-gits/run.sh runs against the same service (shared_cache_demo); it needs
--redis-server, --storage-helper, --bwrap-bin and --demo-home and fails when they are missing.

Prints PASS/FAIL lines and `total= passed= failed=`; exit 0 when all pass.
"""
import argparse
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import folder_acceptance as fa  # noqa: E402
from folder_acceptance import AGENT, check, results  # noqa: E402

CONTAINER = """\
gits:
  - name: vola
    target: /a
  - name: volb
    target: /b
options:
  - ro-bind: [/usr, /usr]
  - symlink: [usr/bin, /bin]
  - symlink: [usr/lib, /lib]
  - symlink: [{lib64}, /lib64]
  - proc: [/proc]
  - dev: [/dev]
  - setenv: [WHO, {who}]
command: [/usr/bin/sh, -c, '{script}']
"""

# The options of a container without its gits, with the host's own links into /usr: Debian's /lib64 is
# usr/lib64 (the ELF interpreter), Arch's is usr/lib.
NATIVE = ("options:\n  - ro-bind: [/usr, /usr]\n" +
          "".join("  - symlink: [%s, %s]\n" % (os.readlink(d), d) for d in ("/bin", "/lib", "/lib64")) +
          "  - proc: [/proc]\n  - dev: [/dev]\n")

FIRST = ('echo container-$WHO-started && test "$(cat /a/a.txt)" = A0 && test "$(cat /b/b.txt)" = B0 && '
         'echo $WHO > /a/who && echo $WHO > /b/who && mkdir -p /a/mine-$WHO && echo x > /a/mine-$WHO/f && '
         'exec sleep infinity')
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
        # The user's program (cmd/workspace, R3): the workspace commands, with no
        # argv[0] dispatch left to decide what a binary does.
        if not self.a.bwrap_bin:
            raise SystemExit("workspace_acceptance: --bwrap-bin is required: the workspace commands run the bwrap "
                             "binary with `--check`, not the Python module")
        self.root("install", "-m", "0755", os.path.join(self.a.tree, "workspace"),
                  os.path.join(self.bin, "workspace"))
        self.agent_xdg = "/run/user/%d" % self.agent_uid

    def ws(self, *args, **kw):
        return self.as_agent("env", "XDG_RUNTIME_DIR=" + self.agent_xdg,
                             "DBUS_SESSION_BUS_ADDRESS=unix:path=%s/bus" % self.agent_xdg,
                             "BWRAP_BIN=" + self.a.bwrap_bin, "WORKSPACE_GIT_ROOT=" + os.path.join(self.bp, "gits"),
                             os.path.join(self.bin, "workspace"), *args, **kw)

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

    def write_container(self, name, who, script, extra=""):
        path = os.path.join(self.home, name + ".yml")
        self.as_agent("sh", "-c", 'cat > "$1"', "sh", path, inp=CONTAINER.format(who=who, script=script, lib64=os.readlink("/lib64")) + extra)
        return path

    def teardown(self, quiet=False):
        if hasattr(self, "agent_xdg"):
            for name in ("c1", "c2", "c3", "c4", "o1", "o2", "o3", "o4"):
                self.ws("down", name, check_rc=False)
        super().teardown(quiet)


def write_document(e, name, who, script, extra=""):
    """A container document of this scenario's OWN shape: gits and overlays as block sequences and the
    native options as a block sequence of single-key mappings. (CONTAINER above is the flow form the
    first scenario uses.)"""
    text = ("gits:\n  - name: vola\n    target: /a\n" + extra +
            "options:\n  - ro-bind: [/usr, /usr]\n  - symlink: [usr/bin, /bin]\n  - symlink: [usr/lib, /lib]\n"
            "  - symlink: [" + os.readlink("/lib64") + ", /lib64]\n  - proc: [/proc]\n  - dev: [/dev]\n  - setenv: [WHO, " + who + "]\n"
            "command: [/usr/bin/sh, -c, '" + script + "']\n")
    path = os.path.join(e.home, name + ".yml")
    e.as_agent("sh", "-c", 'cat > "$1"', "sh", path, inp=text)
    return path


def wait_file(e, path, present=True):
    for _ in range(200):
        if (e.cat(path) is not None) == present:
            return True
        time.sleep(0.05)
    return False


def attachment(e, name, git):
    rec = json.loads(e.as_agent("cat", os.path.join(e.home, ".local/state/overlayfs-pipeline/workspaces", name + ".json")).stdout)
    fid = [a["folder"] for a in rec["attachments"] if a["git"] == git][0]
    return fid, e.folders()[fid]["mount"]


def scenario(e):
    canon = {}
    for v in ("a", "b"):
        r = e.ws("git", "create", "vol" + v, os.path.join(e.home, "src-" + v), check_rc=False)
        check("git_create_vol%s" % v, r.returncode == 0, (r.stdout + r.stderr)[-400:])
        canon[v] = e.as_svc("git", "--git-dir", os.path.join(e.svc, "projects", "vol%s.git" % v),
                            "rev-parse", "refs/heads/published").stdout.strip()
    heads = {v: e.as_agent("git", "-C", os.path.join(e.home, "src-" + v), "rev-parse", "HEAD").stdout.strip() for v in "ab"}
    check("git_published_is_source_head", canon == heads, "%s %s" % (canon, heads))

    # A base may be deleted only by the uid that created it (ruling R2): the
    # pair's service user is another uid on the same socket, and the daemon
    # refuses its purge naming the agent's uid. vola has no folders yet, so the
    # client-side folder check passes and the refusal is the daemon's.
    r = e.as_svc("env", "BUILD_SNAPSHOTTER_CONTROL=" + fa.RUN + "/control.sock",
                 os.path.join(e.bin, "workspace"), "git", "rm", "vola", check_rc=False)
    listed = e.ws("git", "ls").stdout
    check("git_rm_refused_for_another_uid",
          r.returncode != 0 and ("created by uid %d" % e.agent_uid) in r.stderr and "vola" in listed,
          "rc=%d err=%r ls=%r" % (r.returncode, r.stderr[-500:], listed))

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

    # logs (WORKSPACE-SPEC §4): the sandbox's own output from its unit's journal, then the exit
    # result systemd recorded (the manager's own properties, not a file this tool writes).
    r = e.ws("logs", "c2", check_rc=False)
    check("logs_shows_output_and_result", r.returncode == 0 and "container-c2-started" in r.stdout
          and "result=" in r.stdout, "rc=%d out=%r err=%r" % (r.returncode, r.stdout[-400:], r.stderr[-300:]))

    # Failed starts unwind: a missing git base after a good one, and a native configuration the
    # Failed starts unwind: a missing git base after a good one, and a native configuration the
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

    # git ls (WORKSPACE-SPEC §4): every base, with the caller's folders counted by the base
    # each names (checked against folder ls, not against a number: the scenario leaves folders of
    # the failed starts behind too).
    listed = e.folders()
    want = {"vola": sum(1 for f in listed.values() if f.get("project") == "vola"),
            "volb": sum(1 for f in listed.values() if f.get("project") == "volb")}
    r = e.ws("git", "ls", check_rc=False)
    rows = dict(l.split("\t") for l in r.stdout.splitlines()[1:] if l)
    check("git_ls_lists_bases", r.returncode == 0 and rows == {k: str(v) for k, v in want.items()},
          "rc=%d out=%r want=%s err=%r" % (r.returncode, r.stdout[-400:], want, r.stderr[-300:]))

    # rm (WORKSPACE-SPEC §4): the folders hold c1's writes, so without --discard it refuses; with
    # it the record, the folders and their leases go and the git bases (vola, volb) stay.
    c1_folders = {m[("c1", v)][0] for v in ("vola", "volb")}
    rec_path = os.path.join(e.home, ".local/state/overlayfs-pipeline/workspaces/c1.json")
    r = e.ws("rm", "c1", check_rc=False)
    rec = e.as_agent("test", "-e", rec_path, check_rc=False)
    check("rm_refuses_retained_changes", r.returncode != 0 and "--discard" in r.stderr and rec.returncode == 0
          and c1_folders <= set(e.folders()), "rc=%d err=%r" % (r.returncode, r.stderr[-400:]))
    r = e.ws("rm", "--discard", "c1", check_rc=False)
    rec = e.as_agent("test", "-e", rec_path, check_rc=False)
    left = set(e.folders())
    c2_folders = {m[("c2", v)][0] for v in ("vola", "volb")}
    check("rm_discard_removes_container", r.returncode == 0 and rec.returncode != 0
          and not (c1_folders & left) and c2_folders <= left and "c2" in e.ws("ps").stdout,
          "rc=%d err=%r left=%s" % (r.returncode, r.stderr[-400:], c1_folders & left))

    # git rm (WORKSPACE-SPEC §4): c2's folders still reference both bases, so volb is refused
    # and named with its container; once c2 is discarded, the base goes and git ls says so.
    r = e.ws("git", "rm", "volb", check_rc=False)
    listed = e.ws("git", "ls").stdout
    check("git_rm_refuses_referenced", r.returncode != 0 and "container c2" in r.stderr
          and "volb\t2" in listed, "rc=%d err=%r ls=%r" % (r.returncode, r.stderr[-400:], listed))
    # c4's record names the folders the dying-sandbox start left, so it goes too.
    for name in ("c2", "c4"):
        r = e.ws("rm", "--discard", name, check_rc=False)
        if r.returncode != 0:
            check("git_rm_removes_unreferenced", False, "rm --discard %s: %r" % (name, r.stderr[-300:]))
            break
    else:
        r = e.ws("git", "rm", "volb", check_rc=False)
        listed = e.ws("git", "ls").stdout
        check("git_rm_removes_unreferenced", r.returncode == 0 and "volb" not in listed and "vola" in listed,
              "rc=%d err=%r ls=%r" % (r.returncode, r.stderr[-400:], listed))

    # Ruling R2, the paths a client-only run cannot reach: the operator's own
    # purge, the daemon's refusal of a base another caller still has a folder
    # on, and a record without an owner. `svc` is the service user, whose
    # commands run with -config, so it is the operator and has no peer.
    svc_bin = os.path.join(e.bin, "workspaced")

    def svc(*args, **kw):
        return e.as_svc(svc_bin, *args, **kw)

    # A base the agent owns, with a folder of the service user on it: the
    # agent's purge passes its own folder check (it sees none of that uid's)
    # and the daemon refuses it, naming the other caller's folder.
    created = e.ws("git", "create", "volc", os.path.join(e.home, "src-a"), check_rc=False)
    made = svc("folder", "-config", e.config, "-op", "create", "-project", "volc", "-json", check_rc=False)
    fid = ""
    try:
        fid = json.loads(made.stdout).get("id", "")
    except ValueError:
        pass
    refused = e.ws("git", "rm", "volc", check_rc=False) if created.returncode == 0 and fid else None
    listed = e.ws("git", "ls").stdout
    check("purge_refused_for_another_callers_folder",
          refused is not None and refused.returncode != 0 and fid in refused.stderr and "volc" in listed,
          "create=%r folder_rc=%r folder_out=%r folder_err=%r rc=%r err=%r ls=%r" % (
              created.returncode, made.returncode, made.stdout[-300:], made.stderr[-500:],
              refused is not None and refused.returncode,
              refused is not None and refused.stderr[-500:], listed))

    # The operator purges that base, owner and all, once the folder is gone.
    released = svc("folder", "-config", e.config, "-op", "release", "-id", fid, check_rc=False) if fid else None
    purged = svc("down", "-config", e.config, "-project", "volc", "-purge", check_rc=False) if released is not None else None
    listed = e.ws("git", "ls").stdout
    check("operator_purges_owned_base",
          purged is not None and purged.returncode == 0 and "volc" not in listed,
          "release=%r purge_rc=%r out=%r err=%r ls=%r" % (released is not None and released.returncode,
                                                          purged is not None and purged.returncode,
                                                          purged is not None and purged.stdout[-300:],
                                                          purged is not None and purged.stderr[-300:], listed))

    # A record from before the owner field: with no owner written, a client's
    # purge is refused as operator-only, and the operator can still remove it.
    created = e.ws("git", "create", "vold", os.path.join(e.home, "src-a"), check_rc=False)
    record = os.path.join(e.svc, "projects", "vold.json")
    stripped = e.as_svc("python3", "-c",
                        "import json, sys\np = sys.argv[1]\nd = json.load(open(p))\nd.pop('owner', None)\n"
                        "open(p, 'w').write(json.dumps(d) + chr(10))", record, check_rc=False)
    refused = e.ws("git", "rm", "vold", check_rc=False) if stripped.returncode == 0 else None
    listed = e.ws("git", "ls").stdout
    ok = refused is not None and refused.returncode != 0 and "no recorded owner" in refused.stderr and "vold" in listed
    purged = svc("down", "-config", e.config, "-project", "vold", "-purge", check_rc=False) if ok else None
    listed = e.ws("git", "ls").stdout
    check("purge_refused_without_owner",
          ok and purged is not None and purged.returncode == 0 and "vold" not in listed,
          "create=%r strip=%r rc=%r err=%r operator=%r ls=%r" % (
              created.returncode, stripped.returncode, refused is not None and refused.returncode,
              refused is not None and refused.stderr[-500:], purged is not None and purged.returncode, listed))


def overlay_document(name, who, script, extra=""):
    """The o1 document: version and project, gits and overlays as block sequences, the native options as
    single-key mappings."""
    return ("gits:\n  - name: vola\n    target: /a\n" + extra +
            "options:\n  - ro-bind: [/usr, /usr]\n  - symlink: [usr/bin, /bin]\n  - symlink: [usr/lib, /lib]\n"
            "  - symlink: [" + os.readlink("/lib64") + ", /lib64]\n  - proc: [/proc]\n  - dev: [/dev]\n  - setenv: [WHO, " + who + "]\n"
            "command: [/usr/bin/sh, -c, '" + script + "']\n")


def overlay_scenario(e):
    """O5: overlay bases on the user surface. `overlay create` tars a directory and sends it
    with up -kind overlay; ls and rm are the git words; a container with `overlays:` and `gits:`
    binds both, with private writes on both, no repository bind from the overlay, and rm refused
    while a container references the base."""
    src = os.path.join(e.home, "overlay-src")
    r = e.as_agent("sh", "-c", 'set -eu; d="$1"; mkdir -p "$d/sub"; echo O0 > "$d/o.txt"; '
                              'echo S0 > "$d/sub/s.txt"; ln -s o.txt "$d/link"; mkdir "$d/empty"',
                   "sh", src, check_rc=False)
    check("overlay_fixture", r.returncode == 0, r.stderr[-300:])
    r = e.ws("overlay", "create", "ovl1", src, check_rc=False)
    check("overlay_create", r.returncode == 0 and "up" in (r.stdout + r.stderr), (r.stdout + r.stderr)[-500:])

    # The same TREES under another name read differently (a git base must not be
    # listed by overlay ls, and vice versa).
    r = e.ws("git", "create", "gvol", os.path.join(e.home, "src-a"), check_rc=False)
    check("git_create_beside_overlay", r.returncode == 0, (r.stdout + r.stderr)[-400:])

    listed = e.ws("overlay", "ls", check_rc=False).stdout
    rows = dict(l.split("\t") for l in listed.splitlines()[1:] if l)
    check("overlay_ls_lists_base", "ovl1" in rows and "gvol" not in rows, "out=%r" % listed[-400:])

    # The same directory again: the tar's hash is the current version's, so it is a no-op.
    r = e.ws("overlay", "create", "ovl1", src, check_rc=False)
    check("overlay_create_is_noop_on_same_tree", r.returncode == 0 and "up to date" in (r.stdout + r.stderr),
          (r.stdout + r.stderr)[-400:])

    # A socket in the tree is refused, naming it, before anything is sent. The executor is
    # checked first and says so: the agent's environment is /usr/bin only, so the program that
    # makes the socket is chosen explicitly from the agent's PATH, and the check fails as "the
    # executor is missing" rather than posing as a refusal when it is.
    bad = os.path.join(e.home, "overlay-bad")
    py = e.as_agent("sh", "-c", 'command -v python3 || command -v python', check_rc=False)
    py = py.stdout.strip().splitlines()[0] if py.returncode == 0 and py.stdout.strip() else ""
    if not py:
        check("overlay_create_refuses_a_socket", False, "no python3/python in the agent's PATH (/usr/bin): the socket fixture has no executor")
    else:
        made = e.as_agent("sh", "-c", 'set -eu; d="$1"; exe="$2"; mkdir -p "$d"; chmod 777 "$d"; '
                                      '"$exe" -c \'import socket,sys; s=socket.socket(socket.AF_UNIX); s.bind(sys.argv[1])\' '
                                      '"$d/s.sock" && chmod 666 "$d/s.sock"', "sh", bad, py, check_rc=False)
        if made.returncode != 0:
            check("overlay_create_refuses_a_socket", False, "the executor %s could not make the socket: %r" % (py, made.stderr[-300:]))
        else:
            r = e.ws("overlay", "create", "ovlbad", bad, check_rc=False)
            # The reason does reach the client here: its log line of the refused call,
            # "overlay create: s.sock is a S---------; an overlay base takes regular files,
            # directories and symbolic links". The check pins the exit and that reason; it
            # says nothing about a client that stays silent (measured once with a stale
            # binary, which is why the wording is checked rather than assumed).
            check("overlay_create_refuses_a_socket", r.returncode != 0 and "overlay create" in r.stderr,
                  "executor=%s %r" % (py, r.stderr[-400:]))

    # A container with the overlay and one git: both bound, writes private.
    meta = "overlays:\n  - name: ovl1\n    target: /o\n"
    script = ('echo o-$WHO > /o/who && test "$(cat /o/o.txt)" = O0 && test "$(cat /o/link)" = O0 && '
              'echo g-$WHO > /a/who && test "$(cat /a/a.txt)" = A0 && exec sleep infinity')
    doc = write_document(e, "o1", "o1", script, extra=meta)
    r = e.ws("up", "-f", doc, "--name", "o1", check_rc=False)
    check("overlay_up", r.returncode == 0 and e.unit("o1") == "active", (r.stdout + r.stderr)[-600:])
    rec = json.loads(e.as_agent("cat", os.path.join(e.home, ".local/state/overlayfs-pipeline/workspaces/o1.json")).stdout)
    kinds = sorted((a.get("kind") or "git") for a in rec["attachments"])
    check("overlay_attachment_kind_recorded", kinds == ["git", "overlay"], str(rec["attachments"])[:400])
    fid = [a["folder"] for a in rec["attachments"] if (a.get("kind") or "git") == "overlay"][0]
    view = e.folders().get(fid) or {}
    mnt = view.get("mount") or ""
    check("overlay_bound_no_repository", mnt != "" and not view.get("repo"),
          "folder=%s repo=%r mount=%r" % (fid, view.get("repo"), mnt))
    ok = wait_file(e, mnt + "/who") if mnt else False
    check("overlay_private_write", ok and e.cat(mnt + "/who") == "o-o1", e.cat(mnt + "/who") if mnt else None)
    gid = [a["folder"] for a in rec["attachments"] if (a.get("kind") or "git") == "git"][0]
    gmnt = (e.folders().get(gid) or {}).get("mount") or ""
    check("git_beside_overlay_bound", gmnt != "" and wait_file(e, gmnt + "/who") and e.cat(gmnt + "/who") == "g-o1",
          e.cat(gmnt + "/who") if gmnt else None)

    # rm refuses while the container references the base, naming it.
    r = e.ws("overlay", "rm", "ovl1", check_rc=False)
    check("overlay_rm_refused_while_referenced", r.returncode != 0 and "container o1" in r.stderr, r.stderr[-400:])
    e.ws("down", "o1", check_rc=False)

    # The rm guard reads the folder's upper as it is now. o1 wrote a file; the git folder's own
    # shadow refuses too, so the overlay's folder is named with its file.
    r = e.ws("rm", "o1", check_rc=False)
    check("overlay_rm_guard_names_the_written_file", r.returncode != 0 and "folder %s: changes in its upper: who" % fid in r.stderr and
          e.cat(mnt + "/who") == "o-o1", r.stderr[-500:])
    # Containers on the overlay alone: a deletion is work, a look is not, a write undone is not.
    only = "overlays:\n  - name: ovl1\n    target: /o\n" + NATIVE
    for name, script, want in (("o2", "rm /o/sub/s.txt", "sub/s.txt (deleted)"),
                               ("o3", "cat /o/o.txt; echo x > /o/sub/t && rm /o/sub/t", ""),
                               ("o4", "head -c 3000000 /dev/zero > /o/big", "big")):
        path = os.path.join(e.home, name + ".yml")
        e.as_agent("sh", "-c", 'cat > "$1"', "sh", path,
                   inp=only + "command: [/usr/bin/sh, -c, '" + script + " && exec sleep infinity']\n")
        u = e.ws("up", "-f", path, "--name", name, check_rc=False)
        x = json.loads(e.as_agent("cat", os.path.join(e.home, ".local/state/overlayfs-pipeline/workspaces/%s.json" % name)).stdout)["attachments"][0]["folder"]
        done = {}
        for _ in range(100):  # the container's command has run
            done = e.folders().get(x) or {}
            if want in (done.get("changes") or {}).get("paths", [""]) and (want or name in e.ws("ps", check_rc=False).stdout):
                break
            time.sleep(0.1)
        if not want:
            time.sleep(1)
        e.ws("down", name, check_rc=False)
        if name == "o4":
            # Its snapshot cannot be taken: the disk of the snapshots is full.
            private = json.loads(e.as_svc(e.service_bs, "folder", "-config", e.config, "-op", "tick", "-id", x, "-json").stdout)["folders"][0]["snapshot"]
            private = os.path.dirname(os.path.dirname(private))
            e.root("rm", "-rf", os.path.join(private, x))
            e.as_agent("sh", "-c", 'echo more > "$1/more"', "sh", done["mount"])
            fa.small_disk(e, private)
            e.root("sh", "-c", 'head -c 2000000 /dev/zero > "$1/filler" 2>/dev/null; true', "sh", private)
            e.as_svc(e.service_bs, "folder", "-config", e.config, "-op", "tick", "-id", x, check_rc=False)
            done = e.folders().get(x) or {}
        r = e.ws("rm", name, check_rc=False)
        there = x in e.folders()
        detail = "up=%d changes=%r rc=%d there=%s err=%r" % (u.returncode, done.get("changes"), r.returncode, there, r.stderr[-400:])
        if want:
            check("overlay_rm_guard_%s" % name, u.returncode == 0 and r.returncode != 0 and there and want in r.stderr, detail)
            r = e.ws("rm", "--discard", name, check_rc=False)
            check("overlay_rm_discard_%s" % name, r.returncode == 0 and x not in e.folders() and
                  (name != "o4" or "free (min_free_bytes" in str(done.get("snapshot_error"))),
                  "rc=%d snapshot_error=%r err=%r" % (r.returncode, done.get("snapshot_error"), r.stderr[-400:]))
            if name == "o4":
                e.root("umount", private)
        else:
            check("overlay_rm_guard_accepts_a_clean_folder", u.returncode == 0 and r.returncode == 0 and not there, detail)

    r = e.ws("rm", "--discard", "o1", check_rc=False)
    if r.returncode != 0:
        check("overlay_rm_after_container_removed", False, "rm --discard o1: %r" % r.stderr[-300:])
        return
    r = e.ws("overlay", "rm", "ovl1", check_rc=False)
    listed = e.ws("overlay", "ls", check_rc=False).stdout
    check("overlay_rm_removes_unreferenced", r.returncode == 0 and "ovl1" not in listed,
          "rc=%d err=%r ls=%r" % (r.returncode, r.stderr[-300:], listed[-300:]))


def shared_cache_demo(e, a):
    """examples/hello-two-gits/run.sh against this disposable service, as the operator (the
    calling user): a disposable Redis-compatible server as the named cache, Alice and Bob reusing
    results across containers and after `down` of Alice. The server and the ccache storage helper
    are required inputs: without them the check fails instead of passing unrun."""
    missing = [n for n, v in (("--redis-server", a.redis_server), ("--storage-helper", a.storage_helper),
                              ("--bwrap-bin", a.bwrap_bin), ("--demo-home", a.demo_home)) if not v]
    if missing:
        check("shared_cache_demo", False, "not run: missing %s" % " ".join(missing))
        return
    control = fa.RUN + "/control.sock"
    uid = os.getuid()
    e.root("setfacl", "-m", "u:%d:x" % uid, os.path.dirname(control))
    e.root("setfacl", "-m", "u:%d:rw" % uid, control)
    # Mirror the normal service-group read access for this disposable caller only.
    e.root("setfacl", "-m", "u:%d:x,d:u:%d:rx" % (uid, uid), e.svc + "/projects")
    env = dict(os.environ, HOME=a.demo_home, BUILD_SNAPSHOTTER_CONTROL=control,
               WORKSPACE_GIT_ROOT=os.path.join(e.bp, "gits"), WORKSPACE_DEMO_STATE=e.svc + "/state",
               WORKSPACE_BIN=os.path.join(e.bin, "workspace"),
               BWRAP_BIN=a.bwrap_bin, WORKSPACE_DEMO_REDIS_SERVER=a.redis_server, CCACHE_STORAGE_REDIS=a.storage_helper)
    env.pop("XDG_STATE_HOME", None)
    run_sh = os.path.join(os.path.dirname(HERE), "examples", "hello-two-gits", "run.sh")
    r = subprocess.run([run_sh], env=env, capture_output=True, text=True)
    sys.stdout.write(r.stdout)
    sys.stderr.write(r.stderr)
    out = r.stdout
    check("shared_cache_demo", r.returncode == 0
          and "bob: hello.c remote miss and compiled; unchanged.c served by the shared cache" in out
          and "unchanged.c and Alice-only hello.c served by" in out
          and "origin/main contains both edits" in out, "rc=%d" % r.returncode)


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--tree", required=True)
    a.add_argument("--fuse", required=True)
    a.add_argument("--bwrap", required=True)
    a.add_argument("--root", default="/dev/shm/ws-acc-%d" % os.getpid())  # per run, never shared
    a.add_argument("--keep", action="store_true")
    # Half a folder's default cap, which the daemon books against memory: a host with 8 GiB needs less.
    a.add_argument("--worktree-reservation", type=int, default=256 << 20)
    a.add_argument("--cap", default="67108864")
    a.add_argument("--checkpoint-depth", default="24")
    a.add_argument("--redis-server", help="redis-server or valkey-server for the shared cache demo")
    a.add_argument("--storage-helper", help="ccache-storage-redis for the shared cache demo")
    a.add_argument("--bwrap-bin", required=True, help="the bwrap executable: --check validates a document, and the sandbox runs it")
    a.add_argument("--demo-home", help="HOME of the operator running the demo (its temporary data)")
    a = a.parse_args()
    if AGENT != "overlayfs-pipeline-exp-ws-agent" and not os.environ.get("FOLDER_SVC"):
        raise SystemExit("workspace_acceptance: set FOLDER_SVC to the disposable service user")
    e = WsEnv(a)
    e.setup()
    try:
        try:
            scenario(e)
            overlay_scenario(e)
            shared_cache_demo(e, a)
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

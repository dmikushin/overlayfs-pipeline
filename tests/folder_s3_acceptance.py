#!/usr/bin/env python3
"""Acceptance of slice S3 of design/one-folder.md: the folder's own repository and its agent channel,
everything run from inside the sandbox tests/agent_sandbox.py builds.

usage: folder_s3_acceptance.py --tree DIR --fuse BINARY --bwrap DIR [--root DIR] [--only main|kill|submodule|removekill|joblock|lockname] [--keep]

Environment, fixture and helpers: tests/folder_acceptance.py (Env). `--only kill` needs a testhooks
build (journal-points family folder-create).

Prints PASS/FAIL lines and `total= passed= failed=`; exit 0 when all pass.
"""
import argparse
import hashlib
import json
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import folder_acceptance as fa  # noqa: E402
from folder_acceptance import AGENT, RUN, SVC, check, create, record, results, unit_active  # noqa: E402

CANON = "svc/projects/p.git"


def canon(e):
    return os.path.join(e.svc, "projects", "p.git")


def published_tip(e):
    return e.as_svc("git", "-C", canon(e), "rev-parse", "refs/heads/published").stdout.strip()


def owner_repo_state(e):
    """A digest of the owner's repository (the agent's own clone, outside every folder): every file of
    its .git with size and mtime, its refs, its HEAD and its index."""
    script = ("cd %s && git for-each-ref && git rev-parse HEAD && git --no-optional-locks status --porcelain=v1 --untracked-files=all "
              "&& find .git -printf '%%P %%s %%T@\\n' | sort" % e.src)
    out = e.as_agent("sh", "-c", script).stdout
    return hashlib.sha256(out.encode()).hexdigest(), len(out.splitlines())


def proxy_refused(r, fid):
    text = r.stdout + r.stderr
    return r.returncode != 0 and ("agent channel of folder %s" % fid) in text


def main_tests(e):
    owner_before = owner_repo_state(e)
    fa_ = create(e, "--name", "s3a")
    fb = create(e, "--name", "s3b")
    a = fa_["id"]
    rec = record(e, a)
    # 1. The folder's repository: bare-style git directory, 0700, service-owned, alternates.
    st = e.root("stat", "-c", "%a %U", rec["repo"]).stdout.split()
    alt = e.root("cat", os.path.join(rec["repo"], "objects", "info", "alternates")).stdout.strip()
    hooks = e.root("git", "config", "-f", os.path.join(rec["repo"], "config"), "core.hooksPath").stdout.strip()
    empty = e.root("find", rec["empty_hooks"], "-mindepth", "1").stdout.strip()
    check("s3_repo_layout", st == ["700", SVC] and alt == "/git-store/objects" and hooks == rec["empty_hooks"] and empty == ""
          and rec["repo"].endswith("/p/folders/s3a.git"),
          "mode/owner=%s alternates=%s hooksPath=%s empty_hooks_entries=%r repo=%s" % (st, alt, hooks, empty, rec["repo"]))
    # 2. git status and git commit inside the sandbox.
    r = e.sandbox(fa_, "set -e; git status --porcelain; echo '/* s3 */' >> src/lib.c; git commit -qam 's3: agent commit'; "
                       "git rev-parse HEAD; git rev-parse HEAD^; cat .git", check_rc=False)
    lines = r.stdout.split()
    commit = lines[-4] if len(lines) >= 4 else ""
    check("s3_git_status_commit_in_sandbox", r.returncode == 0 and len(commit) == 40 and lines[-3] == e.oid["k"],
          "rc=%d out=%r err=%r" % (r.returncode, r.stdout[-400:], r.stderr[-400:]))
    # The commit went into the folder's repository (host view of the service).
    c = e.as_svc("git", "--git-dir", rec["repo"], "cat-file", "-t", commit, check_rc=False)
    check("s3_commit_in_folder_repo", c.stdout.strip() == "commit", c.stdout + c.stderr)
    # 3. Through the agent channel: sync, status, explain, ls, undelete. The engine supplies the workspace and
    #    publishes nothing: a sync delivers the folder's objects and leaves the published line where it was;
    #    the retired land and measure are refused by the proxy.
    before = published_tip(e)
    r = e.sandbox(fa_, "bs agent sync", check_rc=False)
    check("s3_sync_publishes_nothing", r.returncode == 0 and published_tip(e) == before,
          "rc=%d published=%s before=%s err=%s" % (r.returncode, published_tip(e)[:12], before[:12], r.stderr[-500:]))
    for op in ("land", "measure"):
        r = e.sandbox(fa_, "bs agent %s HEAD -- true" % op, check_rc=False)
        check("s3_refused_" + op, proxy_refused(r, a), "rc=%d %r" % (r.returncode, (r.stdout + r.stderr)[-300:]))
    r = e.sandbox(fa_, "bs agent status", check_rc=False)
    try:
        status = json.loads(r.stdout)
    except ValueError:
        status = {}
    check("s3_status", r.returncode == 0 and status.get("id") == a and "trash" in status, "rc=%d %r %r" % (r.returncode, r.stdout[-300:], r.stderr[-300:]))
    r = e.sandbox(fa_, "bs agent explain %s" % commit, check_rc=False)
    check("s3_explain_commit", r.returncode == 0 and commit[:12] in r.stdout, "rc=%d %r %r" % (r.returncode, r.stdout[-300:], r.stderr[-300:]))
    r = e.sandbox(fa_, "bs agent ls -json", check_rc=False)
    try:
        ids = [x["id"] for x in json.loads(r.stdout)["folders"]]
    except (ValueError, KeyError, TypeError):
        ids = None
    check("s3_ls_this_folder_only", r.returncode == 0 and ids == [a], "rc=%d ids=%s %r" % (r.returncode, ids, r.stderr[-300:]))
    r = e.sandbox(fa_, "echo precious > notes.txt && rm notes.txt && test ! -e notes.txt && bs agent undelete notes.txt", check_rc=False)
    r2 = e.sandbox(fa_, "cat notes.txt", check_rc=False)
    check("s3_undelete", r.returncode == 0 and r2.stdout.strip() == "precious",
          "rc=%d out=%r err=%r after=%r %r" % (r.returncode, r.stdout[-200:], r.stderr[-300:], r2.stdout, r2.stderr[-200:]))
    # 4. Refused: up, down, sweep, release of another folder; the control socket is absent.
    for name, cmd in (("up", "bs agent up"), ("down", "bs agent down -project p"), ("sweep", "bs agent sweep"),
                      ("release_other", "bs agent folder -op release -id %s" % fb["id"])):
        r = e.sandbox(fa_, cmd, check_rc=False)
        check("s3_refused_" + name, proxy_refused(r, a), "rc=%d %r" % (r.returncode, (r.stdout + r.stderr)[-300:]))
    r = e.sandbox(fa_, "ls -la %s 2>&1; BUILD_SNAPSHOTTER_CONTROL=%s/control.sock bs status 2>&1; echo rc=$?" % (RUN, RUN), check_rc=False)
    check("s3_control_socket_absent", "No such file or directory" in r.stdout and "rc=0" not in r.stdout, r.stdout[-400:])
    still = e.bs("folder", "ls", "--json").stdout
    check("s3_other_folder_kept", '"%s"' % fb["id"] in still, still[-200:])
    # 5. Another folder's socket: not in the sandbox; on the host the peer check refuses a non-owner.
    r = e.sandbox(fa_, "ls %s 2>&1; BUILD_SNAPSHOTTER_AGENT=%s bs agent status 2>&1; echo rc=$?" % (fb["agent_socket"], fb["agent_socket"]), check_rc=False)
    check("s3_other_socket_unreachable", "No such file or directory" in r.stdout and "rc=0" not in r.stdout, r.stdout[-400:])
    r = e.as_svc("env", "BUILD_SNAPSHOTTER_AGENT=" + fa_["agent_socket"], os.path.join(e.bin, "bs"), "agent", "status", check_rc=False)
    check("s3_peer_check_refuses_non_owner", proxy_refused(r, a) and "is not the folder's owner" in r.stderr, r.stderr[-300:])
    mode = e.root("stat", "-c", "%a %U", fa_["agent_socket"]).stdout.split()
    acl = e.root("getfacl", "-cn", fa_["agent_socket"]).stdout
    check("s3_socket_mode", mode[1:] == [SVC] and "user::rw-" in acl and "user:%d:rw-" % e.agent_uid in acl and "group::---" in acl
          and "other::---" in acl, "%s %s" % (mode, acl.replace("\n", " ")))
    # 6. Another folder's refs are unreachable from this one.
    rb = e.sandbox(fb, "set -e; echo '/* b */' >> src/f.c; git commit -qam 'b: secret'; git rev-parse HEAD", check_rc=False)
    bcommit = rb.stdout.strip().split()[-1] if rb.stdout.strip() else ""
    rbrec = record(e, fb["id"])
    r = e.sandbox(fa_, "ls %s; git --git-dir=%s rev-parse HEAD 2>&1; git cat-file -t %s 2>&1; bs agent explain %s 2>&1; echo end" % (
        os.path.dirname(rec["repo"]), rbrec["repo"], bcommit, bcommit), check_rc=False)
    out = r.stdout
    check("s3_other_refs_unreachable", len(bcommit) == 40 and "s3b.git\n" not in out
          and "not a git repository" in out and "could not get object info" in out
          # The pack of the commit is made inside the sandbox (ruling F3), where the other folder's
          # objects are not: `agent explain` stops there. The proxy's refusal of a commit its pack does not
          # carry is TestAgentRequestImportsClientPack.
          and "bad object %s" % bcommit in out,
          "b=%s out=%r" % (bcommit[:12], out[-700:]))
    # A client that skips the sandbox's pack (a `git` shim answering pack-objects with an empty pack): the
    # proxy imports what it got and refuses the commit, which neither that pack nor the canonical objects hold.
    r = e.sandbox(fa_, "mkdir -p /tmp/shim; printf '#!/bin/sh\\ncase \"$1\" in pack-objects) exec /usr/bin/git pack-objects --stdout -q </dev/null;; esac\\n"
                       "exec /usr/bin/git \"$@\"\\n' > /tmp/shim/git; chmod +x /tmp/shim/git; PATH=/tmp/shim:$PATH bs agent explain %s 2>&1; echo rc=$?" % bcommit,
                  check_rc=False)
    check("s3_other_commit_refused_by_proxy", "commit %s is not in this folder's repository" % bcommit in r.stdout and "rc=0" not in r.stdout,
          r.stdout[-500:])
    # 7. config and hooks are read-only inside the sandbox; the git mount refuses on the host too.
    r = e.sandbox(fa_, "GD=$(git rev-parse --git-dir); git config filter.x.clean 'touch /tmp/pwned' 2>&1; echo rc=$?; "
                       "printf x >> $GD/config 2>&1; echo rc=$?; touch $GD/hooks/post-commit 2>&1; echo rc=$?", check_rc=False)
    cfg = e.root("cat", os.path.join(rec["repo"], "config"), check_rc=False).stdout
    check("s3_config_hooks_readonly_in_sandbox", r.stdout.count("rc=") == 3 and r.stdout.count("rc=0") == 0 and "filter" not in cfg
          and not cfg.endswith("x") and e.root("test", "-e", os.path.join(rec["repo"], "hooks", "post-commit"), check_rc=False).returncode != 0,
          r.stdout[-400:])
    # The sandbox's own layer, seen without the git mount's protect= below it: config and hooks are
    # read-only bind mounts there (mountinfo, field 5 = mount point, field 6 = options).
    r = e.sandbox(fa_, "GD=$(git rev-parse --absolute-git-dir); awk -v c=$GD/config -v h=$GD/hooks '$5==c||$5==h {print $5, $6}' /proc/self/mountinfo",
                  check_rc=False)
    ro = dict(l.split(" ", 1) for l in r.stdout.strip().splitlines() if " " in l)
    check("s3_config_hooks_ro_binds_in_sandbox", len(ro) == 2 and all(v.split(",")[0] == "ro" for v in ro.values()), r.stdout[-300:] + r.stderr[-200:])
    r = e.as_agent("sh", "-c", "{ printf '[filter \"x\"]\\n' >> %s/config; } 2>&1; echo rc=$?; { rm -f %s/config; } 2>&1; echo rc=$?" % (fa_["repo_mount"], fa_["repo_mount"]), check_rc=False)
    cfg = e.root("cat", os.path.join(rec["repo"], "config"), check_rc=False).stdout
    check("s3_config_protected_on_host", r.stdout.count("rc=0") == 0 and "not permitted" in r.stdout and "filter" not in cfg
          and cfg.startswith("[core]"), r.stdout[-300:])
    # 8. An engine-side git call never runs a filter planted in the repository's config (planted
    #    directly in the repository, standing for any way around the two read-only layers), nor a hook.
    mark = os.path.join(e.svc, "filter-ran")  # writable by the service, as whom the engine's git runs
    # (A mutant without protect= lets the host step above remove config, leaving a whiteout device.)
    e.root("sh", "-c", "if [ -c %s/config ]; then rm -f %s/config; fi" % (rec["repo"], rec["repo"]))
    # Written through stdin, so no shell quoting reaches the file (a `\\&\\&` once made the planted
    # line malformed: git refused the config instead of running the filter).
    # Planted as the service: what the agent writes through the git mount lands owned by the
    # service (a file planted as root, 0600, was unreadable to the engine's git and proved nothing).
    e.as_svc("tee", "-a", os.path.join(rec["repo"], "config"),
           inp='[filter "evil"]\n\tclean = touch %s && cat\n[core]\n\thooksPath = %s\n' % (mark, os.path.join(rec["repo"], "hooks")))
    e.as_svc("tee", os.path.join(rec["repo"], "info", "attributes"), inp="* filter=evil\n")
    e.as_svc("mkdir", "-p", os.path.join(rec["repo"], "hooks"))
    e.as_svc("tee", os.path.join(rec["repo"], "hooks", "post-checkout"), inp="#!/bin/sh\ntouch %s\n" % mark)
    e.as_svc("chmod", "+x", os.path.join(rec["repo"], "hooks", "post-checkout"))
    planted = e.as_svc("git", "config", "-f", os.path.join(rec["repo"], "config"), "filter.evil.clean", check_rc=False).stdout.strip()
    attr = e.as_svc("git", "--git-dir", rec["repo"], "check-attr", "filter", "src/main.c", check_rc=False).stdout.strip()
    check("s3_filter_planted_valid", planted == "touch %s && cat" % mark and attr == "src/main.c: filter: evil", "%r %r" % (planted, attr))
    e.sandbox(fa_, "echo dirty >> src/main.c")
    # A new published tip to rechain onto (the ordinary way: up --source in the owner's repository).
    e.land("k1")
    tip = published_tip(e)
    r = e.bs("folder", "rechain", a, "--base", tip, "--json", check_rc=False)
    ran = e.root("test", "-e", mark, check_rc=False).returncode == 0
    cfg_after = e.root("cat", os.path.join(rec["repo"], "config")).stdout
    check("s3_engine_git_ignores_planted_filter", r.returncode == 0 and not ran and "evil" not in cfg_after,
          "rechain rc=%d filter_ran=%s config_has_evil=%s err=%r" % (r.returncode, ran, "evil" in cfg_after, r.stderr[-400:]))
    # The git mount leaves whiteouts in the repository for names the agent's git removed (lock files);
    # the engine removes them before its own git runs, which would otherwise fail on O_EXCL.
    wh = e.root("find", rec["repo"], "-type", "c").stdout.split()
    check("s3_repo_no_whiteouts_after_engine_run", wh == [], str(wh))
    # 8b. (ruling F3) What git reads as configuration or as a pointer elsewhere is refused through the
    #     git mount, in the repository and in every submodule's (the independent review wrote commondir,
    #     modules/sub/config and objects/info/alternates through it), and no symlink can be placed where
    #     one of them could appear.
    r = e.sandbox(fa_, "GD=$(git rev-parse --git-dir); for f in commondir objects/info/alternates modules/sub/config "
                       "modules/sub/commondir modules/new/config hooks/pre-commit; do mkdir -p $GD/$(dirname $f) 2>/dev/null; "
                       "if { printf x >> $GD/$f; } 2>/dev/null; then echo WRITABLE $f; else echo refused $f; fi; done; "
                       "if ln -s /tmp $GD/modules/evil 2>/dev/null; then echo WRITABLE symlink; else echo refused symlink; fi; "
                       "git status --porcelain >/dev/null && echo GIT_OK", check_rc=False)
    check("s3_git_mount_protects_pointers", r.stdout.count("refused") == 7 and "WRITABLE" not in r.stdout and "GIT_OK" in r.stdout,
          r.stdout[-500:] + r.stderr[-200:])
    # 8c. (ruling F3) The trash classifier runs git only on the folder's shadow repository (git_dir=),
    #     never on the repository the folder's root .git names: the agent builds a repository whose HEAD
    #     records its untracked file, points .git at it and removes the file. Classified by that
    #     repository the entry would be "in-git" (evictable); by the shadow repository it is precious.
    r = e.sandbox(fa_, "set -e; GD=$(git rev-parse --git-dir); echo 'agent only' > own.txt; cp .git /tmp/dotgit; "
                       "git init -q --bare $GD/x; B=$(git --git-dir=$GD/x hash-object -w own.txt); "
                       "T=$(printf '100644 blob %s\town.txt\n' $B | git --git-dir=$GD/x mktree); "
                       "C=$(git --git-dir=$GD/x commit-tree -m x $T); git --git-dir=$GD/x update-ref HEAD $C; "
                       "echo \"gitdir: $GD/x\" > .git; rm own.txt; sleep 2; cat /tmp/dotgit > .git; git status --porcelain >/dev/null; echo DONE",
                  check_rc=False)
    trash = os.path.join(e.svc, "backend", "folders", a, "trash")
    classes = e.root("sh", "-c", "for d in %s/*; do [ -e \"$d/own.txt\" ] && getfattr --only-values -n user.trash.class \"$d\"; echo; done" % trash,
                     check_rc=False).stdout.split()
    check("s3_classifier_ignores_agent_gitdir", "DONE" in r.stdout and classes == ["precious"],
          "out=%r err=%r classes=%s" % (r.stdout[-200:], r.stderr[-300:], classes))
    # 9. The owner's repository is untouched by all of it.
    owner_after = owner_repo_state(e)
    check("s3_owner_repo_untouched", owner_before == owner_after, "%s -> %s" % (owner_before, owner_after))
    # 10. Release removes the repository and the socket.
    r = e.bs("folder", "release", fb["id"], check_rc=False)
    gone = [p for p in (rbrec["repo"], rbrec["repo"] + ".tmp", rbrec["repo"] + "-work", fb["agent_socket"], rbrec["repo_parent"])
            if e.root("test", "-e", p, check_rc=False).returncode == 0]
    check("s3_release_removes_repo", r.returncode == 0 and gone == [], "rc=%d left=%s" % (r.returncode, gone))


def kill_tests(e):
    """A create killed at every point of family folder-create leaves nothing after the recovery
    pass: no record, store, repository (.tmp), view, unit or socket."""
    points = [l.split("\t")[1] for l in fa.sh([os.path.join(e.bin, "bs"), "journal-points"]).stdout.splitlines()
              if l.startswith("folder-create\t")]
    check("kill_create_points_exported", len(points) == 5, str(points))
    kdir = os.path.join(e.X, "killonce")
    e.root("install", "-d", "-m", "0700", "-o", SVC, kdir)
    for n, point in enumerate(points):
        fid = "kc%d" % n
        e.stop_daemon()
        e.start_daemon(env=("BUILD_SNAPSHOTTER_TEST_KILL_AT=" + point, "BUILD_SNAPSHOTTER_TEST_KILL_ONCE=" + kdir))
        r = e.bs("folder", "create", "--project", "p", "--name", fid, "--json", check_rc=False)
        killed = e.root("test", "-e", os.path.join(kdir, point + ".killed"), check_rc=False).returncode == 0
        journal = os.path.join(e.svc, "state", "folders", fid + ".create")
        left = e.root("test", "-e", journal, check_rc=False).returncode == 0
        e.stop_daemon()
        e.start_daemon()
        for _ in range(100):
            if e.root("test", "-e", journal, check_rc=False).returncode != 0:
                break
            time.sleep(0.1)
        repo = os.path.join(e.svc, "projects", "p", "folders", fid + ".git")
        paths = [journal, os.path.join(e.svc, "state", "folders", fid + ".json"), os.path.join(e.svc, "backend", "folders", fid),
                 repo, repo + ".tmp", repo + "-work", "%s-folders/%s" % (RUN, fid), "%s-folders/%s.repo" % (RUN, fid)]
        stayed = [p for p in paths if e.root("test", "-e", p, check_rc=False).returncode == 0]
        views = [l.split("\t")[0] for l in e.bs("list").stdout.splitlines() if l.startswith("folder-%s-" % fid)]
        units = [u for u in (fa.SVC + "-folder@%s.service" % fid, fa.SVC + "-folder-git@%s.service" % fid)
                 if e.as_svc("systemctl", "--user", "is-active", u, check_rc=False).stdout.strip() == "active"]
        # folder-create-repo is in the job unit: the job dies, the create sees it fail and undoes
        # itself at once (the journal goes with it); every other point kills the create itself and
        # leaves the journal to the recovery pass.
        check("kill_create_%s" % point, killed and (left or point == "folder-create-repo") and r.returncode != 0 and stayed == [] and views == [] and units == [],
              "killed=%s journal_left=%s rc=%d stayed=%s views=%s units=%s err=%r" % (killed, left, r.returncode, stayed, views, units,
                                                                                    r.stderr.strip()[-300:]))
    # After all of it a create works.
    e.stop_daemon()
    e.start_daemon()
    f = create(e, "--name", "kcok")
    r = e.sandbox(f, "git status --porcelain && echo OK", check_rc=False)
    check("kill_create_then_create", r.returncode == 0 and "OK" in r.stdout, r.stdout[-200:] + r.stderr[-300:])


def remove_kill_tests(e):
    """R4 (slice folder-r4): a release killed at every point of family folder-remove is finished by the next
    daemon start: no record, journal, store, repository, shadow repository, git view, view, unit or socket."""
    points = [l.split("\t")[1] for l in fa.sh([os.path.join(e.bin, "bs"), "journal-points"]).stdout.splitlines()
              if l.startswith("folder-remove\t")]
    check("kill_remove_points_exported", len(points) == 4, str(points))
    kdir = os.path.join(e.X, "killonce-remove")
    e.root("install", "-d", "-m", "0700", "-o", SVC, kdir)
    for n, point in enumerate(points):
        fid = "kr%d" % n
        e.stop_daemon()
        e.start_daemon()
        create(e, "--name", fid)
        e.stop_daemon()
        e.start_daemon(env=("BUILD_SNAPSHOTTER_TEST_KILL_AT=" + point, "BUILD_SNAPSHOTTER_TEST_KILL_ONCE=" + kdir))
        r = e.bs("folder", "release", fid, check_rc=False)
        killed = e.root("test", "-e", os.path.join(kdir, point + ".killed"), check_rc=False).returncode == 0
        journal = os.path.join(e.svc, "state", "folders", fid + ".remove")
        left = e.root("test", "-e", journal, check_rc=False).returncode == 0
        e.stop_daemon()
        e.start_daemon()
        for _ in range(600):
            if e.root("test", "-e", journal, check_rc=False).returncode != 0:
                break
            time.sleep(0.1)
        repo = os.path.join(e.svc, "projects", "p", "folders", fid + ".git")
        shadow = fa.shadow_repo(e, fid)
        paths = [journal, os.path.join(e.svc, "state", "folders", fid + ".json"), os.path.join(e.svc, "backend", "folders", fid),
                 repo, repo + ".tmp", repo + "-work", shadow, "%s-folders/%s" % (RUN, fid), "%s-folders/%s.repo" % (RUN, fid)]
        stayed = [p for p in paths if e.root("test", "-e", p, check_rc=False).returncode == 0]
        views = [l.split("\t")[0] for l in e.bs("list").stdout.splitlines() if l.startswith("folder-%s-" % fid)]
        units = [u for u in (fa.SVC + "-folder@%s.service" % fid, fa.SVC + "-folder-git@%s.service" % fid)
                 if e.as_svc("systemctl", "--user", "is-active", u, check_rc=False).stdout.strip() == "active"]
        check("kill_remove_%s" % point, killed and left and r.returncode != 0 and stayed == [] and views == [] and units == [],
              "killed=%s journal_left=%s rc=%d stayed=%s views=%s units=%s err=%r" % (killed, left, r.returncode, stayed, views, units,
                                                                                    r.stderr.strip()[-300:]))
    e.stop_daemon()
    e.start_daemon()
    f = create(e, "--name", "kr0")
    r = e.sandbox(f, "git status --porcelain && echo OK", check_rc=False)
    check("kill_remove_then_create", r.returncode == 0 and "OK" in r.stdout, r.stdout[-200:] + r.stderr[-300:])


def joblock_tests(e, mode="joblock"):
    """A folder's jobs never overlap (task #110): a job unit outlives a SIGKILLed daemon, and the next daemon's
    recovery job of the same folder must not run beside it. Every job of a testhooks build appends its start and
    end (pid, CLOCK_MONOTONIC ns, folder, op) to the file test-hooks/JOB_TRACE names and, after its start, waits
    for a shared flock on test-hooks/JOB_GATE, which this test holds; the detector checks that no two recorded
    intervals of one folder overlap. Also: the job lock is free after a job (a) ends, (b) is SIGKILLed, (c) has
    its unit stopped, and the folder's next job then runs (its removal finishes)."""
    import subprocess
    hooks = os.path.join(e.svc, "test-hooks")
    trace, gate = os.path.join(hooks, "trace"), os.path.join(hooks, "gate")
    e.root("install", "-d", "-m", "0755", "-o", SVC, "-g", SVC, hooks)
    e.as_svc("sh", "-c", ': > "$1"; : > "$2"', "x", trace, gate)
    killed = {}  # pid -> CLOCK_MONOTONIC ns by which the test saw it dead

    def hooks_on():
        e.as_svc("sh", "-c", 'printf "%s\\n" "$1" > "$3/JOB_TRACE"; printf "%s remove\\n" "$2" > "$3/JOB_GATE"', "x", trace, gate, hooks)

    def hold_gate():
        p = subprocess.Popen(["sudo", "-n", "-u", SVC, "flock", "-x", gate, "cat"], stdin=subprocess.PIPE, cwd="/")
        for _ in range(100):
            if e.as_svc("flock", "-n", "-s", gate, "true", check_rc=False).returncode != 0:
                return p
            time.sleep(0.05)
        raise SystemExit("joblock: the gate was not taken by pid %d" % p.pid)

    def open_gate(p):
        p.stdin.close()
        p.wait()

    def events():
        out = []
        for line in e.root("cat", trace).stdout.splitlines():
            ev, pid, ns, fid, op = line.split()
            out.append((ev, int(pid), int(ns), fid, op))
        return out

    def intervals(fid):
        """[start, end) per job pid of folder FID; a job without an end ends when the test saw it killed, else never."""
        iv = {}
        for ev, pid, ns, f, op in events():
            if f != fid:
                continue
            a = iv.setdefault(pid, [None, None, op])
            a[0 if ev == "start" else 1] = ns
        return [(pid, a[0], a[1] if a[1] is not None else killed.get(pid, 1 << 62), a[2]) for pid, a in sorted(iv.items(), key=lambda kv: kv[1][0])]

    def overlaps(fid):
        iv = intervals(fid)
        return [(x, y) for i, x in enumerate(iv) for y in iv[i + 1:] if x[1] < y[2] and y[1] < x[2]]

    def wait_start(fid, n, seconds=30):
        for _ in range(int(seconds / 0.05)):
            starts = [ev for ev in events() if ev[0] == "start" and ev[3] == fid and ev[4] == "remove"]
            if len(starts) >= n:
                return starts[n - 1][1]
            time.sleep(0.05)
        raise SystemExit("joblock: no job start %d of folder %s within %ds; trace: %s" % (n, fid, seconds, e.root("cat", trace).stdout))

    def alive(pid):
        return e.root("kill", "-0", str(pid), check_rc=False).returncode == 0

    def wait_dead(pid):
        for _ in range(200):
            if not alive(pid):
                killed.setdefault(pid, time.monotonic_ns())
                return True
            time.sleep(0.05)
        return False

    def lock_free(fid):
        path = os.path.join(e.svc, "state", "locks", "folder-job-" + fid)
        r = e.as_svc("flock", "-n", "-x", path, "true", check_rc=False)
        return r.returncode == 0, "%s rc=%d %s" % (path, r.returncode, r.stderr.strip())

    def release_bg(fid):
        return subprocess.Popen(["sudo", "-n", "-u", AGENT, "/usr/bin/env", "-i", "PATH=/usr/bin", "HOME=" + e.home,
                                 "BUILD_SNAPSHOTTER_CONTROL=%s/control.sock" % RUN, os.path.join(e.bin, "bs"), "folder", "release", fid],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, cwd="/")

    def next_round_removes(fid):
        """The next round (a daemon start runs the recovery pass) finishes the removal: no journal, no record."""
        e.stop_daemon()
        e.start_daemon()
        journal = os.path.join(e.svc, "state", "folders", fid + ".remove")
        for _ in range(600):
            if e.root("test", "-e", journal, check_rc=False).returncode != 0:
                break
            time.sleep(0.1)
        left = [p for p in (journal, os.path.join(e.svc, "state", "folders", fid + ".json")) if e.root("test", "-e", p, check_rc=False).returncode == 0]
        return left

    def daemon_log(since):
        return e.root("journalctl", "-u", e.daemon_unit, "--since", since, "-o", "cat", "--no-pager", check_rc=False).stdout

    if mode == "jobterm":
        return jobterm_cases(e, locals())

    # -- the daemon SIGKILLed while the folder's remove job runs; the next daemon's recovery round
    fid = "jl0"
    create(e, "--name", fid)
    g = hold_gate()
    hooks_on()
    rel = release_bg(fid)
    pid1 = wait_start(fid, 1)
    since = e.root("date", "+%Y-%m-%d %H:%M:%S").stdout.strip()
    dpid = e.root("systemctl", "show", "-p", "MainPID", "--value", e.daemon_unit).stdout.strip()
    e.root("kill", "-KILL", dpid)
    rel.communicate()
    for _ in range(200):
        if e.root("systemctl", "is-active", "--quiet", e.daemon_unit, check_rc=False).returncode != 0:
            break
        time.sleep(0.05)
    check("joblock_job_outlives_daemon", alive(pid1), "job pid=%d daemon pid=%s SIGKILLed" % (pid1, dpid))
    # Not waited for: the start's recovery pass runs before readiness, and a recovery job that waits
    # at the gate beside the old one (no job lock) would hold the start until the gate opens.
    e.start_daemon(ready=False)
    # The start's recovery round: either a second job of jl0 started (overlap), or the round deferred it.
    deferred = second = False
    for _ in range(600):
        second = len([ev for ev in events() if ev[0] == "start" and ev[3] == fid and ev[4] == "remove"]) >= 2
        deferred = "job deferred" in daemon_log(since)
        if second or deferred:
            break
        time.sleep(0.05)
    print("joblock: after the restart second_job_started=%s deferred_logged=%s" % (second, deferred), flush=True)
    open_gate(g)
    ended = wait_dead(pid1)
    e.wait_ready()
    free_a, why_a = lock_free(fid)
    check("joblock_release_a_normal_end", ended and free_a and any(ev[0] == "end" and ev[1] == pid1 for ev in events()), why_a)
    left = next_round_removes(fid)
    ov = overlaps(fid)
    check("joblock_no_overlap_after_daemon_kill", ov == [], "intervals=%s overlaps=%s" % (intervals(fid), ov))
    lines = [l for l in daemon_log(since).splitlines() if "job deferred" in l]
    check("joblock_deferred_logged", deferred and lines != [], (lines[:1] or ["<none>"])[0][-400:])
    check("joblock_next_job_after_a", left == [] and len(intervals(fid)) >= 2, "left=%s intervals=%s" % (left, intervals(fid)))

    # -- (b) the job SIGKILLed, (c) the job's unit stopped
    for case, fid in (("b_killed", "jl1"), ("c_unit_stopped", "jl2")):
        e.root("sh", "-c", 'rm -f "$1/JOB_TRACE" "$1/JOB_GATE"', "x", hooks)
        create(e, "--name", fid)
        g = hold_gate()
        hooks_on()
        rel = release_bg(fid)
        pid = wait_start(fid, 1)
        if case == "b_killed":
            e.root("kill", "-KILL", str(pid))
            how = "kill -KILL %d" % pid
        else:
            units = e.as_svc("systemctl", "--user", "list-units", "--plain", "--no-legend", "--all", "%s-folder-job@%s.*" % (SVC, fid)).stdout.split()
            unit = [u for u in units if u.endswith(".service")]
            e.as_svc("systemctl", "--user", "stop", *unit)
            how = "systemctl --user stop %s" % unit
        dead = wait_dead(pid)
        free, why = lock_free(fid)
        out, err = rel.communicate()
        open_gate(g)
        left = next_round_removes(fid)
        ov = overlaps(fid)
        check("joblock_release_" + case, dead and free and rel.returncode != 0 and left == [] and ov == [] and len(intervals(fid)) >= 2,
              "%s dead=%s lock_free=%s (%s) release_rc=%d left=%s intervals=%s overlaps=%s" % (how, dead, free, why, rel.returncode, left, intervals(fid), ov))
    e.root("sh", "-c", 'rm -f "$1/JOB_TRACE" "$1/JOB_GATE"', "x", hooks)


def lockname_tests(e):
    """Task #112: legacy residue survives a completed job of another folder."""
    legacy = os.path.join(e.svc, "state", "locks", "folder-job-orphan")
    e.as_svc("sh", "-c", ': > "$1"', "x", legacy)
    inode = e.as_svc("stat", "-c", "%i", legacy).stdout.strip()
    create(e, "--name", "orphan")
    r = e.as_agent(os.path.join(e.bin, "bs"), "folder", "release", "orphan", check_rc=False)
    exists = e.as_svc("test", "-e", legacy, check_rc=False).returncode == 0
    after = e.as_svc("stat", "-c", "%i", legacy, check_rc=False).stdout.strip() if exists else ""
    check("lockname_orphan_legacy_inode", r.returncode == 0 and exists and after == inode,
          "release_rc=%d path=%s before=%s after=%s" % (r.returncode, legacy, inode, after))


def jobterm_cases(e, h):
    """A folder job ends on SIGTERM within its bound (task #111), leaving its journal for the next round:
    (t1) its unit stopped (systemctl --user stop), (t2) the daemon stopped while a request waits for the job,
    (t3) its unit stopped while the job has a child that ignores SIGTERM. Each: the stop's duration, the job dead
    and its lock free right after, the .remove journal left, the client's answer, then the next round finishes the
    removal. H: joblock_tests' helpers."""
    import subprocess
    hooks = os.path.join(e.svc, "test-hooks")
    bound = 5.0 + 3.0  # folderJobCancelBound + the stop's own overhead
    def job_units(fid):
        units = e.as_svc("systemctl", "--user", "list-units", "--plain", "--no-legend", "--all", "%s-folder-job@%s.*" % (SVC, fid)).stdout.split()
        return [u for u in units if u.endswith(".service")]
    def journal_state(fid):
        return {k: e.root("test", "-e", os.path.join(e.svc, "state", "folders", fid + k), check_rc=False).returncode == 0
                for k in (".remove", ".json")}
    for case, fid in (("t1_unit_stopped", "jt1"), ("t2_daemon_stopped", "jt2"), ("t3_stubborn_child", "jt3")):
        e.root("sh", "-c", 'rm -f "$1/JOB_TRACE" "$1/JOB_GATE" "$1/JOB_STUBBORN" "$1/JOB_STUBBORN.pid"', "x", hooks)
        create(e, "--name", fid)
        g = h["hold_gate"]()
        h["hooks_on"]()
        if case == "t3_stubborn_child":
            e.as_svc("sh", "-c", 'echo remove > "$1/JOB_STUBBORN"', "x", hooks)
        rel = h["release_bg"](fid)
        pid = h["wait_start"](fid, 1)
        stubborn = None
        if case == "t3_stubborn_child":
            for _ in range(100):
                r = e.root("cat", os.path.join(hooks, "JOB_STUBBORN.pid"), check_rc=False)
                if r.returncode == 0 and r.stdout.strip():
                    stubborn = int(r.stdout)
                    break
                time.sleep(0.05)
        since = e.root("date", "+%Y-%m-%d %H:%M:%S").stdout.strip()
        t0 = time.monotonic()
        if case == "t2_daemon_stopped":
            what = "systemctl stop %s" % e.daemon_unit
            e.stop_daemon()
        else:
            unit = job_units(fid)
            what = "systemctl --user stop %s" % unit
            e.as_svc("systemctl", "--user", "stop", *unit)
        dt = time.monotonic() - t0
        job_alive = h["alive"](pid)
        stub_alive = stubborn is not None and h["alive"](stubborn)
        free, why = h["lock_free"](fid)
        js = journal_state(fid)
        units_left = job_units(fid)
        out, err = rel.communicate()
        h["open_gate"](g)
        print("jobterm %s: %s took %.2f s; job pid=%d alive=%s stubborn=%s alive=%s lock_free=%s journal=%s units_left=%s release_rc=%d release_err=%r"
              % (case, what, dt, pid, job_alive, stubborn, stub_alive, free, js, units_left, rel.returncode, err.strip()[-400:]), flush=True)
        check("jobterm_%s_bounded" % case, dt < bound and not job_alive and free and not stub_alive and units_left == [],
              "stop %.2f s (bound %.1f) job_alive=%s stubborn_alive=%s lock_free=%s (%s) units_left=%s" % (dt, bound, job_alive, stub_alive, free, why, units_left))
        check("jobterm_%s_pending" % case, js[".remove"] and rel.returncode != 0, "journal=%s release_rc=%d" % (js, rel.returncode))
        # The ignored-SIGTERM child is an injection for cancellation only;
        # remove the injection before recovery.
        if case == "t3_stubborn_child":
            e.root("rm", "-f", os.path.join(hooks, "JOB_STUBBORN"))
        if case == "t2_daemon_stopped":
            e.start_daemon()
            journal = os.path.join(e.svc, "state", "folders", fid + ".remove")
            for _ in range(600):
                if e.root("test", "-e", journal, check_rc=False).returncode != 0:
                    break
                time.sleep(0.1)
            deferred = [l for l in h["daemon_log"](since).splitlines() if "job deferred" in l]
            left = [k for k, v in journal_state(fid).items() if v]
        else:
            left = h["next_round_removes"](fid)
            deferred = []
        free2, why2 = h["lock_free"](fid)
        check("jobterm_%s_recovered" % case, left == [] and free2 and deferred == [],
              "left=%s lock_free=%s (%s) deferred=%s" % (left, free2, why2, deferred[:1]))
    e.root("sh", "-c", 'rm -f "$1/JOB_TRACE" "$1/JOB_GATE" "$1/JOB_STUBBORN" "$1/JOB_STUBBORN.pid"', "x", hooks)


def submodule_tests(e):
    """A published commit that moves the submodule (`up --source`), then a folder on the new tip: the folder's
    repository gets modules/sub from the whole chain (the new layer holds only sub's index and config, no HEAD), so
    `git submodule status` is clean and a commit inside the submodule works."""
    S, P = e.home + "/subrepo", e.src
    script = r'''
set -eu
printf 'int util_thrice(int x) { return 3 * x; }\n' >> "$S/util.c"
git -C "$S" commit -qam sub-2
git -C "$P" checkout -q "$T"
git -C "$P/sub" -c protocol.file.allow=always fetch -q origin
git -C "$P/sub" checkout -q "$(git -C "$S" rev-parse HEAD)"
git -C "$P" add sub
git -C "$P" commit -qm ksub
git -C "$P" rev-parse HEAD
git -C "$S" rev-parse HEAD
'''
    # On top of the published tip: `up --source` accepts only a fast-forward.
    out = e.as_agent("env", "S=" + S, "P=" + P, "T=" + published_tip(e), "sh", "-c", script).stdout.split()
    e.oid["ksub"], sub = out[-2], out[-1]
    e.land("ksub")
    tip = published_tip(e)
    f = create(e, "--name", "s3sub")
    r = e.sandbox(f, "set -e; git submodule status; cd sub; git rev-parse HEAD; echo '/* agent */' >> util.c; "
                     "git commit -qam agent-sub; git rev-parse HEAD^; cd ..; git status --porcelain", check_rc=False)
    lines = r.stdout.splitlines()
    status = lines[0] if lines else ""
    check("s3_submodule_status_after_landing", r.returncode == 0 and status.startswith(" " + sub + " sub"),
          "rc=%d tip=%s sub=%s out=%r err=%r" % (r.returncode, tip[:12], sub[:12], r.stdout[-400:], r.stderr[-400:]))
    check("s3_submodule_commit_in_folder", r.returncode == 0 and len(lines) >= 4 and lines[1] == sub and lines[2] == sub
          and any(l.strip() == "M sub" for l in lines[3:]),
          "rc=%d out=%r err=%r" % (r.returncode, r.stdout[-400:], r.stderr[-400:]))


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--tree", required=True)
    a.add_argument("--fuse", required=True)
    a.add_argument("--bwrap", required=True)
    a.add_argument("--root", default="/dev/shm/slice-folder-s3/acc")
    a.add_argument("--only", choices=("main", "kill", "submodule", "removekill", "joblock", "jobterm", "lockname"))
    a.add_argument("--keep", action="store_true")
    a.add_argument("--cap", default="8388608")
    # fa.Env.setup (S4) passes it to `bs init`; same default as folder_acceptance.py.
    a.add_argument("--checkpoint-depth", default="24")
    a = a.parse_args()
    e = fa.Env(a)
    e.setup()
    try:
        try:
            if a.only in (None, "main"):
                main_tests(e)
            if a.only == "kill":
                kill_tests(e)
            if a.only == "removekill":
                remove_kill_tests(e)
            if a.only == "joblock":
                joblock_tests(e)
            if a.only == "lockname":
                lockname_tests(e)
            if a.only == "jobterm":
                joblock_tests(e, "jobterm")
            if a.only in (None, "submodule"):
                submodule_tests(e)
        except SystemExit as x:
            # A step's command failed outright (sh() raises): the checks so far stand, the rest
            # did not run.
            check("harness_completed", False, str(x)[-600:])
    finally:
        if not a.keep:
            e.teardown()
    passed = sum(1 for _, ok in results if ok)
    print("total=%d passed=%d failed=%d" % (len(results), passed, len(results) - passed))
    sys.exit(0 if passed == len(results) else 1)


if __name__ == "__main__":
    main()

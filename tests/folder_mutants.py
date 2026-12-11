#!/usr/bin/env python3
"""Negative controls of the folder acceptance: each mutant removes one mechanism from a copy of the
tree, and the acceptance check that names the mechanism must FAIL.

usage: folder_mutants.py RUNNER [NAME...]

RUNNER is a script `RUNNER LOGNAME ARGS...` that builds the tree named by $FOLDER_SRC into
$FOLDER_TREE and runs tests/folder_acceptance.py ARGS (slices/folder/run.sh). The S2 mutants are
applied on top of BASE_S2 (default: the tree without max_upper_bytes, whose fork defect would
otherwise mask them; see logs/repro_recreate_ebadf.log). Prints one line per mutant and
`mutants total= held=`.

A mutant whose edit does not apply, whose acceptance ran no check, or whose check the acceptance
printed no PASS/FAIL line for (a renamed check, a run that stopped first) is ERROR: it proves
nothing, it is never counted as HELD or NOT-HELD, it stops the run, and the exit status is 2.
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WORK = os.environ.get("FOLDER_MUTANTS_WORK", "/dev/shm/slice-folder/mutants")

# name: (file, old, new, acceptance args, check that must fail)
MUTANTS = {
    # The work tree's mount (folderMountOptions), not the repository mount (S3) that has the same squash and cap
    # options: the anchors include the neighbouring option that only the work-tree mount has.
    "no_squash": ("folder.go", '"allow_other", "squash_to_uid=" + strconv.Itoa(r.OwnerUID), "squash_to_gid=" + strconv.Itoa(r.OwnerGID),\n\t\t"lockfile=" + r.lock(), ',
                  '"allow_other",\n\t\t"lockfile=" + r.lock(), ',
                  ["--only", "s1"], "s1_owner_existing_file"),
    "no_lockfile": ("folder.go", '"lockfile=" + r.lock(), ', "", ["--only", "s1"], "s1_second_writer_refused"),
    "no_cap": ("folder.go", '"max_upper_bytes=" + strconv.FormatUint(r.MaxUpperBytes, 10),\n\t}, ",") + folderClassifierOptions(r)', '\n\t}, ",") + folderClassifierOptions(r)',
               ["--only", "s1"], "s1_cap_enforced"),
    # setfacl runs through sessionCommand since af1a43e (TestSpawnsLeadSessions).
    # setfacl runs through sessionCommand since af1a43e (TestSpawnsLeadSessions).
    "no_acl": ("folder.go", 'sessionCommand("setfacl", "-m", fmt.Sprintf("u:%d:x", r.OwnerUID), r.Parent)',
               'sessionCommand("chmod", "0755", r.Parent)', ["--only", "s1"], "s1_parent_owner_only"),
    "release_keeps_store": ("folder.go", "if err := os.RemoveAll(r.Store); err != nil {", "if err := error(nil); err != nil {", ["--only", "s1"], "s1_release"),
    "head_tree_is_base": ("folder_rechain.py", "m_tree, head_conflicts = merge(g, o.old_base, head, o.new_base)",
                          'm_tree, head_conflicts = g("rev-parse", o.new_base + "^{tree}").stdout.decode().strip(), []',
                          ["--only", "s2"], "s2_shape_content"),
    "index_is_t": ("folder_rechain.py", 'g("read-tree", p["index_tree"])', 'g("read-tree", p["T_tree"])',
                   ["--only", "s2"], "s2_shape_status_kept"),
    # Both paths that free a released folder's booking: the explicit drop on release, and the folder pass
    # (S5) that runs after every folder request and drops the booking of a folder whose record is gone.
    "ledger_not_dropped": ([("daemon.go", "theLedger.dropFolder(flags[\"id\"])", "_ = flags"),
                            ("spaceloop.go", "\t\tn, ok := charged[j.key]\n\t\tif !ok {\n\t\t\tdelete(l.live, k)\n",
                             "\t\tn, ok := charged[j.key]\n\t\tif !ok {\n\t\t\t_ = k\n")], None, None,
                           ["--only", "s1"], "s1_cap_unbooked_at_release"),
    "no_recovery": ("journal.go", "\trecoverFolders(ctx, cfg)\n", "", ["--only", "kill"], "kill_folder-planned"),
    "no_rollback": ("folder.go", "	cause := fmt.Errorf(\"folder %s: rechain onto %s interrupted before its plan\", id, j.Base)\n",
                    "	return nil\n	cause := fmt.Errorf(\"folder %s: rechain onto %s interrupted before its plan\", id, j.Base)\n",
                    ["--only", "kill"], "kill_folder-stopped"),
    "keep_lower_identical": ("folder_rechain.py", "if low is not None and safepath.same_as_lower(o.upper, q, low):", "if False:",
                             ["--only", "s2"], "s2_rechain1_drops_redundant_header"),
    "keep_ignored": ("folder_rechain.py", "        for q in build_outputs(ignored, o.build_dirs, o.ignored_work):",
                     "        for q in []:", ["--only", "s2"], "s2_rechain1_invalidates_old_outputs"),
    "no_touch": ("folder_rechain.py", "        safepath.utime(o.upper, q, (now, now))", "        pass",
                 ["--only", "s2"], "s2_rechain2_outputs_equal_clean_build"),
    "no_materialize": ("folder.go", "if r.GenCommit == r.Pending.Base {", "if true {", ["--only", "s2"], "s2_offline_view_equals_ls_tree"),
    "conflicts_not_listed": ("folder.go", 'r.Conflicts = jsonStrings(report["conflicts"])', "r.Conflicts = nil",
                             ["--only", "s2"], "s2_conflict_markers_and_listed"),
    # C2 as corrected: the cleanup deletes only ignored files under folder.build_dirs, and says so.
    "delete_all_ignored": ("folder_rechain.py", "        for q in build_outputs(ignored, o.build_dirs, o.ignored_work):",
                           "        for q in ignored:", ["--only", "keep"], "keep_rechain1_work_byte_identical"),
    "delete_outside_build_dirs": ("folder_rechain.py", "    out = [q for q in ignored if build_path_of(q, dirs)]",
                                  "    out = [q for q in ignored if dirs and not build_path_of(q, dirs)]", ["--only", "keep"], "keep_rechain1_work_byte_identical"),
    # A5 in the rechain: ignored files matching folder.ignored_work stay even under a build directory.
    "rechain_deletes_ignored_work": ("folder_rechain.py", "    return sorted(q for q in set(out) if not any(fnmatch.fnmatchcase(q, x) for x in globs))",
                                     "    return sorted(set(out))", ["--only", "keep"], "keep_rechain1_ignored_work_under_build_dir_kept"),
    "cleanup_not_reported": ("folder.go", "		r.Cleaned = &folderCleaned{", "		_ = &folderCleaned{",
                             ["--only", "keep"], "keep_cleanup_reported"),
    # S5 (folder_shadow.go, folder_rechain.py --mode shadow|restore).
    "shadow_without_untracked": ("folder_rechain.py", '    run(safe + ["add", "-A"], env=ienv)\n    w_tree =',
                                 '    run(safe + ["add", "-u"], env=ienv)\n    w_tree =', ["--only", "s5"], "s5_shadow_taken"),
    "lost_store_not_restored": ("folder_shadow.go", "\t\treturn folderRestoreLost(ctx, cfg, r, why)\n", "\t\treturn nil, nil\n",
                                ["--only", "s5"], "s5_restore_view_and_edit"),
    "no_shadow_not_reported_lost": ("folder_shadow.go", '\tif unusable != "" {\n\t\tr.Lost =', '\tif false && unusable != "" {\n\t\tr.Lost =',
                                    ["--only", "s5"], "s5_lost_without_shadow_reported"),
    "build_outputs_count_as_work": ("folder_rechain.py", "or not build_path_of(q, build)]", "or True]",
                                    ["--only", "reap", "--idle-reap-hours", "0.005"], "s5_reap_build_outputs_only"),
    "reaper_ignores_ignored_work": ("folder_shadow.go", "\tcase len(s.IgnoredWork) > 0:\n", "\tcase false:\n",
                                    ["--only", "reap", "--idle-reap-hours", "0.005"], "s5_reap_keeps_ignored_work"),
    "no_trash_exclude": ("folder.go", '\t}, ",") + folderClassifierOptions(r) + trashExclude(r.BuildDirs)\n', '\t}, ",") + folderClassifierOptions(r)\n',
                         ["--only", "reap", "--idle-reap-hours", "0.005"], "s5_trash_excludes_build_dirs"),
    "ledger_not_charged": ("spaceloop.go", "\t\tj.upper = n\n\t}\n\tfor id, b := range shadows {", "\t\t_ = n\n\t}\n\tfor id, b := range shadows {",
                           ["--only", "reap", "--idle-reap-hours", "0.005"], "s5_ledger_charged_matches_upper"),
    "shadow_drops_ignored_work": ("folder_rechain.py", "        if stored:\n", "        if False:\n", ["--only", "s5"],
                                  "s5_restore_keeps_ignored_work"),
    # Rulings F1/F2 after the independent review of folder-all2 (folder_safepath.py, folder_safepath.go).
    # F1 rechain: the refusal before the plan (check_puts); without it the write step refuses after the plan,
    # and a refused folder could only be rolled forward.
    "rechain_refuses_after_plan": ("folder_rechain.py", "        safepath.check_puts(o.upper,", "        (lambda *_: None)(o.upper,",
                                   ["--only", "safepath"], "safepath_rechain_escape_refused_before_plan"),
    # F1 rechain: the write step follows a symlinked directory again (no plan check, the parent opened with following).
    "rechain_write_follows_symlink": ([("folder_rechain.py", "        safepath.check_puts(o.upper,", "        (lambda *_: None)(o.upper,"),
                                       ("folder_safepath.py", "                nfd = os.open(c, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)\n            except FileNotFoundError:\n                create(fd, c, prefix)",
                                        "                nfd = os.open(c, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC, dir_fd=fd)\n            except FileNotFoundError:\n                create(fd, c, prefix)")],
                                      None, None, ["--only", "safepath"], "safepath_rechain_escape_refused"),
    # F1 rechain, the rmtree shape: a directory where the new tree puts a file is removed through the symlinked parent.
    "rechain_rmtree_follows_symlink": ([("folder_rechain.py", "        safepath.check_puts(o.upper,", "        (lambda *_: None)(o.upper,"),
                                        ("folder_safepath.py", "                nfd = os.open(c, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)\n            except FileNotFoundError:\n                create(fd, c, prefix)",
                                         "                nfd = os.open(c, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC, dir_fd=fd)\n            except FileNotFoundError:\n                create(fd, c, prefix)")],
                                       None, None, ["--only", "safepath"], "safepath_rechain_rmtree_refused"),
    # F2: the lower-identical drop ignores an opaque directory of the upper again.
    "drop_ignores_opaque": ("folder_safepath.py", "                if _opaque_fd(fd):\n                    return None\n", "",
                            ["--only", "safepath"], "safepath_rechain_opaque_kept"),
    # F1 undelete: the old write through upper/<path>.undelete.
    "undelete_follows_symlink": ("folder_agent.go", "if err := writeFileNoFollow(r.upper(), e.Path, filepath.Base(e.Path)+\".undelete\", data, st.Mode&0o777,\n\t\t\t\ttime.Unix(st.Mtim.Unix()), 0755); err != nil {",
                                 "if err := os.WriteFile(filepath.Join(r.upper(), e.Path+\".undelete\"), data, 0644); err != nil {",
                                 ["--only", "safepath"], "safepath_undelete_refused"),
    # F1 repository clean-up: the walk refuses nothing and the alternates write follows objects -> <dir> again.
    # F1 repository clean-up: the walk refuses nothing and the alternates write follows objects -> <dir> again.
    "sanitize_follows_symlink": ([("folder_repo.go", "\t\tif d.Type()&fs.ModeSymlink != 0 {\n\t\t\treturn &refusedPathError{", "\t\tif false {\n\t\t\treturn &refusedPathError{"),
                                  ("folder_repo.go", "\tif err := writeFileNoFollow(repo, \"objects/info/alternates\", \".alternates.sanitize\", []byte(gitStore+\"/objects\\n\"), 0o600, time.Time{}, 0o700); err != nil {",
                                   "\t_ = os.MkdirAll(filepath.Join(repo, \"objects\", \"info\"), 0700)\n\tif err := writeAtomic(filepath.Join(repo, \"objects/info/alternates\"), []byte(gitStore+\"/objects\\n\")); err != nil {")],
                                 None, None, ["--only", "safepath"], "safepath_repo_sanitize_refused"),
    # F1 submodule links: <upper>/<module>/.git written through a symlinked module directory again.
    # F1 submodule links: <upper>/<module>/.git written through a symlinked module directory again.
    "submodule_link_follows_symlink": ("folder_repo.go", "\t\tif err := writeFileNoFollow(r.upper(), filepath.Join(rel, \".git\"), \".git.tmp\", []byte(\"gitdir: \"+gd+\"\\n\"), 0o600, time.Time{}, 0o755); err != nil {",
                                       "\t\t_ = os.MkdirAll(filepath.Join(r.upper(), rel), 0755)\n\t\tif err := writeAtomic(filepath.Join(r.upper(), rel, \".git\"), []byte(\"gitdir: \"+gd+\"\\n\")); err != nil {",
                                       ["--only", "safepath"], "safepath_submodule_links_refused"),
    # Ruling F4 (cmd/workspace/folder_gitstate_go.go, folderReap): the reaper's proof counts the git state a tree cannot hold.
    # Ruling F4 (cmd/workspace/folder_gitstate_go.go, folderReap): the reaper's proof counts the git state a tree cannot hold.
    "reaper_ignores_git_work": ("folder_shadow.go", "\tcase len(s.GitWork) > 0:\n", "\tcase false:\n",
                                ["--only", "reap", "--idle-reap-hours", "0.005"], "s5_reap_keeps_stash"),
    # The F4 git state is read by folderGitState (cmd/workspace/folder_gitstate_go.go, since 281b233); each
    # mutant removes the same behaviour its folder_gitstate.py predecessor removed.
    # The F4 git state is read by folderGitState (cmd/workspace/folder_gitstate_go.go, since 281b233); each
    # mutant removes the same behaviour its folder_gitstate.py predecessor removed.
    "gitstate_no_stash": ("folder_gitstate_go.go", "\tif n := len(top.stash()); n > 0 {\n", "\tif n := len(top.stash()); false && n > 0 {\n",
                          ["--only", "reap", "--idle-reap-hours", "0.005"], "s5_reap_keeps_stash"),
    "gitstate_no_hidden_edits": ("folder_gitstate_go.go", "\t\tif len(q) <= 2 || (q[0] >= 'A' && q[0] <= 'Z' && q[0] != 'S') {\n",
                                 "\t\tif true {\n", ["--only", "reap", "--idle-reap-hours", "0.005"], "s5_reap_keeps_skipwt"),
    "gitstate_no_submodules": ("folder_gitstate_go.go", '\t\tif !strings.HasPrefix(line, "160000 ") {\n', "\t\tif true {\n",
                               ["--only", "reap", "--idle-reap-hours", "0.005"], "s5_reap_keeps_subedit"),
    "gitstate_no_own_commits": ("folder_gitstate_go.go", '; mine != "" {\n', '; false && mine != "" {\n',
                                ["--only", "reap", "--idle-reap-hours", "0.005"], "s5_reap_keeps_commit"),
    "shadow_without_stash": ("folder_gitstate_go.go", '\t\tparents = append(parents, gitStateParent{oid, "stash"})\n', "\t\t_ = oid\n",
                             ["--only", "reap", "--idle-reap-hours", "0.005"], "s5_shadow_holds_stash"),
    # Ruling F9: a landed commit (the train re-commits it under a new id) is not the folder's own work.
    # Ruling F9: a landed commit (the train re-commits it under a new id) is not the folder's own work.
    "landed_not_recognised": ("folder_gitstate_go.go", "\t\t\tif gitStateLanded(r, oid, published, publishedTree, publishedIDs) {\n",
                              "\t\t\tif false && gitStateLanded(r, oid, published, publishedTree, publishedIDs) {\n",
                              ["--only", "reap", "--idle-reap-hours", "0.005"], "s5_reap_landed_work"),
    # Amendment N2: patch-id --stable ignores whitespace, so a commit differing from a published one only in
    # indentation counts as landed and its folder is reaped.
    # Amendment N2: patch-id --stable ignores whitespace, so a commit differing from a published one only in
    # indentation counts as landed and its folder is reaped.
    "landed_ignores_whitespace": ("folder_gitstate_go.go", '"patch-id", "--verbatim"', '"patch-id", "--stable"',
                                  ["--only", "reap", "--idle-reap-hours", "0.005"], "s5_reap_keeps_whitespace"),
    # Amendment N1: without the launcher's post-commit sync a commit stays undelivered (kept as waiting,
    # not as unlanded work).
    # Amendment N1: without the launcher's post-commit sync a commit stays undelivered (kept as waiting,
    # not as unlanded work).
    "no_commit_sync": ("tests/agent_sandbox.py", '"GIT_CONFIG_COUNT": "2",', '"GIT_CONFIG_COUNT": "0",',
                       ["--only", "reap", "--idle-reap-hours", "0.005"], "s5_reap_keeps_hooked"),
    # Ruling F8: the jobs' view borrows the client's objects again (as on folder-all4): the owner's rechain of a
    # folder whose commit only the client holds no longer waits for the folder's next request.
    # Ruling F8: the jobs' view borrows the client's objects again (as on folder-all4): the owner's rechain of a
    # folder whose commit only the client holds no longer waits for the folder's next request.
    "jobs_read_client_objects": ("folder_gitview.go", 'copyRepoState(r.Repo, rootfd, "", view, r.EmptyHooks, []string{shadowObjs})',
                                 'copyRepoState(r.Repo, rootfd, "", view, r.EmptyHooks, []string{shadowObjs, filepath.Join(r.Repo, "objects")})',
                                 ["--only", "s2"], "s2_rechain_waits_for_request"),
    # Ruling F5 (folderShadowJob, removeFolder, syncFolders): capped, collected, booked, removed.
    # Ruling F5 (folderShadowJob, removeFolder, syncFolders): capped, collected, booked, removed.
    "shadow_never_collected": ("folder_shadow.go", "; size > r.shadowCap()/2 || packs > 8 {\n", "; false && size+uint64(packs) > 0 {\n",
                               ["--only", "s5"], "s5_shadow_collected"),
    "shadow_cap_not_enforced": ("folder_shadow.go", "\tif need > r.shadowCap() {\n\t\t// Refused", "\tif false {\n\t\t// Refused",
                                ["--only", "s5"], "s5_shadow_cap_refused"),
    "shadow_not_booked": ("spaceloop.go", "\t\tif _, ok := charged[id]; !ok || booked[id] {", "\t\tif true {",
                          ["--only", "s5"], "s5_ledger_books_shadow"),
    "release_keeps_shadow": ("folder_shadow.go", "\t\tif err := removeShadowRepo(r.shadowRepo()); err != nil {",
                             "\t\tif err := error(nil); err != nil {", ["--only", "s5"], "s5_release_collects_shadow"),
}

NOCAP = ("folder.go", '"max_upper_bytes=" + strconv.FormatUint(r.MaxUpperBytes, 10),\n\t}, ",") + folderClassifierOptions(r)',
         '\n\t}, ",") + folderClassifierOptions(r)')


def summary_total(stdout):
    """The number of checks the acceptance ran, from its `total=` line; None when it printed no summary at all
    (it did not finish)."""
    for line in stdout.splitlines():
        if line.startswith("total="):
            return int(line[len("total="):].split()[0])
    return None


def check_lines(stdout, name):
    """The PASS/FAIL lines the acceptance printed for check NAME: one when it ran, none when the tree has no such
    check or the run stopped before reaching it."""
    return [l for l in stdout.splitlines() if l.startswith(("PASS " + name + ":", "FAIL " + name + ":"))]


def acceptance_ran(stdout, stderr=""):
    """None when the acceptance ran checks; otherwise the ERROR detail: it printed no summary (it did not finish),
    or its summary says it selected no check at all."""
    total = summary_total(stdout)
    if total is None:
        return "the acceptance printed no total= line (it did not finish): %s" % (stderr or stdout)[-300:].strip()
    if total == 0:
        return "the acceptance selected no check (total=0): %s" % stdout[-300:].strip()
    return None


def verdict(stdout, name, stderr=""):
    """(HELD|ESCAPED|ERROR, detail) for the mutant whose witness is check NAME, from the acceptance's own output.

    A witness that did not run cannot judge a mutant: zero selected checks, a run that did not finish, and a check
    the tree no longer has are ERROR, never ESCAPED. A check that ran and passed is ESCAPED: the mutant survived
    its witness, which is a real finding."""
    why = acceptance_ran(stdout, stderr)
    if why:
        return "ERROR", why
    lines = check_lines(stdout, name)
    if len(lines) != 1:
        return "ERROR", ("the acceptance printed %d PASS/FAIL lines for %s (no such check in this tree, or the run "
                         "stopped before it): %s" % (len(lines), name, stdout[-300:].strip()))
    return ("HELD" if lines[0].startswith("FAIL") else "ESCAPED"), lines[0][:300]


def tree(dest, edits):
    subprocess.run(["rm", "-rf", dest], check=True)
    os.makedirs(dest)
    archive = subprocess.run(["git", "-C", HERE, "archive", "HEAD"], check=True, capture_output=True).stdout
    subprocess.run(["tar", "-x", "-C", dest], input=archive, check=True)
    for f, old, new in edits:
        # Go sources live under cmd/workspace (slice-layout); mutants name them by file name.
        path = os.path.join(dest, "cmd", "workspace", f) if f.endswith(".go") else os.path.join(dest, f)
        if not os.path.isfile(path):
            raise ValueError("file not found: %s" % os.path.relpath(path, dest))
        text = open(path).read()
        if text.count(old) != 1:
            raise ValueError("%r occurs %d times in %s (must be exactly once)" % (old, text.count(old), f))
        open(path, "w").write(text.replace(old, new))


def main():
    runner, names = sys.argv[1], sys.argv[2:] or list(MUTANTS)
    held = ran = 0
    void = None
    for name in names:
        f, old, new, args, target = MUTANTS[name]
        edits = list(f) if isinstance(f, list) else [(f, old, new)]  # a list: several edits in one mutant
        if args[-1] == "s2":
            edits.insert(0, NOCAP)
        src = os.path.join(WORK, name)
        try:
            tree(src, edits)
        except ValueError as e:
            # An anchor that matches nothing (or twice) leaves the mechanism in place: the mutant proves nothing.
            print("ERROR mutant=%s check=%s: not applied: %s" % (name, target, e), flush=True)
            void = "%s: the edit was not applied" % name
            break
        env = dict(os.environ, FOLDER_SRC=src, FOLDER_TREE=os.path.join(WORK, name + "-bin"))
        if args[-1] == "kill":
            env["FOLDER_TAGS"] = "testhooks"  # the kill hooks exist only in a test build
        p = subprocess.run([runner, "mutant-" + name] + args, env=env, capture_output=True, text=True)
        ran += 1
        v, detail = verdict(p.stdout, target, p.stderr)
        if v == "ERROR":
            print("ERROR mutant=%s check=%s: %s" % (name, target, detail), flush=True)
            void = "%s: %s" % (name, detail)
            break
        held += v == "HELD"
        print("%s mutant=%s check=%s: %s" % ("HELD" if v == "HELD" else "NOT-HELD", name, target, detail), flush=True)
    print("mutants total=%d held=%d" % (ran, held))
    if void:
        print("folder mutants: the run is void: %s; no mutant after it ran" % void, flush=True)
        sys.exit(2)
    sys.exit(0 if held == ran else 1)


if __name__ == "__main__":
    main()

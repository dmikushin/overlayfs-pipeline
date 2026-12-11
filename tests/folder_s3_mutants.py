#!/usr/bin/env python3
"""Negative controls of the S3 acceptance (tests/folder_s3_acceptance.py): each mutant removes one
mechanism from a copy of the committed tree, and the check that names the mechanism must FAIL.

usage: folder_s3_mutants.py RUNNER [NAME...]

RUNNER is slices/folder-s3/run.sh (`RUNNER LOGNAME SCRIPT ARGS...`, building $FOLDER_SRC into
$FOLDER_TREE). Prints one line per mutant and `mutants total= held=`.

A mutant whose edit does not apply, whose acceptance ran no check, or whose check the acceptance
printed no PASS/FAIL line for (a renamed check, a run that stopped first) is ERROR: it proves
nothing, it is never counted as HELD or ESCAPED, it stops the run, and the exit status is 2.
"""
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from folder_mutants import tree, verdict  # noqa: E402

WORK = os.environ.get("FOLDER_S3_MUTANTS_WORK", "/dev/shm/slice-folder-s3/mutants-%d" % os.getpid())  # per run
MAIN = ["folder_s3_acceptance.py", "--only", "main"]
KILL = ["folder_s3_acceptance.py", "--only", "kill"]
SUBMODULE = ["folder_s3_acceptance.py", "--only", "submodule"]

# name: ([(file, old, new)...], acceptance args, check that must fail)
MUTANTS = {
    "no_sanitize": ([("folder_repo.go", "func sanitizeFolderRepo(repo, emptyHooks string) error {\n",
                      "func sanitizeFolderRepo(repo, emptyHooks string) error {\n\tif !strings.HasSuffix(repo, \".tmp\") {\n\t\treturn nil\n\t}\n")],
                    MAIN, "s3_engine_git_ignores_planted_filter"),
    "no_protect": ([("folder.go", '"protect=" + strings.Join(folderGitProtect, ":"), ', "")], MAIN, "s3_config_protected_on_host"),
    "sandbox_rw_config": ([("tests/agent_sandbox.py", '    for name in ("config", "hooks"):\n', '    for name in ():\n')],
                          # Re-pointed: s3_config_hooks_readonly_in_sandbox cannot see this layer since the git
                          # mount's recursive protect= refuses the same writes one layer lower (folder-git's
                          # report: ESCAPED); the mountinfo check looks at the sandbox's binds themselves.
                          MAIN, "s3_config_hooks_ro_binds_in_sandbox"),
    "no_peer_check": ([("folder_agent.go", "if int(cred.Uid) != r.OwnerUID {", "if false {")], MAIN, "s3_peer_check_refuses_non_owner"),
    "proxy_forwards_all": ([("folder_agent.go", "	if !slices.Contains(agentChannelOps, op) {\n", "	if false {\n"),
                            # agentTranslateNoPack's last refusal: an op without a pack (`down`) ends there since
                            # 170d1f4 split agentTranslate; agentTranslate ends with the same line, hence the context.
                            ("folder_agent.go", '-op", "undelete", "-id", id}, args...), nil, nil\n	}\n	return nil, nil, agentRefusal(id, "%q is not allowed", op)\n',
                             '-op", "undelete", "-id", id}, args...), nil, nil\n	}\n	return append([]string{op}, args...), nil, nil\n')],
                           MAIN, "s3_refused_down"),
    "land_any_commit": ([("folder_agent.go", "			if err := inRepo(key); err != nil {", "			if err := inRepo(key); false {")],
                        # The guard the mutant removes: the proxy refuses a commit neither its pack nor the
                        # canonical objects brought, which is now checked where a commit key is translated
                        # (`explain`, agentTranslate). It was written for `agent land`, whose op (and its
                        # inRepo(oid) before the pack import) went with the landing adapter in 74cd3ca; the
                        # check it must break, s3_other_commit_refused_by_proxy, reaches the proxy through a
                        # client shimming an empty pack, so the name is kept and the anchor follows the code.
                        MAIN, "s3_other_commit_refused_by_proxy"),
    "socket_open_to_all": ([("folder_agent.go", "if err := os.Chmod(path, 0600); err != nil {", "if err := os.Chmod(path, 0666); err != nil {")],
                           MAIN, "s3_socket_mode"),
    "release_keeps_repo": ([("folder.go", "for _, dir := range []string{r.Git.Repo + \".tmp\", r.Git.Repo, r.repoWork()} {",
                             "for _, dir := range []string{} {")], MAIN, "s3_release_removes_repo"),
    "whiteouts_kept": ([("folder_repo.go", "		if d.Type()&fs.ModeCharDevice != 0 {", "		if false {")], MAIN, "s3_repo_no_whiteouts_after_engine_run"),
    "no_create_recovery": ([("folder.go", "		if err := recoverCreate(ctx, cfg, cid); err != nil {", "		if err := error(nil); err != nil {")],
                           KILL, "kill_create_folder-create-view"),
    # .git/modules from the top lower only (the defect before mergeLayerDir).
    "modules_top_layer_only": ([("folder_repo.go", "for i := len(layers) - 1; i >= 0; i-- {", "for i := 0; i >= 0; i-- {")],
                               SUBMODULE, "s3_submodule_status_after_landing"),
    # Ruling F3: protection of everything git reads as configuration or a pointer, and the classifier's own git directory.
    "git_mount_protects_top_only": ([("folder.go", '"protect=" + strings.Join(folderGitProtect, ":"), ', '"protect=config:hooks", ')],
                                    MAIN, "s3_git_mount_protects_pointers"),
    "classifier_follows_dotgit": ([("folder.go", '\treturn ",git_dir=" + r.shadowRepo() + ",git_refs=" + shadowHeadRef + r.ID\n',
                                    '\treturn ",git_refs=HEAD"\n')], MAIN, "s3_classifier_ignores_agent_gitdir"),
}


def main():
    runner, names = sys.argv[1], sys.argv[2:] or list(MUTANTS)
    held = ran = 0
    void = None
    for name in names:
        edits, args, target = MUTANTS[name]
        src = os.path.join(WORK, name)
        try:
            tree(src, edits)
        except ValueError as e:
            print("ERROR %s: not applied: %s" % (name, e), flush=True)
            void = "%s: the edit was not applied" % name
            break
        env = dict(os.environ, FOLDER_SRC=src, FOLDER_TREE=os.path.join(WORK, name + "-bin"))
        if args is KILL:
            env["FOLDER_TAGS"] = "testhooks"
        p = subprocess.run([runner, "mutant-" + name] + args, env=env, capture_output=True, text=True)
        ran += 1
        v, detail = verdict(p.stdout, target, p.stderr)
        if v == "ERROR":
            print("ERROR %s: %s" % (name, detail), flush=True)
            void = "%s: %s" % (name, detail)
            break
        held += v == "HELD"
        print("%s %s: %s %s" % (v, name, target, detail), flush=True)
    print("mutants total=%d held=%d" % (ran, held))
    if void:
        print("s3 mutants: the run is void: %s; no mutant after it ran" % void, flush=True)
        sys.exit(2)
    sys.exit(0 if held == ran else 1)


if __name__ == "__main__":
    main()

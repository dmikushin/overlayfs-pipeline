#!/usr/bin/env python3
"""Negative controls of the S3 acceptance (tests/folder_s3_acceptance.py): each mutant removes one
mechanism from a copy of the committed tree, and the check that names the mechanism must FAIL.

usage: folder_s3_mutants.py RUNNER [NAME...]

RUNNER is slices/folder-s3/run.sh (`RUNNER LOGNAME SCRIPT ARGS...`, building $FOLDER_SRC into
$FOLDER_TREE). Prints one line per mutant and `mutants total= held=`.
"""
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from folder_mutants import tree  # noqa: E402

WORK = "/dev/shm/slice-folder-s3/mutants"
MAIN = ["folder_s3_acceptance.py", "--only", "main"]
KILL = ["folder_s3_acceptance.py", "--only", "kill"]
SUBMODULE = ["folder_s3_acceptance.py", "--only", "submodule"]

# name: ([(file, old, new)...], acceptance args, check that must fail)
MUTANTS = {
    "no_sanitize": ([("folder_repo.go", "func sanitizeFolderRepo(repo, emptyHooks string) error {\n",
                      "func sanitizeFolderRepo(repo, emptyHooks string) error {\n\tif !strings.HasSuffix(repo, \".tmp\") {\n\t\treturn nil\n\t}\n")],
                    MAIN, "s3_engine_git_ignores_planted_filter"),
    "no_protect": ([("folder.go", '"protect=" + strings.Join(folderGitProtect, ":"), ', "")], MAIN, "s3_config_protected_on_host"),
    "sandbox_rw_config": ([("deploy/agent_sandbox.py", '    for name in ("config", "hooks"):\n', '    for name in ():\n')],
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
    "land_any_commit": ([("folder_agent.go", "		if err := inRepo(oid); err != nil {\n			return nil, nil, err\n		}\n		if op == \"measure\"",
                          "		if op == \"measure\"")],
                         # Re-pointed: since the pack is made in the sandbox, `agent land <other folder's commit>`
                         # stops in the client (s3_other_refs_unreachable passes with or without the proxy's
                         # check); a client shimming an empty pack reaches the proxy.
                         MAIN, "s3_other_commit_refused_by_proxy"),
    "socket_open_to_all": ([("folder_agent.go", "if err := os.Chmod(path, 0600); err != nil {", "if err := os.Chmod(path, 0666); err != nil {")],
                           MAIN, "s3_socket_mode"),
    "release_keeps_repo": ([("folder.go", "for _, dir := range []string{r.Repo + \".tmp\", r.Repo, r.repoWork()} {",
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
    held = 0
    for name in names:
        edits, args, target = MUTANTS[name]
        src = os.path.join(WORK, name)
        tree(src, edits)
        env = dict(os.environ, FOLDER_SRC=src, FOLDER_TREE=os.path.join(WORK, name + "-bin"))
        if args is KILL:
            env["FOLDER_TAGS"] = "testhooks"
        p = subprocess.run([runner, "mutant-" + name] + args, env=env, capture_output=True, text=True)
        lines = p.stdout.splitlines()
        failed = any(l.startswith("FAIL %s:" % target) for l in lines)
        ran = any(l.startswith("total=") for l in lines)
        ok = failed and ran
        held += ok
        print("%s %s: %s fails=%s total_line=%s" % ("HELD" if ok else "ESCAPED", name, target, failed, ran), flush=True)
    print("mutants total=%d held=%d" % (len(names), held))
    sys.exit(0 if held == len(names) else 1)


if __name__ == "__main__":
    main()

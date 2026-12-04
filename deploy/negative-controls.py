#!/usr/bin/env python3
"""negative-controls.py WORKDIR [NAME...] -- remove one protection at a time and
show that the integration scenario guarding it fails.

Each mutant is `git archive HEAD` of this repository unpacked into
WORKDIR/<name>, with one exact source edit (refused if the text is not found),
built, and run with integration_test.py -k on the named scenarios. A control
holds when at least one of its scenarios FAILS. Mutants run in parallel.
"""
import concurrent.futures
import os
import subprocess
import sys
from pathlib import Path

MUTANTS = {
    # name: (file, old text, new text, scenarios)
    'no_store_overmount': ('main.go', '\tif err := isolate.apply(); err != nil {', '\tif err := error(nil); err != nil {',
                           ['build_isolation', 'daemon_project', 'review_r4_seed_sandbox']),
    'no_projects_readonly': ('isolation.go', '\t\tiso.ReadOnly = []string{c.Projects}', '', ['build_isolation']),
    'no_socket_dir_hidden': ('isolation.go', 'hidden := []string{c.Root, c.State, filepath.Dir(c.Socket)}',
                             'hidden := []string{c.Root, c.State}', ['build_isolation']),
    'no_log_dir_hidden': ('isolation.go', '\t\thidden = append(hidden, filepath.Dir(c.LogFile))', '', ['build_isolation']),
    # R2: covers locked by the build's own user namespace; the build's own /proc.
    'no_nested_userns': ('main.go', '\tif isolate != nil {\n\t\t// A build gets a user namespace', '\tif false {\n\t\t// A build gets a user namespace',
                         ['review_r2_locked_covers']),
    'no_build_proc': ('isolation.go', 'if err := unix.Mount("proc", "/proc", "proc", unix.MS_NOSUID|unix.MS_NODEV|unix.MS_NOEXEC, ""); err != nil {',
                      'if err := error(nil); err != nil {', ['review_proc_isolation']),
    # R8
    'control_dir_visible': ('daemon.go', '\tif err := os.Setenv(controlEnv, control); err != nil {', '\tif false {', ['review_r8_control_hidden']),
    # R1, R3: typed requests.
    'no_allow_list': ('daemon.go', '\tschema, ok := requestSchemas[argv[0]]\n\tif !ok {', '\tschema, ok := requestSchemas[argv[0]]\n\tif !ok && false {',
                      ['daemon_project']),
    'no_flag_check': ('daemon.go', '\t\t\treturn fmt.Errorf("%s: flag %q is not allowed through the control socket", argv[0], arg)', '\t\t\tcontinue',
                      ['daemon_project']),
    'no_descriptor_count': ('daemon.go', '\tif extra != schema.extra {', '\tif false && extra != schema.extra {', ['daemon_project']),
    'land_targets_unchecked': ('daemon.go', '\t\t\tif len(args) < 2 || !oidPattern.MatchString(args[0]) {', '\t\t\tif false {',
                               ['review_r1_adapter_mode']),
    'adapter_mode_from_arguments': ('project.go', '\targs := []string{"--land"}', '\targs := []string{}', ['review_r1_adapter_mode']),
    'root_write_allowed': ('daemon.go', '\t"root":  {positional: onlyNames("root name", 1, 1)},', '\t"root":  {positional: onlyNames("root name", 1, 2)},',
                           ['review_r3_client_cannot_write']),
    'sweep_apply_allowed': ('daemon.go', '\t"sweep": {positional: onlyNames("root", 0, 64)},', '\t"sweep": {bools: []string{"apply"}, positional: onlyNames("root", 0, 64)},',
                            ['review_r3_client_cannot_write']),
    # R4 and project namespaces.
    'no_seed_lock': ('overlay-land.sh', '    flock 8\n', '', ['review_r4_seed_sandbox']),
    'no_project_namespace': ('project.go', ' "OVERLAY_LAND_NAMESPACE="+p.name,', '', ['review_projects_isolated']),
    'no_warm_chmod': ('overlay-land.sh', '    chmod 0700 "$warm"\n', '', ['daemon_project']),
    # R5: request supervisor.
    'reaper_not_at_start': ('reaper.go', '\tr.trigger()\n\tgo func() {', '\tgo func() {', ['review_u2_reap_after_daemon_kill']),
    'reaper_not_after_request': ('daemon.go', '\treap.trigger()\n', '\t_ = reap\n', ['review_u2_hung_prepare']),
    'reaper_not_periodic': ('reaper.go', '\t\t\tcase <-ticker.C:\n', '', ['review_t5_request_reclaim']),
    'supervisor_not_namespace_init': ('supervisor.go', '\tif os.Getenv(supervisorInitEnv) == "" {', '\tif false {', ['review_s5_supervisor_killed', 'review_t5_request_reclaim']),
    'request_no_pid_namespace': ('supervisor.go', 'syscall.CLONE_NEWUSER | syscall.CLONE_NEWPID,', 'syscall.CLONE_NEWUSER,',
                                 ['review_r5_supervisor', 'review_s5_supervisor_killed']),
    'request_no_pdeathsig': ('supervisor.go', '\t\tPdeathsig:   syscall.SIGKILL,\n', '', ['review_s5_supervisor_killed']),
    'daemon_without_supervisor': ('daemon.go', '\targv := append([]string{"request-supervisor", strconv.Itoa(cfg.CleanupTimeoutSeconds), strconv.Itoa(len(files) - 3),\n\t\tself, req.Argv[0]',
                                  '\t_ = strconv.Itoa\n\targv := append([]string{req.Argv[0]', ['daemon_project']),
    'no_hangup_handling': ('daemon.go', '\tcase <-hangup:\n\t\tlog.Warn("client hung up; terminating its command", "argv", req.Argv, "child", cmd.Process.Pid)\n\t\tterminate(cfg, cmd, done)\n',
                           '', ['daemon_project']),
    # R6: daemon lifetime and limits.
    'no_shutdown_close': ('daemon.go', '\t\tfor conn := range conns {\n\t\t\tconn.Close()\n\t\t}\n', '', ['review_r6_daemon_lifetime']),
    'accept_error_fatal': ('daemon.go', '\t\t// EMFILE and the like: the connection stays queued; retry.\n',
                           '\t\treturn fmt.Errorf("daemon: accept: %w", err)\n', ['review_r6_daemon_lifetime']),
    'no_request_deadline': ('daemon.go', '\t_ = conn.SetReadDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))\n', '',
                            ['review_r6_request_limits']),
    'no_max_clients': ('daemon.go', '\t\tcase slots <- struct{}{}:\n\t\tdefault:\n', '\t\tcase slots <- struct{}{}:\n\t\tdefault:\n\t\t\tgo func() { slots <- struct{}{} }()\n\t\t\tbreak\n',
                       ['review_r6_request_limits']),
    'descriptor_cap_per_message': ('daemon.go', '\t\t\t\tif len(files) > maxDescriptors {', '\t\t\t\tif false {', ['review_s3_descriptor_fragments']),
    'lease_fd_inherited': ('main.go', '\t\t\t\tunix.CloseOnExec(fd)\n', '\t\t\t\t_ = fd\n', ['review_s6_lease_fd']),
    'reply_no_write_deadline': ('daemon.go', '\t\t_ = conn.SetWriteDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))\n', '',
                                ['review_t3_unread_error_reply']),
    'no_ctrunc_check': ('daemon.go', '\t\tif err == nil && flags&unix.MSG_CTRUNC != 0 {', '\t\tif err == nil && flags&unix.MSG_CTRUNC != 0 && false {',
                        ['review_t4_truncated_descriptors']),
    'ctrunc_fds_not_taken': ('daemon.go', 'return req, files, fmt.Errorf("request carries more than %d descriptors in one message', 'return req, nil, fmt.Errorf("request carries more than %d descriptors in one message',
                             ['review_u1_truncated_fds_closed']),
    # R7
    'compensation_after_prepare': ('publication.go', '\t\treturn fmt.Errorf("prepare build from %q (layer %q): %w", parent, physical, err)',
                                   '\t\tactive = ""\n\t\treturn fmt.Errorf("prepare build from %q (layer %q): %w", parent, physical, err)',
                                   ['review_r7_prepare_compensation']),
    'prepare_cancellable': ('publication.go', 'context.WithTimeout(context.WithoutCancel(ctx), cfg.lockTimeout())', 'context.WithTimeout(ctx, cfg.lockTimeout())',
                            ['review_s1_prepare_cancelled_early']),
    'seed_rebuilds_existing': ('overlay-land.sh', '    if "$bs" list | awk -F', '    if false && "$bs" list | awk -F', ['review_s2_seed_resumes']),
    'seed_root_no_cas': ('overlay-land.sh', 'if [[ $current != "$prev" || $head != "$tip" ]]; then', 'if [[ $head != "$tip" ]]; then', ['review_s2_seed_root_cas']),
    'seed_no_ref_recheck': ('overlay-land.sh', 'if [[ $current != "$prev" || $head != "$tip" ]]; then', 'if [[ $current != "$prev" ]]; then',
                            ['review_t2_seed_superseded']),
    # R9: release verification.
    'no_release_verify': ('install.sh', 'if [[ -n $activate ]]; then\n    verify\n', 'if [[ -n $activate ]]; then\n', ['review_r9_release_manifest']),
    # R10
    'no_quarantine': ('project.go', '\tindex.Env = append(os.Environ(), "GIT_OBJECT_DIRECTORY="+quarantine, "GIT_ALTERNATE_OBJECT_DIRECTORIES="+store)\n', '',
                      ['review_r10_pack_cleanup']),
    # Round one.
    'no_empty_file_refusal': ('overlay-land.sh', 'if [[ -n $emptied ]]; then', 'if false; then', ['daemon_project']),
    'no_client_mirror': ('project.go', '\t\terr = mirror.Run()', '\t\terr = nil', ['daemon_project']),
    'no_thin_pack': ('project.go', '\tif objectsFD >= 0 {', '\tif false {', ['daemon_project']),
}


def run(name, work, src, binary_dir):
    file, old, new, scenarios = MUTANTS[name]
    tree = work / name
    subprocess.run(['rm', '-rf', tree], check=True)
    tree.mkdir(parents=True)
    subprocess.run(f'git -C {src} archive HEAD | tar -x -C {tree}', shell=True, check=True)
    path = tree / file
    text = path.read_text()
    if old not in text:
        return name, 'ERROR', f'text to remove not found in {file}'
    path.write_text(text.replace(old, new, 1))
    # install.sh builds the committed HEAD of its repository: the mutant is one.
    genv = dict(os.environ, GIT_AUTHOR_NAME='m', GIT_AUTHOR_EMAIL='m@m', GIT_COMMITTER_NAME='m', GIT_COMMITTER_EMAIL='m@m',
                GIT_CONFIG_GLOBAL='/dev/null')
    subprocess.run(f'git init -q . && git add -A && git commit -qm "mutant {name}"', shell=True, cwd=tree, check=True, env=genv)
    log = work / f'{name}.log'
    with open(log, 'w') as out:
        build = subprocess.run(['go', 'build', '-o', tree / 'bs', '.'], cwd=tree, stdout=out, stderr=out,
                               env=dict(os.environ, GO111MODULE='on'))
        if build.returncode:
            return name, 'ERROR', f'build failed, see {log}'
        failed = []
        for scenario in scenarios:
            r = subprocess.run([sys.executable, tree / 'integration_test.py', tree / 'bs', '-k', scenario], cwd=tree,
                               stdout=out, stderr=subprocess.STDOUT)
            if r.returncode:
                failed.append(scenario)
    if failed:
        return name, 'HOLDS', f'failing without it: {" ".join(failed)} (log {log})'
    return name, 'NOT SHOWN', f'all of {" ".join(scenarios)} pass without it (log {log})'


def main():
    work = Path(sys.argv[1]).resolve()
    names = sys.argv[2:] or list(MUTANTS)
    src = Path(__file__).resolve().parent.parent
    work.mkdir(parents=True, exist_ok=True)
    with concurrent.futures.ThreadPoolExecutor(len(names)) as pool:
        results = list(pool.map(lambda n: run(n, work, src, None), names))
    for name, verdict, detail in results:
        print(f'{verdict:9} {name}: {detail}')
    held = sum(v == 'HOLDS' for _, v, _ in results)
    print(f'total={len(results)} held={held} not_held={len(results) - held}')
    sys.exit(0 if held == len(results) else 1)


main()

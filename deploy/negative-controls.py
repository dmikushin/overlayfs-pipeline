#!/usr/bin/env python3
"""negative-controls.py WORKDIR [NAME...] -- remove one protection at a time and
show that the integration scenario guarding it fails.

Each mutant is `git archive HEAD` of this repository unpacked into
WORKDIR/<name>, with one exact source edit: the text must occur exactly once
in its file (refused otherwise, naming the lines it occurs at, so a site added
later with the same text can neither be left unguarded nor silently take the
mutant's place),
built, and run with integration_test.py -k on the named scenarios. A control
holds when at least one of its scenarios FAILS at its own assertions. Mutants
run in parallel. A mutated tree that does not compile proves nothing: the
mutant is ERROR with the compiler's first lines, never HOLDS or NOT SHOWN, and
the run continues with the other mutants. The Go unit tests (go:TestName) run
from a test binary compiled before any scenario, so a compile (or vet) failure
of `go test` can never be read as a failing test.

Each mutant repository is a git repository with the fork submodule checked out
at the recorded commit (install.sh needs it), like a developer checkout. A
scenario whose output carries a setup-failure signature (SETUP_SIGNATURES: a
missing commit, binary, toolchain...) proves nothing about the mutated
mechanism: the mutant is reported ERROR, never HOLDS, and the run stops (no
further mutant starts) and exits 2. The no-op mutant NOOP_CONTROL (a change
that alters nothing) always runs too: it must be NOT SHOWN; if it HOLDS, the
scenarios fail for a reason of the runner's, and the run exits 2.

Nothing runs at import (a tool that loads this module starts no mutant, no
build and no mount); --list names every mutant without running one.

The fork binaries and cargo home are under the scratch root of the checkout
($OVERLAYFS_PIPELINE_SCRATCH, else CHECKOUT/.scratch/fuse-build; the trees
themselves are under WORKDIR).
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import threading
import sys
from pathlib import Path

# The Go daemon's sources live under this directory; mutant entries name the
# file relative to it.
GO_DIR = 'cmd/build-snapshotter'
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'tests'))
import scratch_paths  # noqa: E402  (host paths: $OVERLAYFS_PIPELINE_SCRATCH or CHECKOUT/.scratch)

MUTANTS = {
    # name: (file, old text, new text, scenarios)
    'no_store_overmount': ('main.go', '\tif err := isolate.apply(); err != nil {', '\tif err := error(nil); err != nil {',
                           ['build_isolation', 'daemon_project', 'review_r4_seed_sandbox']),
    'no_socket_dir_hidden': ('isolation.go', 'ro := []string{c.Root, c.State, filepath.Dir(c.Socket)}',
                             'ro := []string{c.Root, c.State}', ['build_isolation']),
    'no_log_dir_hidden': ('isolation.go', '\t\tro = append(ro, filepath.Dir(c.LogFile))', '', ['build_isolation']),
    # R2: covers locked by the build's own user namespace; the build's own /proc.
    'no_nested_userns': ('main.go', '\tif isolate != nil {\n\t\t// A build gets a user namespace', '\tif false {\n\t\t// A build gets a user namespace',
                         ['review_r2_locked_covers']),
    'no_build_proc': ('isolation.go', '\tif err := unix.Mount("proc", at("/proc"), "proc", unix.MS_NOSUID|unix.MS_NODEV|unix.MS_NOEXEC, ""); err != nil {', '\tif err := error(nil); err != nil {', ['review_proc_isolation']),
    # R8
    'control_dir_unprotected': ('project.go', ', filepath.Dir(cfg.LogFile), filepath.Dir(cfg.Control)} {', ', filepath.Dir(cfg.LogFile)} {', ['compose_project_file']),
    # R1, R3: typed requests.
    'no_allow_list': ('daemon.go', '\tschema, ok := requestSchemas[argv[0]]\n\tif !ok {', '\tschema, ok := requestSchemas[argv[0]]\n\tif !ok && false {',
                      ['daemon_project']),
    'no_flag_check': ('daemon.go', '\t\t\treturn fmt.Errorf("%s: flag %q is not allowed through the control socket", argv[0], clipClient(arg))', '\t\t\tcontinue',
                      ['daemon_project']),
    'no_descriptor_count': ('daemon.go', '!slices.Contains(allowed, extra) && !(len(allowed) == 0 && extra == 0) {', 'false {', ['daemon_project']),
    'land_targets_unchecked': ('daemon.go', '\t\t\tif len(args) < 1 || !oidPattern.MatchString(args[0]) {', '\t\t\tif false {',
                               ['review_r1_adapter_mode']),
    'adapter_mode_from_arguments': ('project.go', 'return p.adapter(ctx, append([]string{"--land"}, positional...)...)', 'return p.adapter(ctx, positional...)', ['review_r1_adapter_mode']),
    # R4 and project namespaces.
    'no_path_chmod': ('compose.go', '\treturn unix.Fchmod(fd, 0700)', '\treturn nil', ['review_w3_symlinked_path']),
    # R5: request supervisor.
    'reaper_not_at_start': ('reaper.go', '\tr.trigger()\n\tgo func() {', '\tgo func() {', ['review_u2_reap_after_daemon_kill']),
    'reaper_not_after_request': ('daemon.go', '\treap.trigger()\n', '\t_ = reap\n', ['review_u2_hung_prepare']),
    'reaper_not_periodic': ('reaper.go', '\t\t\tcase <-ticker.C:\n\t\t\tcase <-r.kick:\n', '\t\t\tcase <-r.kick:\n', ['review_t5_request_reclaim']),
    'supervisor_not_namespace_init': ('supervisor.go', '\tif os.Getenv(supervisorInitEnv) == "" {\n\t\tself, err := os.Executable()', '\tif false {\n\t\tself, err := os.Executable()', ['review_s5_supervisor_killed', 'review_t5_request_reclaim']),
    'request_no_pid_namespace': ('supervisor.go', 'syscall.CLONE_NEWUSER | syscall.CLONE_NEWPID | syscall.CLONE_NEWNS,', 'syscall.CLONE_NEWUSER | syscall.CLONE_NEWNS,',
                                 ['review_r5_supervisor', 'review_s5_supervisor_killed']),
    'request_no_pdeathsig': ('supervisor.go', '\t\tPdeathsig:   syscall.SIGKILL,\n', '', ['review_s5_supervisor_killed']),
    'daemon_without_supervisor': ('daemon.go', '\targv := append([]string{"request-supervisor", strconv.Itoa(cfg.CleanupTimeoutSeconds), strconv.Itoa(len(files) - 3),\n\t\tself, req.Argv[0]',
                                  '\t_ = strconv.Itoa\n\targv := append([]string{req.Argv[0]', ['daemon_project']),
    'no_hangup_handling': ('daemon.go', '\tcase <-hangup:\n\t\tlog.Warn("client hung up; terminating its command", "event", "client_gone", "argv", req.Argv, "child", cmd.Process.Pid)\n\t\tabandoned = !terminate(cfg, cmd, done)\n\t\tcode = 128 + int(syscall.SIGKILL)\n',
                           '', ['daemon_project']),
    # R6: daemon lifetime and limits.
    'no_shutdown_close': ('daemon.go', '\t\tfor conn := range conns {\n\t\t\tconn.Close()\n\t\t}\n', '', ['review_r6_daemon_lifetime']),
    'accept_error_fatal': ('daemon.go', '\t\t// EMFILE and the like: the connection stays queued; retry.\n',
                           '\t\treturn fmt.Errorf("daemon: accept: %w", err)\n', ['review_r6_daemon_lifetime']),
    'no_request_deadline': ('daemon.go', '\t_ = conn.SetReadDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))\n', '',
                            ['review_r6_request_limits']),
    'no_max_clients': ('daemon.go', 'func (a *admission) connect(uid uint32) (func(), string) {\n', 'func (a *admission) connect(uid uint32) (func(), string) {\n\treturn func() {}, ""\n',
                       ['review_r6_request_limits']),
    'descriptor_cap_per_message': ('daemon.go', '\t\tif len(files) > maxDescriptors {', '\t\tif false {', ['review_s3_descriptor_fragments']),
    'lease_fd_inherited': ('main.go', '\t\t\t\tunix.CloseOnExec(fd)\n', '\t\t\t\t_ = fd\n', ['review_s6_lease_fd']),
    'reply_no_write_deadline': ('daemon.go', '\t\t_ = conn.SetWriteDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))\n', '',
                                ['review_t3_unread_error_reply', 'review_t3_unread_large_reply']),
    'no_ctrunc_check': ('daemon.go', '\t\tif err == nil && flags&unix.MSG_CTRUNC != 0 {', '\t\tif err == nil && flags&unix.MSG_CTRUNC != 0 && false {',
                        ['review_t4_truncated_descriptors']),
    'ctrunc_fds_not_taken': ('daemon.go', 'return req, files, fmt.Errorf("request carries more than %d descriptors in one message', 'return req, nil, fmt.Errorf("request carries more than %d descriptors in one message',
                             ['review_u1_truncated_fds_closed']),
    'sweep_ignores_projects': ('gc.go', '\troots = append(slices.Clone(roots), generations...)\n', '\t_ = generations\n', ['review_u3_stale_root']),
    # Round 11.
    'sigpipe_kills': ('main.go', '\tsignal.Notify(make(chan os.Signal, 1), syscall.SIGPIPE)\n', '', ['review_q1_client_descriptors']),
    'stdout_unbuffered': ('ops.go', '\treturn b.buf.Write(p)\n}', '\treturn os.Stdout.Write(p)\n}', ['review_q1_client_descriptors']),
    'adapter_stderr_direct': ('project.go', '\tcmd.Stdout, cmd.Stderr = clientStdout, buildOutput\n', '\tcmd.Stdout, cmd.Stderr = clientStdout, os.Stderr\n', ['review_q1_client_descriptors']),
    'publish_failure_retried': ('train.go', 'const publishRetries = 3', 'const publishRetries = 1000000', ['review_q3_publish_failure_final']),
    'rebuilds_unbounded': ('train.go', '\t\tif attempt > cfg.MaxAttempts {', '\t\tif false {', ['review_q3_rebuild_cap']),
    'seed_output_direct': ('compose.go', '\t\t\t\tcmd.Stdout, cmd.Stderr = buildOutput, buildOutput', '\t\t\t\tcmd.Stdout, cmd.Stderr = os.Stderr, os.Stderr', ['review_q1_client_descriptors']),
    'reservation_no_rescan': ('reservation.go', '\t\t\t\tchanged = true\n\t\t\t\treturn nil\n\t\t\t})', '\t\t\t\tholders = q.holders(ahead[0])\n\t\t\t\treturn nil\n\t\t\t})', ['review_q4_reservation_diagnostic']),
    'adapter_waits_for_pipes': ('project.go', '\tcmd.WaitDelay = time.Second\n', '', ['daemon_project']),
    # Round 12.
    'waitdelay_is_failure': ('project.go', '\tif errors.Is(err, exec.ErrWaitDelay) && cmd.ProcessState != nil {', '\tif false {', ['review_r12_1_orphaned_pipe']),
    'decisive_not_resent': ('ops.go', '\t\t\tfor _, line := range w.decisive {\n\t\t\t\t_, _ = w.out.Write(line)\n\t\t\t}', '\t\t\t_ = w.decisive', ['review_r12_2_outcome_lines']),
    # adapter_lines_not_audited REMOVED by integrate-g10: NOT SHOWN 3/3 alone (at main+slice-r12 92f65f9 and at the group-1 tip,
    # logs slices/integrate-g10/logs/nc-{g1,r12,fx}-adapter_lines_not_audited.log). review_r12_2_outcome_lines' refusal comes from
    # the prepare phase, whose stderr the train captures (train.go) and audits itself in the 'prepare failed; not a verdict'
    # record (adapter= attribute); the scenario's audit log has no msg=adapter record at all even unmutated (measured: an
    # assertion on msg=adapter failed on the clean tree), so ops.go's adapter audit line is not reached by this scenario.
    # It HELD in fullgate only because the scenario then failed at its stale wording. The audit line and the scenario stay.
    # Text was: 'adapter_lines_not_audited': ('ops.go', '\t\t\tauditLogger.Info("adapter", "line", string(bytes.TrimSpace(line)))\n', '', ['review_r12_2_outcome_lines']),
    'reread_failure_ignored': ('overlay-land.sh', '                now=$(git -C "$repo" rev-parse --verify "$ref") || {', '                now=$(git -C "$repo" rev-parse --verify "$ref") || true; [[ -n x ]] || {',
                               ['review_r12_3_reread_failure']),
    'transient_update_final': ('overlay-land.sh', '                exit 78\n', '                exit 1\n', ['review_r12_5_transient_publish_failure']),
    # Round 13.
    'sighup_kills_daemon': ('daemon.go', 'signal.Notify(signals, syscall.SIGHUP, syscall.SIGTERM, syscall.SIGINT, syscall.SIGUSR2)', 'signal.Notify(signals, syscall.SIGTERM, syscall.SIGINT, syscall.SIGUSR2)', ['review_p4_daemon_signals']),
    'daemon_stop_unlogged': ('daemon.go', '\t\t\tlogger.Info("daemon stopped")\n', '', ['review_p4_daemon_signals']),
    'caches_not_created': ('compose.go', '\t\tfor _, cache := range spec.Landing.Caches {\n\t\t\tif err := preparePath(cache.Path); err != nil {', '\t\tfor _, cache := range []cacheVolume{} {\n\t\t\tif err := preparePath(cache.Path); err != nil {', ['review_p2_caches']),
    'purge_keeps_caches': ('compose.go', '\t\t\tfor _, cache := range p.file.Landing.Caches {\n\t\t\t\tpaths = append(paths, cache.Path)', '\t\t\tfor _, cache := range p.file.Landing.Caches {\n\t\t\t\t_ = cache', ['review_p2_caches']),
    'cache_path_unchecked': ('project.go', '\t\t\t\tproblems = append(problems, pathProblems(cfg, "landing.caches."+name, dir)...)\n', '', ['review_p2_caches']),
    'build_shares_host_network': ('main.go', '\tif isolate != nil && !isolate.Network {', '\tif false {', ['review_p3_network']),
    'loopback_left_down': ('isolation.go', '\tif err := unix.IoctlIfreq(fd, unix.SIOCSIFFLAGS, ifr); err != nil {', '\tif err := error(nil); err != nil {', ['review_p3_network']),
    'modules_not_sent': ('modules.go', '\t\terr := collectModulePacks(tw, gitDir, commit, old, "")', '\t\terr := collectModulePacks(tw, gitDir, commit, commit, "")', ['review_p1_submodules']),
    'modules_not_checked': ('modules.go', '\treturn p.checkModules(repo, commit, "")', '\treturn nil', ['review_p1_missing_submodule_commit']),
    'submodules_from_remote': ('overlay-land.sh', '        git checkout -q --detach "$tip"\n        modules . ""\n        PIPELINE_TIP', '        git checkout -q --detach "$tip"\n        git submodule update -q --init --recursive\n        PIPELINE_TIP',
                               ['review_p1_submodules']),
    'verify_keeps_old_submodules': ('overlay-land.sh', '            git checkout -q --detach "$candidate"\n            modules . ""\n', '            git checkout -q --detach "$candidate"\n', ['review_p1_submodules']),
    # Round 14.
    'worker_not_pid_init': ('main.go', 'Cloneflags:                 syscall.CLONE_NEWUSER | syscall.CLONE_NEWNS | syscall.CLONE_NEWPID,', 'Cloneflags:                 syscall.CLONE_NEWUSER | syscall.CLONE_NEWNS,',
                            ['review_s8_cancel_during_writes']),
    'request_proc_host': ('supervisor.go', '\tif err := unix.Mount("proc", "/proc", "proc", unix.MS_NOSUID|unix.MS_NODEV|unix.MS_NOEXEC, ""); err != nil {\n\t\treturn fmt.Errorf("request-supervisor: mount the request\'s /proc: %w", err)',
                          '\tif err := error(nil); err != nil {\n\t\treturn fmt.Errorf("request-supervisor: mount the request\'s /proc: %w", err)', ['daemon_project']),
    'projects_visible': ('isolation.go', '\tif c.Projects != "" {\n\t\tro = append(ro, c.Projects)\n\t}', '\t_ = c.Projects', ['build_isolation']),
    'own_repo_hidden': ('isolation.go', 'iso.Exposes = append(iso.Exposes, cover{Dir: os.Getenv("OVERLAY_LAND_REPO")}, cover{Dir: os.Getenv("OVERLAY_LAND_MODULES")},', 'iso.Exposes = append(iso.Exposes, cover{Dir: os.Getenv("OVERLAY_LAND_MODULES")},', ['review_s2_projects_hidden']),
    'modules_thin_against_old': ('modules.go', '\t\trevs := l.commit + "\\n"\n\t\tprevious := before[l.path]', '\t\trevs := l.commit + "\\n"\n\t\tprevious := before[l.path]\n\t\tif previous != "" {\n\t\t\trevs += "^" + previous + "\\n"\n\t\t}',
                                 ['review_s7_mirror_lacks_old']),
    'modules_unlocked': ('modules.go', '\tlock, err := modulesLock(p.cfg, p.name, unix.LOCK_EX)\n\tif err != nil {\n\t\tif modules != nil {', '\tlock, err := os.Open(os.DevNull)\n\tif err != nil {\n\t\tif modules != nil {',
                         ['review_s5_concurrent_mirror_fill']),
    'streams_read_under_lock': ('compose.go', '\tif modulesFD >= 0 {\n\t\tif modules, err = spool(cfg, modulesFD, "modules"); err != nil {\n\t\t\treturn err\n\t\t}\n\t}\n\tlock, err := upLock(cfg, spec.Project, "bringing up")\n\tif err != nil {\n\t\treturn err\n\t}\n\tdefer lock.Close()',
                                '\tlock, err := upLock(cfg, spec.Project, "bringing up")\n\tif err != nil {\n\t\treturn err\n\t}\n\tdefer lock.Close()\n\tif modulesFD >= 0 {\n\t\tif modules, err = spool(cfg, modulesFD, "modules"); err != nil {\n\t\t\treturn err\n\t\t}\n\t}',
                                ['review_s4_slow_modules_stream']),
    'claims_unchecked': ('compose.go', '\t\t\t\t} else if overlaps(dir, their) {', '\t\t\t\t} else if false && overlaps(dir, their) {', ['review_s1_path_claims']),
    'claims_unlocked': ('compose.go', '\tlock, err := lockFile(cfg, "projects.lock", unix.LOCK_EX, cfg.publicationWait(), "projects")', '\tlock, err := os.Open(os.DevNull)', ['review_s1_path_claims']),
    'pins_never_collected': ('gc.go', '\t\t\t\t\tif n, err := p.collectPins(); err != nil {', '\t\t\t\t\tif n, err := len(p.name)*0, error(nil); err != nil {', ['review_s6_pins_collected']),
    'pins_tip_dropped': ('modules.go', '\t\t\tif used[modPath][oid] || time.Since', '\t\t\tif _, _ = used, modPath; time.Since', ['review_s6_pins_collected']),
    # Round 15.
    'no_minimal_root': ('isolation.go', '\t\tiso.MinimalRoot = true\n', '', ['review_t1_minimal_root']),
    'mounts_not_bound': ('isolation.go', '\t\tfor _, dir := range filepath.SplitList(os.Getenv("OVERLAY_LAND_MOUNTS")) {\n\t\t\tiso.Exposes = append(iso.Exposes, cover{Dir: dir, Mount: true})', '\t\tfor _, dir := range filepath.SplitList(os.Getenv("OVERLAY_LAND_MOUNTS")) {\n\t\t\t_ = dir', ['review_t1_minimal_root']),
    'mounts_unchecked': ('compose.go', '\t\tif err := checkMountIdentity(fd, dir, forbidden); err != nil {\n\t\t\tproblems = append(problems, err.Error())', '\t\tif err := error(nil); err != nil {\n\t\t\tproblems = append(problems, err.Error())', ['review_u1_mount_identity']),
    'live_pins_ignored': ('modules.go', '\troots := p.liveCommits()\n', '\tvar roots []liveCommit\n', ['review_t2_live_pins']),
    # Round 16.
    'mount_symlinks_followed': ('isolation.go', '\t\tcase st.Mode&unix.S_IFMT != unix.S_IFDIR:', '\t\tcase false:', ['review_u1_mount_sources']),
    'allowed_mounts_ignored': ('project.go', 'if !slices.ContainsFunc(cfg.AllowedMounts, func(prefix string) bool { return dir == prefix || strings.HasPrefix(dir, prefix+"/") }) {', 'if false {', ['review_u1_mount_sources']),
    'live_marker_unlocked': ('modules.go', '\tlock, err := modulesLock(p.cfg, p.name, unix.LOCK_EX)\n\tif err != nil {\n\t\treturn nil, err\n\t}\n\tdefer lock.Close()\n\tif err := os.MkdirAll(p.liveModulesDir(), 0700); err != nil {',
                             '\tif err := os.MkdirAll(p.liveModulesDir(), 0700); err != nil {', ['review_u2_live_marker_race']),
    'operator_sees_claims': ('isolation.go', '\t\t\t\tif current == "" {\n\t\t\t\t\tro = append(ro, dirs...)', '\t\t\t\tif false {\n\t\t\t\t\tro = append(ro, dirs...)', ['review_u3_operator_run']),
    'operator_sees_control': ('isolation.go', '\tif absolute(c.Control) {\n\t\tro = append(ro, filepath.Dir(c.Control))', '\tif false {\n\t\tro = append(ro, filepath.Dir(c.Control))', ['review_u3_operator_run']),
    'hook_caches_unnamed': ('project.go', '\t\tenv = append(env, "PIPELINE_CACHE_"+strings.ToUpper(strings.ReplaceAll(name, "-", "_"))+"="+cache.Path)', '\t\t_, _ = name, cache', ['review_u4_hook_environment']),
    # Round 17.
    'allowed_prefix_unchecked': ('daemon.go', '\t\tif err := rootOnly(prefix); err != nil {', '\t\tif err := error(nil); err != nil {', ['review_v1_writable_mounts']),
    'mount_chain_unchecked': ('daemon.go', '\t\tif err := rootOnly(dir); err != nil {', '\t\tif err := error(nil); err != nil {', ['review_v1_writable_mounts', 'review_w1_foreign_owner']),
    # Round 19.
    'project_file_no_deadline': ('modules.go', 'n, err := unix.Poll(fds, int(idle/time.Millisecond))', 'n, err := unix.Poll(fds, -1)', ['review_x19_stalled_project_file']),  # with an unbounded wait s4's daemon cannot stop: x19 shows it in 8 s
    'project_file_uncapped': ('modules.go', '\t\tif total += int64(got); total > limit {', '\t\tif total += int64(got); false {', ['review_x19_stalled_project_file']),
    'client_flags_changed': ('modules.go', '\tbuf := make([]byte, 1<<20)\n\tvar total int64\n\tfor {\n\t\tfds :=', '\t_ = unix.SetNonblock(fd, true)\n\tbuf := make([]byte, 1<<20)\n\tvar total int64\n\tfor {\n\t\tfds :=', ['review_x20_client_flags']),
    # R7
    'compensation_after_prepare': ('publication.go', '\t\treturn fmt.Errorf("prepare build from %q (layer %q): %w", parent, physical, err)',
                                   '\t\tactive = ""\n\t\treturn fmt.Errorf("prepare build from %q (layer %q): %w", parent, physical, err)',
                                   ['review_r7_prepare_compensation']),
    'prepare_cancellable': ('publication.go', 'context.WithTimeout(context.WithoutCancel(ctx), cfg.lockTimeout())', 'context.WithTimeout(ctx, cfg.lockTimeout())',
                            ['review_s1_prepare_cancelled_early']),
    # Part V: project files.
    'project_file_unknown_keys': ('project.go', '\tdecoder.KnownFields(true)\n', '', ['compose_project_file']),
    'path_prefix_unchecked': ('project.go', 'return strings.HasPrefix(dir, prefix+"/") }) {', 'return true }) {', ['compose_project_file']),
    'hook_dotdot_allowed': ('project.go', ' || slices.Contains(strings.Split(hook.value, "/"), "..")', '', ['compose_project_file']),
    'worktree_without_layers': ('project.go', '\t\tif cfg.WorktreeLayers == "" {', '\t\tif false {', ['compose_project_file', 'worktree_project_file']),
    'path_overlap_allowed': ('project.go', '\tfor _, own := range pipelineDirs(cfg) {\n\t\tif overlapsDir(dir, own) {\n\t\t\tproblems = append(problems, fmt.Sprintf("%s %q overlaps', '\tfor _, own := range []string{} {\n\t\tif overlapsDir(dir, own) {\n\t\t\tproblems = append(problems, fmt.Sprintf("%s %q overlaps', ['compose_project_file']),
    'up_unlocked': ('compose.go', '\tlock, err := upLock(cfg, spec.Project, "bringing up")', '\tlock, err := os.Open(os.DevNull)', ['review_r4_seed_sandbox']),
    'no_reseed_on_change': ('compose.go', '\t\t\tepoch, fresh = epoch+1, true', '\t\t\tepoch, fresh = epoch, fresh', ['compose_project_file']),
    'down_train_stays_open': ('train.go', '\tif _, err := os.Stat(closed); err == nil {\n\t\treturn trainClosed(name)', '\tif _, err := os.Stat(closed); err == nil && false {\n\t\treturn trainClosed(name)', ['compose_project_file']),
    'purge_from_client': ('daemon.go', '\t"down":   {values: map[string]*regexp.Regexp{"project": projectName}, needs: []string{"project"}},',
                          '\t"down":   {bools: []string{"purge"}, values: map[string]*regexp.Regexp{"project": projectName}, needs: []string{"project"}},', ['compose_project_file']),
    'verify_args_dropped': ('overlay-land.sh', '"./$run" "$@"', '"./$run"', ['compose_land']),
    'land_prints_nothing': ('overlay-land.sh', '\ngit -C "$repo" rev-parse --verify "$ref"\n', '\ntrue\n', ['compose_land']),
    # Round 6: one project record, its locks, exec under down, build path, names.
    'publish_ignores_epoch': ('overlay-land.sh', '[[ $active == "$OVERLAY_LAND_EPOCH" ]] || {', '[[ -n x ]] || {', ['review_w1a_epoch_switch']),
    'activation_ignores_ref': ('compose.go', 'if fresh && spec.Landing != nil && now != current {', 'if false {', ['review_w1a_epoch_switch']),
    'seed_not_leased': ('compose.go', 'if lease, err = acquireLease(cfg, probe.prefix(epoch)+current, unix.LOCK_SH); err != nil {',
                        'if lease, err = os.Open(os.DevNull); err != nil {', ['review_w1c_seed_kept_until_active']),
    'down_without_up_lock': ('compose.go', 'func down(ctx context.Context, cfg *Config, name string, purge bool) error {\n\tlock, err := upLock(cfg, name, "going down")',
                             'func down(ctx context.Context, cfg *Config, name string, purge bool) error {\n\tlock, err := os.Open(os.DevNull)', ['review_w1d_down_during_up']),
    'exec_not_cancelled': ('project.go', '\t\t\tif down {\n\t\t\t\tclose(wentDown)', '\t\t\tif down && false {\n\t\t\t\tclose(wentDown)', ['review_w2_down_stops_exec']),
    'path_follows_symlinks': ('compose.go', 'Resolve: unix.RESOLVE_NO_SYMLINKS}', 'Resolve: 0}', ['review_w3_symlinked_path']),
    'reserved_prefixes_allowed': ('project.go', '\tfor _, prefix := range reservedPrefixes {', '\tfor _, prefix := range []string{} {', ['review_w4_reserved_names']),
    # Round 7: one lock order, maintenance -> project state.
    'publish_without_maintenance': ('overlay-land.sh', '            flock -s -w "$OVERLAY_LAND_LOCK_TIMEOUT" 7 || {', '            true || {', ['review_x1_sweep_roots_race']),
    'discard_remove_under_state_lock': ('overlay-land.sh', 'if git -C "$repo" merge-base --is-ancestor "$candidate" "$ref"; then echo yes; else [[ $? == 1 ]] && echo no; fi',
                                        'if git -C "$repo" merge-base --is-ancestor "$candidate" "$ref"; then echo yes; else [[ $? == 1 ]] && "$bs" remove -apply "${snap}$candidate" >&2 && echo removed; fi',
                                        ['review_x1_lock_order']),
    'activation_without_maintenance': ('compose.go', '\t\tmaint, err := lockFile(cfg, filepath.Base(cfg.maintLock()), unix.LOCK_SH, cfg.publicationWait(), "maintenance")\n', '\t\tmaint, err := os.Open(os.DevNull)\n', ['review_x2_sweep_vs_epoch_activation']),
    'publish_ignores_down': ('overlay-land.sh', '[[ $(sed -n \'s/^down=//p\' <<<"$record") == false ]] || {', '[[ -n x ]] || {', ['review_x4_publish_after_down']),
    # Round 8.
    # Re-added by the integration (MUTANTS is the union of the slices):
    # slice-harmless dropped it as guarding nothing once down drains.
    'backoff_not_interruptible': ('train.go', '\t\t\t\tif err := l.pause(backoff); err != nil {\n\t\t\t\t\treturn err\n\t\t\t\t}', '\t\t\t\ttime.Sleep(backoff)', ['review_r12_4_backoff_interruptible']),
    'noop_up_takes_locks': ('compose.go', '\tif oldErr == nil && old.state.File == string(data) && old.state.Hooks == hooks && !fresh && epoch == old.state.Epoch {', '\tif false {',
                            ['review_y1_up_behind_maintenance']),
    'activation_short_wait': ('compose.go', 'unix.LOCK_SH, cfg.publicationWait(), "maintenance")', 'unix.LOCK_SH, cfg.lockTimeout(), "maintenance")',
                              ['review_y1_up_behind_maintenance']),
    'sweep_unbounded': ('gc.go', '\tbound := time.Duration(cfg.SweepTimeoutSeconds) * time.Second\n', '\tbound := time.Hour\n', ['review_y3_sweep_bound']),
    'build_keeps_workdir_locked': ('publication.go', '\trestoreWorkdirs(mounts)\n\tkillPoint("vfolder-ran")\n', '\tkillPoint("vfolder-ran")\n', ['review_z1_commit_paths_workdirs']),
    # Round 9.
    'sweep_prints_under_lock': ('main.go', 'func(name string) { names = append(names, name) })', 'func(name string) { fmt.Println(name) })', ['review_z2_sweep_unread_output']),
    'generation_git_unbounded': ('project.go', 'out, err := sessionCommandContext(ctx, "git", "-C", p.repo, "rev-list"', 'out, err := sessionCommandContext(context.Background(), "git", "-C", p.repo, "rev-list"',
                                 ['review_z2_sweep_hung_git']),
    'bounded_sweep_no_stamp': ('gc.go', '\t\t\t\t_ = writeReserved(cfg, filepath.Join(cfg.State, "maintenance.stamp"), []byte(fmt.Sprintln(os.Getpid())))\n', '',
                               ['review_z3_bounded_sweep_stamp']),
    # Round 10.
    'stderr_synchronous': ('ops.go', '\tstderr := slog.NewTextHandler(clientStderr, nil)', '\tstderr := slog.NewTextHandler(os.Stderr, nil)', ['review_z5_sweep_unread_stderr']),
    'stderr_queue_blocks': ('ops.go', '\tcase w.queue <- seg:\n\tdefault:\n\t\tw.dropped.Add(1)\n\t}', '\tcase w.queue <- seg:\n\t}', ['review_z5_sweep_unread_stderr']),
    # R9: release verification.
    'no_release_verify': ('install.sh', 'if [[ -n $activate ]]; then\n    verify\n', 'if [[ -n $activate ]]; then\n', ['review_r9_release_manifest']),
    # R10
    'no_quarantine': ('project.go', '\tindex.Env = append(os.Environ(), "GIT_OBJECT_DIRECTORY="+quarantine, "GIT_ALTERNATE_OBJECT_DIRECTORIES="+store)\n', '',
                      ['review_r10_pack_cleanup']),
    # Round one.
    'no_thin_pack': ('project.go', '\tif objectsFD >= 0 {', '\tif false {', ['daemon_project']),
    # Worktree mode (worktree.py), each rule against its scenario.
    'wt_no_worktree_lock': ('worktree.py', "'--detach', '--lock', '--reason', LOCK_REASON, wt, base)\n            kill_at('create-registered')", "'--detach', wt, base)\n            kill_at('create-registered')", ['worktree_lifecycle', 'review3_prune_race']),
    'wt_remove_ignores_dirty': ('worktree.py', "            if dirty:\n                raise WtError(f'{wt} has uncommitted changes", "            if False:\n                raise WtError(f'{wt} has uncommitted changes", ['worktree_lifecycle']),
    'wt_remove_ignores_unlanded': ('worktree.py', "            work = self.unfinished_work(wt)\n            if work:\n                raise WtError(f'{wt} holds unsaved work", "            work = ''\n            if work:\n                raise WtError(f'{wt} holds unsaved work", ['worktree_lifecycle']),
    'wt_remove_ignores_holders': ('worktree.py', '            held = self.in_use(wt, upper, dev, grace=1.0)\n            if held:', '            held = self.in_use(wt, upper, dev, grace=1.0)\n            if False:', ['worktree_lifecycle', 'holders_cross_ns']),
    'wt_no_lazy_detach': ('worktree.py', '        p = self.unmount_retrying(wt)\n        if p.returncode:\n            if pidfd is not None:', "        p = subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True, text=True)\n        if p.returncode:\n            if pidfd is not None:", ['holders_cross_ns', 'worktree_lifecycle']),
    # wt_recover_ignores_orphan REMOVED: its mutation (return 'restored' before the
    # no-registration raise in Client.recover) is dead code -- the raise is unreachable
    # after a return, so the mutant is behaviour-identical to the clean tree and no
    # scenario can hold it. The guarded behaviour (recover of an orphan with no engine
    # state refuses with the remove --discard advice) is now asserted by
    # worktree_lifecycle; a live mutant of that branch would be removing the raise
    # itself, e.g. new text "            pass  # no raise" replacing the WtError block.
    'wt_selftest_subdir_only': ('worktree.py', "for d in (os.path.join(root, 'm/d'), os.path.join(root, 'm')):", "for d in (os.path.join(root, 'm/d'),):", ['worktree_lifecycle']),
    'wt_no_squash': ('worktree.py', "    if squash:\n", "    if False:\n", ['worktree_squash_foreign_lower']),
    'wt_gc_ignores_registry': ('worktree.py', "                keep = {e['chain'] for e in inuse.values() if e.get('chain')}", "                keep = set()", ['worktree_gc_and_compaction']),
    'wt_no_compaction_by_size': ('worktree.py', "        return base['bytes'] > 0 and deltas > MAX_DELTA_FRACTION * base['bytes']", "        return False", ['worktree_gc_and_compaction']),
    'wt_no_depth_limit': ('worktree.py', "        if len(layers) >= MAX_DEPTH:\n            return True\n", "", ['worktree_gc_and_compaction']),
    'wt_no_recheck_on_handout': ('worktree.py', '            self.verify_view(self.lowers(found[1]), oid, content_paths=[], recorded=self.top_gitlinks(found[1]))\n', '', ['worktree_gc_and_compaction']),
    'wt_no_layer_verify': ('worktree.py', "        files = self.verify_view([tmp]", "        files = 0 and self.verify_view([tmp]", ['worktree_chain_depth']),
    'wt_no_opaque': ('worktree.py', '            touch(p, OPAQUE)\n', '', ['worktree_chain_depth']),
    'wt_verifier_merges_through_files': ('worktree.py', "                    else:\n                        seen[n][3] = True  # a non-directory below ends the merge", "                    else:\n                        pass", ['worktree_chain_depth']),
    'wt_import_no_manifest_check': ('worktree.py', "        if diff:\n            raise WtError(f'new view differs from", "        if False:\n            raise WtError(f'new view differs from", ['worktree_import']),
    'wt_import_ignores_holders': ('worktree.py', '            held = self.in_use(wt)\n            if held:\n                raise Refusal(f\'{wt} is in use by {", ".join(held)}; stop it first\')\n            if not self.registration(wt)[1]:\n                self.lock_worktree(wt)\n            self.phase(j, \'detaching\')', "            held = self.in_use(wt)\n            if not self.registration(wt)[1]:\n                self.lock_worktree(wt)\n            self.phase(j, 'detaching')", ['worktree_import', 'holders_cross_ns']),
    'wt_import_no_restore': ('worktree.py', "            if self.mount_state(wt) == 'absent':\n                self.clear_mountpoint(j, wt)\n                self.mount_legacy(j, wt)", '            pass', ['worktree_import']),
    'wt_import_no_lock_before_swap': ('worktree.py', "            if not self.registration(wt)[1]:\n                self.lock_worktree(wt)\n            self.phase(j, 'detaching')", "            self.phase(j, 'detaching')", ['worktree_import']),
    # wt_import_no_wait_old_daemon REMOVED: the mutation (detach_and_wait -> lazy
    # fusermount3 -u -z) is equivalent for every reachable setup. detach_and_wait's
    # pidfd wait only matters when the old daemon outlives the unmount, which needs a
    # PRIVATE copy of the mount in another namespace; but a private copy whose process
    # USES the worktree is caught by the in_use check before the detach, and an idle
    # private/bind copy is torn down with the unmount (verified: worktree_import's new
    # bind-copy block passes under the mutant). What would have to change in the engine
    # for it to matter: a private mount copy that survives the unmount of its peer
    # without any process using it (then a new mount at the same path would be torn
    # down by the old daemon when it exits).
    'wt_section_unchecked': ('project.go', "\t\tif strings.Count(w.Name, \"{name}\") != 1 ||", "\t\tif false && strings.Count(w.Name, \"{name}\") != 1 ||", ['worktree_project_file']),
    'wt_client_gc_apply': ('daemon.go', 'bools: []string{"legacy-name"}, check: checkWtchainRequest', 'bools: []string{"legacy-name", "apply"}, check: checkWtchainRequest', ['worktree_project_file']),
    'wt_no_extend_after_land': ('daemon.go', '\t\tgo extendWorktreeChain(ctx, cfg, self, flagValue(req.Argv[1:], "project"))\n', '', ['worktree_extend_after_land']),
    # Worktree review round 2.
    'r2_no_freeze_compare': ('worktree.py', "restaged = self.fingerprint(old_upper) != fp0 or strip_content(ref) != view0", "restaged = False", ['review2_write_after_verify']),
    'r2_rollback_ignores_live_daemon': ('worktree.py', "            if alive and self.mount_state(wt) != 'mounted':", "            if False:", ['review2_detach_timeout']),
    'r2_no_journal_recovery': ('worktree.py', "        done = self.recover_import(name)\n", "        done = None\n", ['review2_sigkill_phases']),
    'r2_recover_no_roll_forward': ('worktree.py', "            if was == 'mounted':\n                self.expose(j)", '            if False:\n                self.expose(j)', ['review2_sigkill_phases']),
    'r2_no_name_lock': ('worktree.py', "                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)\n            except BlockingIOError:\n                os.close(fd)\n                if time.monotonic() >= deadline:\n                    raise Refusal(f'another operation on worktree {name} is running", "                pass\n            except BlockingIOError:\n                os.close(fd)\n                if time.monotonic() >= deadline:\n                    raise Refusal(f'another operation on worktree {name} is running", ['review2_concurrent_imports']),
    # r2_no_xattr_pin REMOVED by integrate-g8: NOT SHOWN on the merged tree and on slice-mutants2 ba0c42d itself
    # (review2_fifo_xattr_mtime_links passes with `pinned = False`; logs nc-g3r-/nc-g3x-/nc-m2-r2_no_xattr_pin.log in
    # slices/integrate-g8/logs); the scenario's upper assertions (ba0c42d) stay.
    'r2_no_mtime_apply': ('worktree.py', "                os.utime(os.path.join(dest, m.name), ns=(int(ns), int(ns)), follow_symlinks=False)", "                pass", ['review2_fifo_xattr_mtime_links']),
    'r2_no_hardlink_pin': ('worktree.py', "            if len(names) > 1:\n                for p in names:\n                    view[p][4] = True", "            pass", ['review2_fifo_xattr_mtime_links']),
    'r2_fifo_hashed': ('worktree.py', "                if stat.S_ISFIFO(st.st_mode):\n                    view[p] = ['p', st.st_mode & 0o7777, None, 0, True, None]\n                    continue\n", '', ['review2_fifo_xattr_mtime_links']),
    'r2_unimport_after_confirm': ('worktree.py', "            if j.get('confirmed'):", "            if False:", ['review2_unimport']),
    'r2_planner_off_line': ('worktree.py', "                fork = self.line_ancestor(line, pos, head, env)", "                fork = self.git('merge-base', head, tip, env=env).strip()\n                pos.setdefault(fork, len(line)); line.append(fork)", ['review2_base_on_line_and_capacity']),
    'r2_no_capacity_check': ('worktree.py', "        if capacity['shortfall_bytes'] > 0:", "        if False:", ['review2_base_on_line_and_capacity']),
    'r2_no_layer_admission': ('worktree.py', "        if free - need < self.min_free:", "        if False:", ['review2_layer_admission']),
    'r2_no_path_check': ('worktree.py', "        if c in ('', '.', '..') or c.lower() == '.git' or c.startswith('.wh.') or '\\0' in c:", "        if False:", ['review2_tree_path_escape']),
    'r2_no_strict_pack': ('project.go', '"index-pack", "--stdin", "--fix-thin", "--strict")', '"index-pack", "--stdin", "--fix-thin")', ['review2_tree_path_escape']),
    'r2_uppers_unchecked': ('worktree.py', "            if not stat.S_ISDIR(st.st_mode) or st.st_uid != os.getuid() or st.st_mode & 0o077:", "            if False:", ['review2_uppers_owner']),
    'r2_default_fuse_threads': ('worktree.py', "                 f'{upper_dir}/fuse.log', squash=True, threads=FUSE_THREADS, protect=['.git'],\n                 trash=f'{upper_dir}/trash', trash_max=int(self.info.get('trash_max_bytes') or 1 << 30),\n                 lockfile=self.lockfile_for(upper_dir), git_refs=self.git_refs(),\n                 max_upper=self.upper_cap(upper_dir))", "                 f'{upper_dir}/fuse.log', squash=True, protect=['.git'],\n                 trash=f'{upper_dir}/trash', trash_max=int(self.info.get('trash_max_bytes') or 1 << 30),\n                 lockfile=self.lockfile_for(upper_dir), git_refs=self.git_refs(),\n                 max_upper=self.upper_cap(upper_dir))", ['review2_threads_gitlinks_audit']),
    'r2_no_gitlink_check': ('worktree.py', "            if recorded != want_links:", "            if False:", ['review2_threads_gitlinks_audit']),
    'r2_no_audit': ('worktree.py', "        audit_dropped_before, and `worktree status` shows it.\"\"\"\n", "        audit_dropped_before, and `worktree status` shows it.\"\"\"\n        return\n", ['review2_threads_gitlinks_audit']),
    'r2_recover_no_state_check': ('worktree.py', "        if problems:\n            raise WtError(f'{wt} remounted", "        if False:\n            raise WtError(f'{wt} remounted", ['review2_remount_recover']),
    'r2_no_quota_on_handout': ('worktree.py', "            self.check_quota()\n            return found", "            return found", ['review2_quota_on_handout']),
    'r2_ensure_register_split': ('worktree.py', "            if args.name:\n                self.register(args.name, oid, cid, uppers=args.uppers)\n                self.lockfile(args.name)\n        finally:\n            os.close(fd)\n", "        finally:\n            os.close(fd)\n        if args.name:\n            import time as _t; _t.sleep(2)\n            fd = self.lock()\n            self.register(args.name, oid, cid, uppers=args.uppers)\n                self.lockfile(args.name)\n            os.close(fd)\n", ['review2_concurrency']),
    'r2_create_via_fetch_head': ('worktree.py', "        tip = self.svc('info')[0]['published']\n", "        tip = 'FETCH_HEAD'\n", ['review2_concurrency']),
    # Worktree review round 3.
    'r3_mounted_not_journaled_first': ('worktree.py', "            # (5) From here the import only goes forward.\n            self.phase(j, 'mounted')\n", "", ['review3_writes_after_exposure']),
    'r3_unimport_no_frozen_compare': ('worktree.py', "        changed = self.new_upper_changed(j)\n", "        changed = []\n", ['review3_unimport_keeps_new_work']),
    'r3_unimport_recovered_as_import': ('worktree.py', "            if was.startswith('unimport'):\n                return self.recover_unimport(j)\n", "", ['review3_legacy_gc_and_unimport']),
    'r3_no_kept_lower': ('worktree.py', "        j['old_lower_kept'] = self.keep_old_lower(j)\n", "        j['old_lower_kept'] = None\n", ['review3_legacy_gc_and_unimport']),
    'r3_no_stray_move': ('worktree.py', "        stray = os.listdir(wt)\n        if not stray:", "        stray = []\n        if not stray:", ['review3_write_while_unmounted']),
    'r3_no_mtime_pin': ('worktree.py', "                if same and not v[4] and mtimes[p] < v[5]:", "                if False:", ['review3_mtime_make']),
    'r3_layer_stamp_fixed': ('worktree.py', "            t = int(tokens[0]) * 10**9\n", "            t = 946684800 * 10**9\n", ['review3_mtime_make']),
    'r3_no_reverse_delta': ('worktree.py', "            cands += sorted((pos[oid] - pos[d], d) for d in chained if d in pos and pos[d] < pos[oid])\n", "", ['review3_mtime_make']),
    'r3_confirm_unverified': ('worktree.py', "            problems = self.verify_import(j)\n", "            problems = []\n", ['review3_confirm_all']),
    'r3_no_periodic_maintenance': ('daemon.go', "\tstartWorktreeMaintenance(ctx, cfg, self)\n", "", ['review3_maintenance_retry']),
    # Worktree review round 4.
    'r4_maintenance_not_coalesced': ('worktree.go', "\tif m.running[name] {", "\tif false {", ['review4_maintenance_bounded']),
    'r4_chain_lock_untimed': ('worktree.py', "self.lock_timeout\n        while True:\n            try:\n                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)\n", "self.lock_timeout\n        while True:\n            try:\n                fcntl.flock(fd, fcntl.LOCK_EX)\n", ['review4_maintenance_bounded']),
    'r4_incomplete_lower_used': ('worktree.py', "        elif have_kept and (not os.path.exists(lower + '.complete') or", "        elif False and (not os.path.exists(lower + '.complete') or", ['review4_partial_old_lower']),
    'r4_root_allowed': ('worktree.py', "        if os.geteuid() == 0 and not getattr(args, 'allow_root', False):", "        if False:", ['review4_root_and_reclaim']),
    'r4_reclaim_unconfirmed': ('worktree.py', "            if j is None or j['phase'] != 'committed' or not j.get('confirmed'):\n                raise WtError(f'{name}: the import is not confirmed", "            if j is None or j['phase'] != 'committed':\n                raise WtError(f'{name}: the import is not confirmed", ['review4_root_and_reclaim']),
    'r4_plan_committed_only': ('worktree.py', "        uppers = 2 * sum(p['est_committed_bytes'] + p['old_upper_bytes'] for p in out.values())", "        uppers = 2 * sum(p['est_committed_bytes'] for p in out.values())", ['review4_plan_prices_uncommitted']),
    'r4_periodic_serial': ('worktree.go', "\t\t\t\tgo extendWorktreeChain(ctx, cfg, self, name)", "\t\t\t\textendWorktreeChain(ctx, cfg, self, name)", ['review4_maintenance_bounded']),
    # Worktree review round 5.
    'r5_step_unsupervised': ('worktree.go', '[]string{"request-supervisor", strconv.Itoa(cfg.CleanupTimeoutSeconds), "0",\n\t\tself, "wtchain",', '[]string{"wtchain",', ['review5_maintenance_tree_killed']),
    'r5_step_no_pdeathsig': ('worktree.go', "\tcmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGTERM, Setsid: true}\n\truntime.LockOSThread()", "\tcmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}\n\truntime.LockOSThread()", ['review5_maintenance_tree_killed']),
    'r5_reclaim_all_unconfirmed': ('worktree.py', "                if args.all and (j.get('reclaimed') or j.get('phase') != 'committed' or not j.get('confirmed')):", "                if args.all and (j.get('reclaimed') or j.get('phase') in ('rolled-back', 'unimported')):", ['review5_reclaim_all_skips_unconfirmed']),
    # Release review round 1.
    'rel1_layers_not_pipeline_dir': ('project.go', 'cfg.Projects, cfg.WorktreeLayers, filepath.Dir(cfg.Socket), filepath.Dir(cfg.LogFile), filepath.Dir(cfg.Control)}', 'cfg.Projects, filepath.Dir(cfg.Socket), filepath.Dir(cfg.LogFile), filepath.Dir(cfg.Control)}', ['release1_landing_in_layers']),
    'rel1_worktree_not_claimed': ('compose.go', '\tif myWorktree != "" {\n\t\tmine = append(mine, myWorktree)\n\t}\n', '', ['release1_worktree_claims']),
    'rel1_layers_setgid_unchecked': ('worktree.py', "            if not os.stat(parent).st_mode & stat.S_ISGID:", "            if False:", ['release1_layers_setgid']),
    # Release review round 2.
    'rel2_worktree_roots_same_root_only': ('compose.go', '\t\t\t\t\tcase worktreeConflicts(root, tpattern, troot) || worktreeConflicts(troot, pattern, root):', '\t\t\t\t\tcase false:', ['release1_worktree_claims']),
    # Owner decision A: name resolution in network: true builds.
    'rel2_no_resolve_bind': ('isolation.go', '\tif iso.Network {\n\t\ttarget, _ := os.Readlink("/etc/resolv.conf")', '\tif false {\n\t\ttarget, _ := os.Readlink("/etc/resolv.conf")', ['release2_network_dns']),
    'rel2_client_streams_unprepared': ('project.go', '\tmodules, err := prepared(stream, waitModules, "modules")\n\tif err != nil {\n\t\tobjects.Close()\n\t\treturn nil, nil, err\n\t}\n\treturn objects, modules, nil', '\t_ = waitModules\n\treturn objects, stream, nil', ['release2_slow_client_preparation']),
    'rel2_spool_wait_before_close': ('project.go', '\tstream.Close()\n\twaitErr := wait()', '\twaitErr := wait()\n\tstream.Close()', ['release2_client_spool_enospc']),
    # exec -commit: unpublished candidates.
    'xc_objects_into_canonical': ('project.go', '\tif err := receiveObjects(repo, objects); err != nil {', '\tif err := receiveObjects(p.repo, objects); err != nil {', ['exec_commit_candidate']),
    'xc_private_repo_kept': ('project.go', '\tdefer func() {\n\t\tos.RemoveAll(dir)\n', '\tdefer func() {\n', ['exec_commit_candidate']),
    'xc_no_sweep': ('project.go', '\tsweepExecDirs(cfg)\n\t// The lease first', '\t// The lease first', ['exec_commit_candidate']),
    'xc_builds_tip': ('overlay-land.sh', '        tip=$commit\n', '        tip=$(git -C "$repo" rev-parse --verify "$ref")\n', ['exec_commit_candidate']),
    'xc_bypasses_exec_lock': ('project.go', '\treturn p.exec(ctx, append(append(args, "--commit", commit, "--"), command...))', '\treturn p.adapter(ctx, append(append(args, "--commit", commit, "--"), command...)...)', ['exec_commit_down_cancels']),
    'xc_schema_unpaired': ('daemon.go', '\t\trequires: map[string][]string{"commit": {"objects-fd"}, "objects-fd": {"commit"}, "modules-fd": {"objects-fd"}},\n\t\tfdFlags:  []string{"objects-fd", "modules-fd"}},', '\t},', ['exec_commit_refusals']),
    'xc_schema_any_commit': ('daemon.go', '"project": projectName, "commit": oidPattern,', '"project": projectName, "commit": regexp.MustCompile(`.`),', ['exec_commit_refusals']),
    'xc_no_generation_falls_back': ('overlay-land.sh', '            say "no snapshot ${snap}<oid> for any of the 256 first-parent ancestors of $commit; rebase it onto the published line (or run up to seed the project)"\n            exit 1', '            gen=$(git -C "$repo" rev-parse --verify "$ref")', ['exec_commit_refusals']),
    'xc_no_module_import': ('project.go', '\t\tif err := private.receiveModules(modules); err != nil {', '\t\tif err := error(nil); modules.Close() != nil && err != nil {', ['exec_commit_submodules']),
    'xc_live_marker_without_repo': ('project.go', '\tlive, err := p.holdModulesIn(commit, repo)', '\tlive, err := p.holdModulesIn(commit, "")', ['exec_commit_submodules']),
    'xc_exit_status_flattened': ('project.go', '\tif code == 0 && terr != nil {\n\t\treturn fmt.Errorf("client: extract results into %s: %w", out, terr)\n\t}\n\treturn statusError(code)', '\tif code == 0 && terr != nil {\n\t\treturn fmt.Errorf("client: extract results into %s: %w", out, terr)\n\t}\n\treturn statusError(min(code, 1))', ['exec_commit_candidate']),
    'xc_private_repo_exposed': ('isolation.go', '\t\tfor _, dir := range filepath.SplitList(os.Getenv("OVERLAY_LAND_CACHES")) {', '\t\tif d := os.Getenv("OVERLAY_LAND_EXEC_REPO"); d != "" {\n\t\t\tiso.Exposes = append(iso.Exposes, cover{Dir: d, Writable: true})\n\t\t}\n\t\tfor _, dir := range filepath.SplitList(os.Getenv("OVERLAY_LAND_CACHES")) {', ['exec_commit_candidate']),
    'request_ns_private': ('supervisor.go', 'unix.MS_REC|unix.MS_SLAVE, ""); err != nil {', 'unix.MS_REC|unix.MS_PRIVATE, ""); err != nil {', ['request_releases_host_unmounts']),
    # exec -commit review round 1 (E2-E5, L1).
    'e3_exec_dir_shared': ('project.go', 'func execDir(cfg *Config) string { return filepath.Join(cfg.State, "exec") }', 'func execDir(cfg *Config) string { return filepath.Join(cfg.Projects, "exec") }', ['exec_commit_private']),
    'e3_exec_dir_exposed_to_all': ('isolation.go', '\t\tif dir := os.Getenv("OVERLAY_LAND_EXEC_DIR"); dir != "" {\n\t\t\tiso.Exposes = append(iso.Exposes, cover{Dir: dir, Single: true})\n\t\t}', '\t\tiso.Exposes = append(iso.Exposes, cover{Dir: filepath.Join(c.State, "exec")})', ['exec_commit_private']),
    'e2_no_start_sweep': ('daemon.go', '\tsweepExecDirs(cfg)\n\trecoveryPass(ctx, cfg)\n\tagentChannelsPtr.Load().sync()\n\tgo func() {', '\trecoveryPass(ctx, cfg)\n\tagentChannelsPtr.Load().sync()\n\tgo func() {', ['exec_commit_private']),
    'e4_shared_mirrors': ('project.go', '\tprivate.modulesOverride = filepath.Join(dir, "modules")\n', '', ['exec_commit_submodules_private']),
    'e5_cache_recursive': ('isolation.go', '\t\t\tiso.Exposes = append(iso.Exposes, cover{Dir: dir, Writable: shared, Single: true, Private: !shared})', '\t\t\tiso.Exposes = append(iso.Exposes, cover{Dir: dir, Writable: shared, Private: !shared})', ['exec_commit_cache_mounts']),
    'e5_no_cover': ('isolation.go', '\t\t\t\terr = coverSubmounts(target)\n', '', ['exec_commit_cache_mounts']),
    'l1_gc_allowed': ('overlay-land.sh', 'export GIT_CONFIG_COUNT=2 GIT_CONFIG_KEY_0=gc.auto GIT_CONFIG_VALUE_0=0 GIT_CONFIG_KEY_1=maintenance.auto GIT_CONFIG_VALUE_1=false\n', '', ['snapshot_git_borrows_and_never_gcs']),
    'l1_seed_not_borrowing': ('overlay-land.sh', '        grep -qxF "$OVERLAY_LAND_REPO/objects" "$alt" 2>/dev/null || echo "$OVERLAY_LAND_REPO/objects" >> "$alt"\n        git fetch -q', '        git fetch -q', ['snapshot_git_borrows_and_never_gcs']),
    'xs_private_walk_strict': ('modules.go', '\t\t\t\tif private {\n\t\t\t\t\tif _, err := gitIn(mirror, "cat-file", "-e", l.commit+"^{commit}"); err != nil {\n\t\t\t\t\t\tcontinue\n\t\t\t\t\t}\n\t\t\t\t}\n', '', ['exec_commit_submodules']),
    'xs_no_submodule_remote_reset': ('overlay-land.sh', '                [ ! -e "$dir/$path/.git" ] || git -C "$dir/$path" remote set-url origin "${OVERLAY_LAND_EXEC_MODULES:-$OVERLAY_LAND_MODULES}/$prefix$path.git"\n', '', ['exec_commit_submodules_private']),
    'xs_fetch_recurses': ('overlay-land.sh', '            git fetch -q --no-tags --no-recurse-submodules "$repo" "$tip"\n', '            git fetch -q --no-tags "$repo" "$tip"\n', ['exec_commit_submodules_private']),
    'e1_worker_stays_in_host_tree': ('main.go', '\treturn leaveOldNamespace(gated.Process.Pid, int(gateW.Fd()))', '\t_, _ = gateW.Write([]byte{1})\n\treturn gated.Wait()', ['build_releases_host_unmounts']),
    'cancel_logged_as_failure': ('main.go', '\t\t\tif ctx.Err() != nil {\n\t\t\t\t// Stopped on purpose', '\t\t\tif false {\n\t\t\t\t// Stopped on purpose', ['speculative_train']),
    # Rejected candidates keep their verify output.
    'vl_not_captured': ('train.go', '\tcmd.Stderr = io.MultiWriter(cmd.Stderr, l.verifyOutput)\n', '', ['verify_log_kept_for_rejection']),
    'vl_not_kept': ('train.go', '\t\t\tkept, kerr := l.keepRejection(base, candidate, verdict)', '\t\t\tkept, kerr := "", error(nil)', ['verify_log_kept_for_rejection']),
    'vl_unbounded': ('train.go', '\tif over := int64(len(b.data)) - b.max; over > 0 {', '\tif over := int64(len(b.data)) - b.max; false && over > 0 {', ['verify_log_kept_for_rejection']),
    'vl_no_rotation': ('train.go', '\tfor len(logs) > l.cfg.verifyLogKeep() {', '\tfor false && len(logs) > l.cfg.verifyLogKeep() {', ['verify_log_kept_for_rejection']),
    # vl_world_readable (removed, slice-mutants4): the kept verify log is not world-readable. Guarded twice: the 0640
    # keepRejection passes to WriteFile (train.go) and the umask 0027 the daemon sets itself (main.go serviceUmask,
    # inherited by every request process). Removing either one leaves the log 0640 (measured: 0644 literal under the
    # daemon's 0027; no umask call with the daemon at 0022 and the 0640 literal); a single-edit mutant cannot show it.
    # A control needs both edits in one mutant (the runner takes one file and one edit per mutant).
    'e1_leftovers_survive_build': ('main.go', '\t\t\t_ = unix.Kill(-1, unix.SIGKILL)\n', '', ['build_ends_with_its_command']),
    'e1_nsenter_unchecked': ('main.go', '\tif _, err := os.Stat(nsenterPath()); err != nil {', '\tif _, err := os.Stat(nsenterPath()); false && err != nil {', ['build_needs_nsenter']),
    'vl_trim_every_write': ('train.go', '\tif over := int64(len(b.data)) - b.max; over >= b.max {', '\tif over := int64(len(b.data)) - b.max; over > 0 {', ['go:TestTailBuffer']),
    'xr_resolver_any_target': ('isolation.go', '\t_ = target\n\treturn []string{"/run/systemd/resolve"}', '\tdirs := []string{"/run/systemd/resolve"}\n\tif d := filepath.Dir(target); strings.HasPrefix(d+"/", "/run/systemd/") && d != dirs[0] {\n\t\tdirs = append(dirs, d)\n\t}\n\treturn dirs', ['go:TestResolverDirs']),
    'space_s3_no_admission': ('worktree.py', '        if free < need:\n            raise Refusal(f\'{self.info["root"]} has {free} bytes free', '        if False:\n            raise Refusal(f\'{self.info["root"]} has {free} bytes free', ['space_create_admission']),
    'space_s2_dead_kept': ('worktree.py', "        elif rec['mount'] in ('stale', 'absent') and rec['registered']:\n            action = 'remount'", "        elif False:\n            action = 'remount'", ['space_reaper']),
    'space_s2_idle_with_work_reaped': ('worktree.py', "                rec['idle'] = f'idle-with-work: {work}' if work else 'idle: reapable'", "                rec['idle'] = 'idle: reapable'", ['space_reaper']),
    'space_s2_held_reaped': ('worktree.py', "            action = 'remove-idle' if not held else None", "            action = 'remove-idle'", ['space_reaper']),
    'engine_names_a_project': ('main.go', 'package main', 'package main\n\n// tuned for openhrs', ['engine_has_no_project_identifiers']),
    'space_s1_links_compared': ('worktree.py', "            if a[:6] != b[:6] or (p in upper_served and a[7] != b[7]):", "            if a[:6] != b[:6] or a[7] != b[7]:", ['worktree_import', 'review2_unimport']),
    'space_s1_copies': ('worktree.py', "                    os.link(self.object_path(m, o, t), name, dst_dir_fd=d, follow_symlinks=False)", "                    shutil.copy2(self.object_path(m, o, t), f'/proc/self/fd/{d}/{name}')", ['space_blob_store']),
    'space_s1_objects_kept': ('worktree.py', "                    if os.lstat(full).st_nlink == 1:", "                    if False:", ['space_blob_store']),
    'space_s1_dedup_noop': ('worktree.py', "                    os.rename(staged, full)\n", "                    os.remove(staged)\n", ['space_blob_store']),
    'space_s4_no_identity_check': ('worktree.py', "        if differ:\n            self.svc('release', name=name)", "        if False:\n            self.svc('release', name=name)", ['space_rechain']),
    'space_s4_no_switch': ('worktree.py', "        write_json(journal, rec)\n        self.svc('switch', name=name)\n", "        write_json(journal, rec)\n", ['space_rechain']),
    'r2_mount_unprotected': ('worktree.py', "                 f'{upper_dir}/fuse.log', squash=True, threads=FUSE_THREADS, protect=['.git'],\n                 trash=f'{upper_dir}/trash', trash_max=int(self.info.get('trash_max_bytes') or 1 << 30),\n                 lockfile=self.lockfile_for(upper_dir), git_refs=self.git_refs(),\n                 max_upper=self.upper_cap(upper_dir))", "                 f'{upper_dir}/fuse.log', squash=True, threads=FUSE_THREADS,\n                 trash=f'{upper_dir}/trash', trash_max=int(self.info.get('trash_max_bytes') or 1 << 30),\n                 lockfile=self.lockfile_for(upper_dir), git_refs=self.git_refs(),\n                 max_upper=self.upper_cap(upper_dir))", ['r1_r2_mount_cannot_harm', 'a0_incident_rm_rf']),
    'r3_damaged_discarded': ('worktree.py', "            action = 'unregister-empty' if not work else None", "            action = 'unregister-empty'", ['space_reaper']),
    'r3_branch_is_durable': ('worktree.py', "        for ref in [self.info['ref']] + list(self.info.get('durable_refs') or []):", "        if self.git('branch', '-a', '--contains', head, check=False).strip():\n            return ''\n        for ref in [self.info['ref']] + list(self.info.get('durable_refs') or []):", ['space_reaper']),
    'r3_stash_ignored': ('worktree.py', "                return 'a stash'", "                pass", ['space_reaper']),
    'r3_not_rechecked_at_deletion': ('worktree.py', "            if not work and kind in ('idle', 'manual'):\n                # Committed files live in the upper too: only git decides.\n                work = self.frozen_unfinished_work(name, aside, m['lowers'])", "            if False:\n                work = ''", ['space_reaper']),
    'm2_not_frozen': ('worktree.py', "        os.rename(upper_dir, aside)\n        if os.environ.get('WT_TEST_KILL_AT') == 'reaping-frozen':", "        aside = upper_dir\n        if os.environ.get('WT_TEST_KILL_AT') == 'reaping-frozen':", ['space_reaper']),
    'm2_frozen_writes_ignored': ('worktree.py', "            if not work and os.path.isdir(wt) and os.listdir(wt):", "            if False:", ['space_reaper']),
    'trash_not_mounted': ('worktree.py', "                 f'{upper_dir}/fuse.log', squash=True, threads=FUSE_THREADS, protect=['.git'],\n                 trash=f'{upper_dir}/trash', trash_max=int(self.info.get('trash_max_bytes') or 1 << 30),\n                 lockfile=self.lockfile_for(upper_dir), git_refs=self.git_refs(),\n                 max_upper=self.upper_cap(upper_dir))", "                 f'{upper_dir}/fuse.log', squash=True, threads=FUSE_THREADS, protect=['.git'],\n                 lockfile=self.lockfile_for(upper_dir), git_refs=self.git_refs(),\n                 max_upper=self.upper_cap(upper_dir))", ['trash_undelete_expiry', 'a0_incident_rm_rf']),
    'trash_never_expires': ('worktree.py', '        if apply:\n            self.expire_trash(name, hours)\n', '', ['trash_undelete_expiry']),
    'trash_overwrites': ('worktree.py', '                try:\n                    os.lstat(base, dir_fd=d)\n                    continue  # exists again: never overwritten\n                except FileNotFoundError:\n                    pass\n', '                try:\n                    os.unlink(base, dir_fd=d)\n                except FileNotFoundError:\n                    pass\n', ['trash_undelete_expiry']),
    'watcher_remounts_damaged': ('worktree.py', "                    if not os.path.isfile(os.path.join(self.upper_dir(name), 'upper', '.git')):\n                        # Damaged (R5)", '                    if False:\n                        # Damaged (R5)', ['space_reaper']),
    'watcher_ignores_dead': ('worktree.py', "                    state = self.mount_state(wt)\n                    if state == 'mounted':\n                        continue\n                    entry = {'name': name, 'mount': state, 'action': 'remount'}", "                    state = self.mount_state(wt)\n                    continue\n                    entry = {'name': name, 'mount': state, 'action': 'remount'}", ['space_reaper']),
    'g3_unreadable_is_empty': ('worktree.py', "        if errors:\n            # Never deletable when it cannot be read completely (G3).", "        if False:\n            # Never deletable when it cannot be read completely (G3).", ['r2_selftest_and_unreadable_upper']),
    'g4_selftest_no_protect_check': ('worktree.py', "                    if unprotected:\n                        raise WtError(f'{exe} does not protect .git", "                    if False:\n                        raise WtError(f'{exe} does not protect .git", ['r2_selftest_and_unreadable_upper']),
    'r3_ignored_not_work': ('worktree.py', "'--untracked-files=all', '--ignored=matching', '--ignore-submodules=all',", "'--untracked-files=all', '--ignore-submodules=all',", ['space_reaper']),
    'r3_hidden_edits_not_work': ('worktree.py', "        if hidden:\n            return f'{len(hidden)} edits hidden", "        if False:\n            return f'{len(hidden)} edits hidden", ['space_reaper']),
    'r3_in_progress_not_work': ('worktree.py', "        if busy:\n            return f'an operation in progress", "        if False:\n            return f'an operation in progress", ['space_reaper']),
    'r3_note_not_work': ('worktree.py', "            return 'a note on HEAD'", "            pass", ['space_reaper']),
    'r3_remove_any_branch': ('worktree.py', "            work = self.unfinished_work(wt)\n            if work:\n                raise WtError(f'{wt} holds unsaved work", "            work = '' if self.git('branch', '-a', '--contains', 'HEAD', cwd=wt, check=False).strip() else self.unfinished_work(wt)\n            if work:\n                raise WtError(f'{wt} holds unsaved work", ['worktree_lifecycle']),
    'w1_remove_unlocked': ('worktree.py', "        self.name_lock(name, 60, legacy=legacy)\n        try:\n            if legacy:", "        try:\n            if legacy:", ['reaper_locks']),
    'w1_watcher_ignores_lock': ('worktree.py', "                try:\n                    self.name_lock(name, 0)\n                except Refusal:\n                    out.append({'name': name, 'action': None, 'busy': 'an operation on it is running'})\n                    continue\n                try:\n                    if self.meta(name) is None:\n                        continue  # removed meanwhile", "                self.name_lock(name, 60)\n                try:\n                    if self.meta(name) is None:\n                        continue  # removed meanwhile", ['reaper_locks']),
    'w2_one_failure_stops_pass': ('worktree.py', "                except Exception as e:  # one worktree never stops the pass (W2)", "                except WtError as e:  # one worktree never stops the pass (W2)", ['reaper_locks']),
    'w2_reapers_concurrent': ('worktree.py', '        reaper = self.reaper_lock() if apply else None\n        try:\n            if apply:\n                out += self.restore_reaping()\n                out += self.restore_discarding()\n                out += self.restore_undeleting()\n                out += self.settle()\n                out += self.sweep_uppers()\n            for name in self.names():\n                if self.report_invalid_name(name, out):', '        reaper = None\n        try:\n            if apply:\n                out += self.restore_reaping()\n                out += self.restore_discarding()\n                out += self.restore_undeleting()\n                out += self.settle()\n                out += self.sweep_uppers()\n            for name in self.names():\n                if self.report_invalid_name(name, out):', ['reaper_locks']),
    't1_trash_unbounded': ('worktree.py', "                 trash=f'{upper_dir}/trash', trash_max=int(self.info.get('trash_max_bytes') or 1 << 30),\n                 lockfile=self.lockfile_for(upper_dir), git_refs=self.git_refs(),\n                 max_upper=self.upper_cap(upper_dir))", "                 trash=f'{upper_dir}/trash',\n                 lockfile=self.lockfile_for(upper_dir), git_refs=self.git_refs(),\n                 max_upper=self.upper_cap(upper_dir))", ['trash_bounds_and_safety']),
    't4_undelete_follows_symlinks': ('worktree.py', "                root_fd = os.open(wt, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)\n                try:\n                    d = beneath(root_fd, parent)", "                root_fd = os.open(os.path.realpath(os.path.join(wt, parent)), os.O_RDONLY | os.O_DIRECTORY)\n                try:\n                    d = os.dup(root_fd)", ['trash_bounds_and_safety']),
    't5_trash_not_work': ('worktree.py', "                work = self.unfinished_work(wt) or self.trash_work_at(os.path.join(self.upper_dir(name), 'trash'))", '                work = self.unfinished_work(wt)', ['trash_bounds_and_safety']),
    't6_worktree_refs_ignored': ('worktree.py', "            if not contained(oid):\n                return f'{ref} ({oid[:12]}) is in no durable ref'", "            if False:\n                return f'{ref} ({oid[:12]}) is in no durable ref'", ['trash_bounds_and_safety']),
    't7_no_restore': ('worktree.py', "            if apply:\n                out += self.restore_reaping()\n                out += self.restore_discarding()\n                out += self.restore_undeleting()\n                out += self.settle()\n                out += self.sweep_uppers()\n            for name in self.names():\n                if self.report_invalid_name(name, out):", "            if apply:\n                out += self.restore_discarding()\n                out += self.restore_undeleting()\n                out += self.settle()\n                out += self.sweep_uppers()\n            for name in self.names():\n                if self.report_invalid_name(name, out):", ['trash_bounds_and_safety']),
    'w_lock_name_unchecked': ('worktree.py', "        check_name(name)\n        if name in self._held:", "        if name in self._held:", ['worktree_lifecycle']),
    'w3_reaper_lock_unbounded': ('worktree.py', "            try:\n                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)\n                return fd\n            except BlockingIOError:\n                if time.monotonic() >= deadline:\n                    os.close(fd)\n                    holders = lock_holders(path)", "            try:\n                fcntl.flock(fd, fcntl.LOCK_EX)\n                return fd\n            except BlockingIOError:\n                if time.monotonic() >= deadline:\n                    os.close(fd)\n                    holders = lock_holders(path)", ['reaper_locks']),
    # E1-E3 (review of 107baa7).
    # e1_new_entry_not_candidate REMOVED: its text (the lone-oversize special case of fork
    # 112a08d) was deleted by fork b71a032 ("never drop a removal silently") and is absent
    # since ad9a931/7d8984c. The same job is now done in trash_stage's fits rule:
    #   |k: &TrashHolding| k.fixed_bytes() + plan.size <= max || k.fixed_count() == 0
    # (a lone entry larger than trash_max is kept only into an otherwise empty trash).
    # Removing THAT (fits -> true) is equivalent to trash_max=0 for the fits check alone:
    # trash_make_room would still evict every in-git entry, and the precious-only refusal
    # (review_e1_trash's ENOSPC case) still holds, so no scenario can distinguish it ->
    # the behaviour is not actually guarded there; review_e1_trash guards the lone-oversize
    # keep-whole case itself, which a mutant on the fits line would break (a refused
    # lone entry), so the guard lives in the scenario, not in a mutant.
    'e1_oldest_first': ('third_party/fuse-overlayfs/src/overlay.rs', '            .min_by(|a, b| stamp_order(a.0, b.0))', '            .max_by(|a, b| stamp_order(a.0, b.0))', ['review_e1_trash']),
    'e1_evictions_not_forwarded': ('worktree.py', "                self.svc('event', name=name, event='trash-evicted',", "                (lambda *a, **k: None)('event', name=name, event='trash-evicted',", ['review_e1_trash']),
    'e2_not_parked': ('worktree.py', "            elif os.path.isdir(aside):\n                # The name was used again meanwhile (E2)", "            elif False:\n                # The name was used again meanwhile (E2)", ['review_e2_orphan']),
    'e2_park_not_finished': ('worktree.py', "            if os.path.isdir(aside) and not os.path.exists(j['orphan']):", "            if False:", ['review_e2_orphan']),
    'e2_orphan_not_listed': ('worktree.py', "                for o in c.orphans():\n", "                for o in []:\n", ['review_e2_orphan']),
    'e3_reflog_ignored': ('worktree.py', "        if logged:\n            r = subprocess.run(", "        if False:\n            r = subprocess.run(", ['review_e3_durable']),
    'e3_remote_tracking_trusted': ('worktree.py', "                local = run_git(dirpath, 'for-each-ref', '--format=%(objectname)', 'refs/heads', 'refs/tags', check=False).split()\n", "                remote += run_git(dirpath, 'for-each-ref', '--format=%(objectname)', 'refs/remotes', check=False).split()\n                local = run_git(dirpath, 'for-each-ref', '--format=%(objectname)', 'refs/heads', 'refs/tags', check=False).split()\n", ['review_e3_durable']),
    'names_skips_unreadable': ('worktree.py', "                if NAME_RE.fullmatch(n) and '.reaping-' not in n and '.orphan-' not in n:\n                    out.append(n)", "                pass", ['reaper_locks']),
    # D1-D3 and the mtime rule (review of a7ce960, gpt-5.6-sol).
    'mtime_first_introduction': ('worktree.py', "                    times[tokens[i + 1].decode('utf-8', 'surrogateescape')] = t", "                    times.setdefault(tokens[i + 1].decode('utf-8', 'surrogateescape'), t)", ['review_mtime_revert']),
    'd1_adopt_legacy_inode': ('worktree.py', "                for (_, m, oid, t), data in self.cat_blobs(missing):\n                    self.store_object(m, oid, data, t)", "                for full, m, oid, t in missing:\n                    os.makedirs(os.path.dirname(self.object_path(m, oid, t)), exist_ok=True)\n                    os.link(full, self.object_path(m, oid, t))", ['review_d1_d3_dedup']),
    'd1_no_hash_before_relink': ('worktree.py', "            mismatched = [x[0] for x, h in zip(plan, hashes) if h != x[2]]\n            plan = [x for x, h in zip(plan, hashes) if h == x[2]]", "            mismatched = []", ['review_d1_d3_dedup']),
    'd2_temp_in_layer': ('worktree.py', "                touched = set()\n                for full, m, oid, t in plan:\n", "                touched = set()\n                for full, m, oid, t in plan:\n                    staged = f'{full}.dedup-{os.getpid()}'\n", ['review_d1_d3_dedup']),
    'd2_no_sweep': ('worktree.py', "            swept = self.sweep_relink() if args.apply else 0", "            swept = 0", ['review_d1_d3_dedup']),
    'd3_no_metadata_check': ('worktree.py', "        times = self.path_times(oid)\n        for p, (m, _) in want.items():", "        times = self.path_times(oid)\n        for p, (m, _) in {}.items():", ['review_d1_d3_dedup']),
    # Part 2 review (glm): B1 hidden links, B2 dead builds, B3 kill points.
    'b1_links_visible': ('worktree.py', "        opts += ',protect=' + ':'.join(protect) + ',private_lower_links'", "        opts += ',protect=' + ':'.join(protect)", ['review_p2_private_links']),
    'b1_fork_links_visible': ('third_party/fuse-overlayfs/src/overlay.rs', "        if config.private_lower_links && (st.st_mode & libc::S_IFMT) == libc::S_IFREG {", "        if false && config.private_lower_links {", ['review_p2_private_links']),
    'b2_gc_keeps_dead_build': ('worktree.py', "            dead_tmp = sorted(e for e in os.listdir(self.layer_dir(''))", "            dead_tmp = sorted(e for e in [] if os.listdir(self.layer_dir(''))", ['review_store_kill_points']),
    'b3_renamed_layer_not_replaced': ('worktree.py', "            shutil.rmtree(final)  # a build that died between rename and record", "            pass", ['review_store_kill_points']),
    # Part 2b review (glm): B1b copy-up identity, R4 automatic recovery.
    'r4_no_recover_step': ('worktree.go', 'range [][]string{{"recover"}, {"extend"}, {"compact"}, {"gc", "-apply"}, {"shadowgc"}}', 'range [][]string{{"extend"}, {"compact"}, {"gc", "-apply"}, {"shadowgc"}}', ['review_store_kill_points']),
    'r4_no_round_at_start': ('worktree.go', "		for first := true; ; first = false {\n			if !first {", "		for first := false; ; first = false {\n			if !first {", ['review_store_kill_points']),
    # gpt on 5463a2d: N1 a build command could end before the worker joined its namespace.
    'n1_no_gate': ('main.go', "	if n, _ := gate.Read(b[:]); n != 1 {", "	if n, _ := len(b), 0; n != 1 {", ['review_n1_short_build_command']),
    'n2_gc_ignores_pins': ('worktree.py', "chains[cid]['layers']} | self.pinned()", "chains[cid]['layers']}", ['review_n2_verify_unlocked']),
    'n2_pin_by_pid': ('worktree.py', "                    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)\n                    os.remove(path)  # nobody holds it", "                    if not os.path.exists(f'/proc/{n.split(\"-\")[0]}'):\n                        raise BlockingIOError\n                    os.remove(path)", ['review_n2_verify_unlocked']),
    'b1b_upper_remembered_ino': ('third_party/fuse-overlayfs/src/overlay.rs', "            } else {\n                st.st_ino = private_upper_ino(real_ino, real_dev, self.ino_passthrough) as _;\n            }", "            } else {\n                let _ = (real_ino, real_dev, private_upper_ino);\n            }", ['review_p2_private_links']),
    'r4_mark_temp_kept': ('worktree.py', "            for n in temps:\n                os.remove(os.path.join(self.root, n))\n", "", ['review_store_kill_points']),
    # Part 3 (glm audit): deny-list.
    # Part 3 (glm audit): optional nmcensus, deny-list.
    'p3_engine_names_ninja': ('worktree.py', "def proc_start(pid):\n", "# a ninja build tree\ndef proc_start(pid):\n", ['engine_has_no_project_identifiers']),
    # gpt on a5c8978: P1 the mark of a refused build, P2 a write racing the flush.
    'p1_mark_kept_on_refusal': ('worktree.py', "        if not getattr(self, '_marked', False):\n            return\n        self._marked = False\n", "        if not getattr(self, '_marked', False) or sys.exc_info()[0] is not None:\n            return\n        self._marked = False\n", ['review_p1_refused_build_unmarked']),
    'p2_queue_after_close': ('ops.go', "	if w.closed {\n		return\n	}\n", "", ['go:TestAsyncWriterWriteAfterFlush']),
    'p3_limit_unnamed': ('worktree.py', "        if 'too many FUSE filesystems mounted' in tail:", "        if False:", ['review_p3_fuse_mount_limit']),
    # Slice R7: R3a/R3b.
    'r3a_check_only_mounted': ('worktree.py', "        if state != 'mounted' and not discard and os.path.isdir(os.path.join(upper, 'upper')):", "        if False:", ['review_r3_remove_unmounted']),
    'r3b_no_lost_ref': ('worktree.py', '        refs = self.keep_unsaved_head(name, admin)\n        if admin is not None:\n', '        refs = []\n        if admin is not None:\n', ['review_r3_remove_unmounted']),
    # Slice R7: store lost.
    'r7_quota_zero_unlimited': ('space.go', "		if limit == 0 && cfg.QuotaBytes > 0 {", "		if false {", ['review_r7_quota_fails_closed']),
    'r7_lost_not_listed': ('worktree.py', "                for n, path, head, when in c.lost():", "                for n, path, head, when in []:", ['review_r7_lost_worktrees_listed']),
    # glm/gpt on slice R7.
    'r7_1_one_ref_per_name': ('worktree.py', "            ref = f'{lost_ref_dir(name)}/{c[:12]}'", "            ref = lost_ref_dir(name)", ['review_r3_remove_unmounted']),
    'r7_2_reflog_ignored': ('worktree.py', "            if log == 'HEAD' or log.startswith(own):", "            if False:", ['review_r3_remove_unmounted']),
    'r7_3_status_not_lost': ('worktree.py', "        if admin is not None and locked and not os.path.exists(self.upper_dir(name)) and not m:", "        if False:", ['review_r7_lost_worktrees_listed']),
    'r7_4_auto_unlimited': ('space.go', "		if limit == 0 && cfg.QuotaBytes > 0 {", "		if limit == 0 && cfg.QuotaBytes > 0 && cfg.UserQuota == \"required\" {", ['review_r7_quota_fails_closed']),
    'r7_5_gate_everything': ('storeloss.go', "	case \"land\", \"exec\", \"generation\":\n		return true", "	case \"land\", \"exec\", \"generation\", \"logs\", \"config\":\n		return true", ['review_r7_restore_lifecycle']),
    'r7_8_lost_not_reported': ('worktree.py', "            self.svc('event', name=n, event='worktree-lost', entry='', bytes='')\n", "", ['review_r7_lost_worktrees_listed']),
    # glm/gpt re-review of R7.
    # R7 restart policy (owner's ruling 2026-12-08).
    'rp_no_recovery': ('daemon.go', "	if err := recoverStore(cfg); err != nil {", "	if err := error(nil); err != nil {", ['review_r7_recovery_kill_points']),
    'rp_policy_ignored': ('storeloss.go', "	return p.file.Restart == \"unless-stopped\"\n", "	return true\n", ['review_r7_restart_policy']),
    'rp_no_restore_at_start': ('storeloss.go', "		case p.restarts():\n			startRestore(ctx, cfg, name, missing)\n", "		case p.restarts():\n", ['review_r7_restart_policy', 'review_r7_restore_lifecycle']),
    'rp_gate_off': ('storeloss.go', "\tif reason := gateReason(name); reason != \"\" {\n\t\treturn reason\n\t}\n\t// The project load is bounded", "\t// The project load is bounded", ['review_r7_restore_lifecycle']),
    'rp_no_retry': ('storeloss.go', "		busy := s != nil && (s.running || (s.failed != \"\" && time.Now().Before(s.next)))", "		busy := s != nil && (s.running || s.failed != \"\")", ['review_r7_restore_lifecycle']),
    'rp_dirs_not_recreated': ('storeloss.go', "		logger.Warn(\"project runtime directories recreated (restart policy)\", \"project\", name, \"missing\", missing)\n		return \"\"", "		return \"not recreated\"", ['review_r7_runtime_dirs_lost']),
    'rp_exec_unchecked': ('project.go', "		if err := p.requireRuntime(ctx); err != nil {\n			return err\n		}\n		args := []string{\"--exec\"}", "		args := []string{\"--exec\"}", ['review_r7_runtime_dirs_lost']),
    'rpx_up_waits': ('project.go', "	file, err := lockFile(cfg, \"project-\"+name+\".up.lock\", unix.LOCK_EX, 0, \"project \"+name)", "	file, err := lockFile(cfg, \"project-\"+name+\".up.lock\", unix.LOCK_EX, cfg.publicationWait(), \"project \"+name)", ['review_r7_up_exclusive', 'review_r7_restore_lifecycle']),
    'rpx_ps_no_activity': ('project.go', "	return fmt.Sprintf(\"%s, pid %d, since %s\", held.What, held.PID, held.Since)", "	return \"\"", ['review_r7_up_exclusive']),
    'rpx_stale_lease_kept': ('storeloss.go', "	dropStaleLeases(ctx, cfg)\n", "", ['review_r7_up_exclusive']),
    'rpx_operator_command': ('storeloss.go', "		return fmt.Sprintf(\"project %s is down: %s missing since %s; the service recorded it\", name, missing, since)", "		return fmt.Sprintf(\"project %s is down: %s missing since %s; run `up -f %s.yml`\", name, missing, since, name)", ['review_r7_restart_policy']),
    # Hygiene slice: no test hooks in a release, a verified release at start, loud selftest prerequisites.
    'hy_env_not_stripped': ('hooks_release.go', '\t\tif !strings.Contains(name, "_TEST_") {', '\t\tif name != "" || true {', ['go:TestScrubEnvStripsTestVariables']),
    'hy_checksum_check_removed': ('deploy/overlayfs-pipeline.service', "ExecStartPre=/bin/sh -c 'cd @PREFIX@/current && /usr/bin/sha256sum --quiet --strict -c SHA256SUMS &&", "ExecStartPre=/bin/sh -c 'cd @PREFIX@/current && true &&", ['hygiene_unit_verifies_release']),
    'hy_selftest_ignores_missing_binary': ('tests/selftest-worktree-crossuid.sh', '    [[ -x $(readlink -f "$f") ]] || die "missing prerequisite', '    [[ -x $(readlink -f "$f") ]] || echo "missing prerequisite', ['hygiene_selftest_missing_binary']),
    'hy_state_format_bricks': ('daemon.go', '\tif formatErr != nil {\n\t\treturn refuseAll(ctx, cfg, listener, formatErr)', '\tif formatErr != nil {\n\t\treturn formatErr', ['hygiene_identity']),
    'hy_no_forward_migration': ('identity.go', '\t\tif err := steps[v](cfg); err != nil {', '\t\tif err := error(nil); err != nil {', ['go:TestStateFormatMigration']),
    'hy_record_before_format_check': ('daemon.go', '\t// An older state is migrated before anything reads it.', '\t_ = writeDaemonRecord(cfg)\n\t// An older state is migrated before anything reads it.', ['hygiene_identity']),
    'hy_refusals_serialised': ('daemon.go', '\t\tgo func() {\n\t\t\tdefer func() { conn.Close(); <-slots }()', '\t\tfunc() {\n\t\t\tdefer func() { conn.Close(); <-slots }()', ['hygiene_identity']),
    'hy_refusals_uncapped': ('daemon.go', '\tslots := make(chan struct{}, cfg.MaxClients)\n\tfor {', '\tslots := make(chan struct{}, 1<<20)\n\tfor {', ['hygiene_refusal_flood']),
    'hy_no_spare_descriptor': ('daemon.go', '\tspare, _ := os.Open("/dev/null")\n\tvar lastLog', '\tvar spare *os.File\n\tvar lastLog', ['hygiene_refusal_flood']),
    # Loss record, serving through a failed recovery, durable restore state, boot-keyed reset.
    'lr_record_overwritten': ('storeloss.go', "os.O_CREATE|os.O_WRONLY|os.O_APPEND", "os.O_CREATE|os.O_WRONLY|os.O_TRUNC", ['review_r7_loss_journal']),
    'lr_daemon_exits_on_recovery_failure': ('daemon.go', "\t\tstartGate.arm(fmt.Sprintf(\"build-snapshotter daemon: not serving since", "\t\tos.Exit(1)\n\t\tstartGate.arm(fmt.Sprintf(\"build-snapshotter daemon: not serving since", ['review_r7_recovery_failure_serves']),
    'lr_restore_not_persisted': ('storeloss.go', "	path := restoreStatePath(cfg, name)\n	var err error\n", "	path := restoreStatePath(cfg, name)\n	var err error\n	if true {\n		return nil\n	}\n", ['review_r7_restore_state_persists']),
    'lr_reset_by_store_id': ('storeloss.go', "\trecorded := readTrim(bootIDPath(cfg))\n\tif recorded == boot {\n\t\treturn nil\n\t}", "\trecorded := readTrim(bootIDPath(cfg))\n\tif ids := readTrim(recordedIDPath(cfg)); ids == \"\" || ids == readTrim(storeIDPath(cfg)) {\n\t\treturn nil\n\t}", ['review_r7_boot_reset']),
    'lr_stale_adopt_mark_kept': ('storeloss.go', "\t\tif mark := readTrim(adoptPendingPath(cfg)); mark != \"\" {", "\t\tif mark := readTrim(adoptPendingPath(cfg)); false && mark != \"\" {", ['review_r7_loss_journal']),
    'lr_first_start_resets': ('storeloss.go', "\tif recorded == \"\" {\n\t\t// No boot recorded", "\tif false {\n\t\t// No boot recorded", ['review_r7_boot_reset']),
    # The pluginListen site; lr_serve_failure_exits_after_listen the waitServing site (reachable since waitServing
    # waits for a readiness answer, not a connect).
    'lr_serve_failure_exits': ('daemon.go', "\t\t\tplugins.Unlock()\n\t\t\treturn nil, fmt.Errorf(\"plugin server: %w\", err)", "\t\t\tplugins.Unlock()\n\t\tlogger.Error(\"plugin server\", \"error\", err)\n\t\tos.Exit(1)", ['review_r7_recovery_failure_serves']),
    'lr_serve_failure_exits_after_listen': ('daemon.go', "\t\t<-ended\n\t\treturn nil, fmt.Errorf(\"plugin server: %w\", err)", "\t\t<-ended\n\t\tlogger.Error(\"plugin server\", \"error\", err)\n\t\tos.Exit(1)", ['review_r7_recovery_failure_serves']),
    # The readiness exchange: a connect-only check reports serving for a plugin server that never answers.
    'readiness_connect_only': ('daemon.go', "\tgo func() { ready <- pluginAnswers(ctx, cfg) }()", "\tgo func() {\n\t\tc, err := net.Dial(\"unix\", cfg.Socket)\n\t\tif err == nil {\n\t\t\tc.Close()\n\t\t}\n\t\tready <- err\n\t}()", ['plugin_readiness_exchange']),
    'lr_no_start_deadline': ('daemon.go', "\t\tcase <-time.After(startDeadline()):", "\t\tcase <-time.After(24 * time.Hour):", ['review_r7_recovery_failure_serves']),
    # Red-team finding 2 (trainenv): only the project's verify hook gives a verdict; infrastructure failures are 75, no rejection.
    'te_any_failure_is_verdict': ('train.go', "\t\t\tif errors.As(err, &exit) && exit.ExitCode() == exitRejected {", "\t\t\tif _ = exit; err != nil {",
                                  ['train_verify_infra_plugin_down', 'train_verify_infra_admission_paused']),
    'te_infra_not_refused': ('train.go', "\t\tif broken != nil {\n\t\t\t// Not a verdict", "\t\tif false {\n\t\t\t// Not a verdict", ['train_verify_infra_lock_timeout']),
    'te_hook_status_passed_through': ('overlay-land.sh', '                exit "$rejected"\n            elif', '                exit "$status"\n            elif', ['train_verify_hook_verdict']),
    'te_no_snapshot_as_verdict': ('overlay-land.sh', "ancestors of $candidate: the project's generation is missing; the service recorded it\"\n            exit 75", "ancestors of $candidate: the project's generation is missing; the service recorded it\"\n            exit 79", ['train_verify_infra_no_snapshot']),
    # trainenv review T-1..T-5.
    'te_hook_signal_is_verdict': ('overlay-land.sh', 'if [ "$status" -ge 1 ] && [ "$status" -le 125 ]; then', 'if [ "$status" -ge 1 ]; then', ['train_verify_hook_exit_contract']),
    'te_hook_shares_group': ('overlay-land.sh', '            set -m\n            PIPELINE_BASE=', '            PIPELINE_BASE=', ['train_verify_hook_exit_contract']),
    'te_no_store_recheck': ('overlay-land.sh', '        if (( status == 79 )); then\n            if ! inventory=', '        if false; then\n            if ! inventory=', ['train_verify_store_unreadable_after_hook']),
    'te_publish_lock_as_moved': ('overlay-land.sh', '; not published"\n                exit 74', '; not published"\n                exit 75', ['train_publish_lock_timeout']),
    'te_prepare_failure_ignored': ('train.go', "\t\tif unprepared != nil {\n\t\t\t// The refusal carries the adapter's own words", "\t\tif false {\n\t\t\t// The refusal carries the adapter's own words", ['train_prepare_failure_not_verdict']),
    # kill(0) by a project's code must stay inside the build.
    'te_request_without_setsid': ('daemon.go', 'cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGTERM, Setsid: true}', 'cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGTERM}', ['kill_group0_stays_in_build']),
    'te_build_without_setsid': ('main.go', '\t\t\tGidMappings: []syscall.SysProcIDMap{{ContainerID: 0, HostID: 0, Size: 1}},\n\t\t\tSetsid:      true,\n', '\t\t\tGidMappings: []syscall.SysProcIDMap{{ContainerID: 0, HostID: 0, Size: 1}},\n', ['kill_group0_stays_in_build']),
    # Inner layers are masked at run time by the outer ones: the structural test catches them.
    'te_supervisor_command_without_setsid': ('supervisor.go', ',\n\t\tSys: &syscall.SysProcAttr{Setsid: true}})', '})', ['go:TestSpawnsLeadSessions']),
    'te_inner_supervisor_without_setsid': ('supervisor.go', '\t\t\tSetsid:      true, // kill(0) of the request stays inside it\n', '', ['go:TestSpawnsLeadSessions']),
    'te_wtchain_without_setsid': ('worktree.go', 'cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGTERM, Setsid: true}', 'cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGTERM}', ['go:TestSpawnsLeadSessions']),
    'te_git_inline': ('modules.go', '\t\t\t\tgit := exec.Command("git", args...)\n\t\t\t\tgit.SysProcAttr = &syscall.SysProcAttr{Setsid: true} // see TestSpawnsLeadSessions\n\t\t\t\tif out, err := git.CombinedOutput(); err != nil {', '\t\t\t\tif out, err := exec.Command("git", args...).CombinedOutput(); err != nil {', ['go:TestSpawnsLeadSessions']),
    'te_adapter_plain_exec': ('project.go', '\tcmd := sessionCommand(script, args...)', '\tcmd := exec.Command(script, args...)', ['go:TestSpawnsLeadSessions']),
    'te_session_helper_no_setsid': ('ops.go', '\tcmd := exec.Command(name, args...)\n\tcmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}', '\tcmd := exec.Command(name, args...)\n\tcmd.SysProcAttr = &syscall.SysProcAttr{}', ['go:TestSpawnsLeadSessions']),
    'te_gate_attr_not_copied': ('main.go', '\tgated.SysProcAttr, gated.Dir, gated.ExtraFiles = cmd.SysProcAttr, cmd.Dir, []*os.File{gateR}', '\tgated.Dir, gated.ExtraFiles = cmd.Dir, []*os.File{gateR}', ['go:TestSpawnsLeadSessions']),
    # Finding 8: the runtime gate is bounded, cancelled by a hang-up, and names a timed-out step.
    'gate_no_deadline': ('daemon.go', 'gateCtx, cancel := context.WithTimeout(ctx, time.Duration(cfg.RequestTimeoutSeconds)*time.Second)', 'gateCtx, cancel := context.WithCancel(ctx)',
                         ['review_gate_plugin_hang', 'review_gate_many_waiters']),
    'gate_ignores_hangup': ('daemon.go', '\t\tcase <-hangup:\n\t\t\tcancel()\n\t\t\tlog.Warn("client hung up during its runtime gate", "argv", req.Argv, "project", name)\n\t\t\treturn\n', '',
                            ['review_gate_hangup_frees_slot']),
    'gate_timeout_unnamed': ('storeloss.go', '\tif err != nil && ctx.Err() != nil {\n\t\treturn fmt.Sprintf("runtime gate of project %s: %v; it did not finish within %ds (request_timeout_seconds); nothing was built", name, err, cfg.RequestTimeoutSeconds)\n\t}\n', '',
                             ['review_gate_plugin_hang']),
    'gate_walk_unnamed': ('storeloss.go', 'fmt.Errorf("walk the plugin\'s snapshot records (%s): %w", p.cfg.Socket, err)', 'err', ['review_gate_plugin_hang']),
    'readonly_no_plugin_deadline': ('main.go', '\tctx, cancel := context.WithTimeout(ctx, r.timeout)\n', '\tctx, cancel := context.WithCancel(ctx)\n', ['review_readonly_plugin_hang']),
    'readonly_timeout_not_configurable': ('config.go', '\treturn time.Duration(c.ReadonlyPluginTimeoutSeconds) * time.Second\n', '\treturn 10 * time.Second\n', ['review_readonly_plugin_hang']),
    # Review G-1: a restore the gate starts runs on the daemon's lifetime, not the request's.
    'gate_restore_on_request_ctx': ('storeloss.go', '\t\tstartRestore(daemonCtx, cfg, name, missing)\n', '\t\tstartRestore(ctx, cfg, name, missing)\n', ['review_gate_restore_survives']),
    # Review G-2: hung filesystem calls are bounded and coalesced per operation.
    # slice-hygiene3 review H11: the fsguard of a read-only command is the fs-read helper's timeout (fsread.go).
    'fs_call_unbounded': ('fsread.go', '\t\tcase <-deadline.C:\n\t\t\t_ = unix.Kill(-cmd.Process.Pid, unix.SIGKILL)\n', '\t\tcase <-make(chan time.Time):\n\t\t\t_ = unix.Kill(-cmd.Process.Pid, unix.SIGKILL)\n', ['go:TestStatusHungHeadRead', 'go:TestStatusHungReadGroups', 'go:TestReadOnlyCommandHelper']),
    'fs_call_per_request': ('fsguard.go', '\tc := fsCalls.inFlight[op]\n\tif c == nil {', '\tc := fsCalls.inFlight[op]\n\tif true {', ['go:TestBoundedFSHung']),
    # I1: release activation hands the sockets over.
    'ho_no_sigusr2': ('daemon.go', 'signal.Notify(signals, syscall.SIGHUP, syscall.SIGTERM, syscall.SIGINT, syscall.SIGUSR2)',
                      'signal.Notify(signals, syscall.SIGHUP, syscall.SIGTERM, syscall.SIGINT)', ['handover_activation']),
    'ho_install_no_handover': ('install.sh', '    "${sudo[@]}" "$release/build-snapshotter" handover "$prefix" ||', '    true ||', ['handover_activation']),
    'ho_old_cuts_requests': ('daemon.go', '\t\t\t\tstopBackground()\n\t\t\t\trunning.Wait()', '\t\t\t\tcancel()\n\t\t\t\trunning.Wait()', ['handover_activation']),
    'ho_listener_file_blocking': ('handover.go', '\treturn os.NewFile(uintptr(fd), name), nil', '\tunix.Close(fd)\n\treturn l.File()', ['handover_activation']),
    'ho_socket_unlinked': ('daemon.go', '\t\t// server\'s socket is made by the first start attempt.\n\t\tlistener.SetUnlinkOnClose(false)\n', '', ['handover_activation']),
    'ho_store_opened_after_stop': ('main.go', '\tcase <-ctx.Done():\n\t\tgo func() {\n\t\t\tif o := <-open; o.err == nil {',
                                   '\tcase <-make(chan struct{}):\n\t\tgo func() {\n\t\t\tif o := <-open; o.err == nil {', ['handover_activation']),
    'ho_no_mainpid': ('daemon.go', '\t\tstate = fmt.Sprintf("MAINPID=%d\\nREADY=1", os.Getpid())', '\t\t_ = fmt.Sprintf', ['handover_activation']),
    'ho_broken_release_taken': ('handover.go', '\t\tif s == "ready" {', '\t\tif s == "ready" || true {', ['handover_activation']),
    'ho_no_follow_draining': ('handover.go', '\t\tserving = rec.NewPID\n', '\t\tbreak\n', ['handover_activation']),
    'ho_release_sums_unchecked': ('handover.go', '\t\tif got := fmt.Sprintf("%x", sha256.Sum256(data)); got != want {', '\t\tif got := fmt.Sprintf("%x", sha256.Sum256(data)); got != want && false {', ['handover_activation']),
    'ho_no_handover_probe': ('handover.go', '\tif !bytes.Contains(out, []byte("build-snapshotter handover PREFIX")) {', '\tif len(out) < 0 {', ['handover_activation']),
    'ho_record_after_close': ('daemon.go', "\t\t\tif err := writeAtomic(control+\".handover\", append(data, '\\n')); err != nil {", "\t\t\tif err := func() error {\n\t\t\t\tif rec.Outcome == \"handed over\" {\n\t\t\t\t\thandedOver.Store(true)\n\t\t\t\t\tlistener.Close()\n\t\t\t\t\ttime.Sleep(200 * time.Millisecond)\n\t\t\t\t}\n\t\t\t\treturn writeAtomic(control+\".handover\", append(data, '\\n'))\n\t\t\t}(); err != nil {", ['handover_activation']),
    # O7 rollback: the target release must accept the state on disk.
    'o7_rollback_unchecked': ('install.sh', '    if ! check=$("${as_service[@]}" "$release/build-snapshotter" check-state -config "$config" 2>&1); then', '    if ! check=unchecked; then', ['review_o7_rollback']),
    # Slice harmless (R8: no operator authentication; mistakes made harmless).
    'h_down_cancels_in_flight': ('train.go', '\t// merits.\n\tvar p position\n', '\t// merits.\n\tvar p position\n\tif _, err := os.Stat(trainClosedPath(l.cfg, l.name)); err == nil {\n\t\treturn p, trainClosed(l.name)\n\t}\n', ['review_h1_down_drains']),
    'h_down_releases_snapshots': ('compose.go', '\tif purge {\n\t\t// Journaled: a kill while releasing is finished by the recovery pass.', '\tif true {\n\t\t// Journaled: a kill while releasing is finished by the recovery pass.', ['review_h1_down_drains']),
    'h_old_record_unread': ('compose.go', '\t\t\t\twas = hooksAt(p.repo, publishedRef, old.file.Landing)\n', '', ['review_h2_up_hooks_epoch']),
    'h_hook_content_ignored': ('compose.go', 'hooksChanged = old.file.Landing == nil || was != hooks', 'hooksChanged = old.file.Landing == nil || was.SeedPath != hooks.SeedPath || was.VerifyPath != hooks.VerifyPath', ['review_h2_up_hooks_epoch', 'compose_project_file']),
    'h_no_hooks_event': ('compose.go', '\t\tif hooksChanged {\n\t\t\tpid, uid, cmdline := caller()', '\t\tif false {\n\t\t\tpid, uid, cmdline := caller()', ['review_h2_up_hooks_epoch']),
    'h_event_names_daemon': ('compose.go', 'pid, uid, cmdline := caller()', 'pid, uid, cmdline := os.Getpid(), os.Getuid(), ""', ['review_h2_up_hooks_epoch']),
    'h_request_cmdline_unaudited': ('daemon.go', '"peer_pid", cred.Pid, "peer_cmdline", cmdline,', '"peer_pid", cred.Pid,', ['review_h2_up_hooks_epoch']),
    'h_landing_no_verify_hook': ('train.go', '\t\texecuted, proposed := verifyHooks(base, candidate)\n\t\tl.log.Info("published", "base", base, "candidate", candidate, "attempts", attempt, "verify_hook", executed, ', '\t\t_, proposed := verifyHooks(base, candidate)\n\t\tl.log.Info("published", "base", base, "candidate", candidate, "attempts", attempt, ', ['review_h2_up_hooks_epoch']),
    # Self-balancing (B1-B4, B8; slice spaceloop).
    'sl_no_background_loop': ('spaceloop.go', "\tgo l.loop(ctx)\n", "\t_ = l.loop\n", ['spaceloop_reclaim_idle']),
    'sl_reclaim_order_reversed': ('spaceloop.go', "\tfor _, step := range l.steps {", "\tfor _, step := range slices.Backward(l.steps) {",
                                  ['go:TestSpaceReclaimOrder', 'spaceloop_unsaved_work']),
    'sl_reservation_ignored': ('spaceloop.go', "kind: kind, project: project, key: key, reserve: reserve,", "kind: kind, project: project, key: key, reserve: 0,",
                               ['go:TestSpaceReservationRefuses', 'spaceloop_outside_writer']),
    'sl_inodes_unchecked': ('spaceloop.go', "\t\tif v.FreeInodes < ti.Critical+ti.Low+1 {", "\t\tif false {", ['go:TestSpaceInodesNamed', 'spaceloop_inodes']),
    'sl_fuse_limit_off': ('spaceloop.go', "\t\tif s.FuseMounts+creating > s.FuseMountMax {", "\t\tif false {",
                          ['go:TestSpaceFuseMountLimit', 'spaceloop_fuse_mount_limit']),
    'sl_trash_not_reported': ('worktree.py', "            self.report_bytes(name, 'trash-bytes', rec.get('trash_bytes'))\n", "", ['spaceloop_unsaved_work']),
    # Review of df704a897a3e (glm-5.3): per-job cgroups, never-0 reservations, worktree lifetime booking, memory
    # admission, cache trim exclusion, per-cache soft_bytes.
    'sl_no_job_cgroup': ('daemon.go', "\t\tcmd.SysProcAttr.UseCgroupFD, cmd.SysProcAttr.CgroupFD = true, jobCg.fd\n", "\t\t_ = jobCg.fd\n", ['spaceloop_job_bound']),
    'sl_default_zero': ('spaceloop.go', "\tr, basis := max(floor, 1), \"default\"", "\tr, basis := uint64(0), \"default\"", ['go:TestSpaceDefaultReservation']),
    'sl_worktree_released_at_create': ('spaceloop.go', "\tif ok {\n\t\tj.created = true\n", "\tif ok {\n\t\tdelete(l.live, j.id)\n",
                                       ['go:TestSpaceWorktreeLifetime', 'spaceloop_unsaved_work']),
    'sl_memory_not_admitted': ('spaceloop.go', "\t\tbooked, n := l.sums(0, j)\n\t\tif s.MemHeadroom < satAdd(booked, tb.Critical+tb.Low+1) {", "\t\tbooked, n := l.sums(0, j)\n\t\tif false {",
                               ['go:TestSpaceMemoryAdmission']),
    'sl_trim_no_exclusion': ('spaceloop.go', " && l.rateOK(now) && !l.trimming[project] {", " && l.rateOK(now) {", ['go:TestSpaceCacheTrimExclusion']),
    'sl_cache_soft_default_off': ('project.go', "\tc.SoftBytes = defaultCacheSoftBytes\n", "\tc.SoftBytes = 0\n", ['spaceloop_cache_trim']),
    # Review of 366ad7e4d7fc (gpt-5.6-sol): SP-1 reservation from shmem + anon, oom events are not failures;
    # SP-2 no double count of a worktree's upper, reports bounded, sums saturate; SP-3 no delegation -> 78.
    'sl_reserve_counts_page_cache': ('jobcgroup.go', 'if ok && (key == "shmem" || key == "anon") {', 'if ok && (key == "shmem" || key == "anon" || key == "file") {',
                                     ['go:TestJobCgroupAccounting', 'spaceloop_read_only']),
    'sl_oom_event_fails_job': ('jobcgroup.go', "\treturn kills != 0 || exitCode != 0 && ooms != 0", "\treturn kills != 0 || ooms != 0",
                               ['go:TestJobCgroupAccounting']),
    'sl_oom_protected_jobs': ('supervisor.go', "\tif os.Getenv(supervisorInitEnv) == \"\" {\n\t\tkillableByOOM()\n\t}\n", "", ['spaceloop_job_oom_killable']),
    'sl_upper_double_counted': ('spaceloop.go', "\tif j.kind == \"worktree\" {\n\t\tb -= min(b, j.upper)\n\t}\n", "",
                                ['go:TestSpaceWorktreeBookingNoDoubleCount', 'spaceloop_unsaved_work']),
    'sl_upper_unbounded': ('spaceloop.go', "\tif size := l.fsSize(\"worktree\", project); size != 0 && n > size {", "\tif size := l.fsSize(\"worktree\", project); false && n > size {",
                           ['go:TestSpaceUpperReportBounded', 'spaceloop_unsaved_work']),
    'sl_sum_wraps': ('spaceloop.go', "\t\t\ttotal = satAdd(total, j.booked())\n\t\t\tn++\n\t\t}\n\t}\n\tfor _, j := range l.queue {",
                     "\t\t\ttotal += j.booked()\n\t\t\tn++\n\t\t}\n\t}\n\tfor _, j := range l.queue {", ['go:TestSpaceUpperReportBounded']),
    'sl_measure_below_default': ('spaceloop.go', "\tif len(past) != 0 && slices.Max(past) > floor {", "\tif len(past) != 0 && slices.Max(past) > 0 {", ['go:TestSpaceDefaultIsFloor']),
    'sl_no_delegation_tempfail': ('daemon.go', "\t\treply(controlReply{Exit: exitConfig, Error: err.Error()})", "\t\treply(controlReply{Exit: exitTempfail, Error: err.Error()})",
                                  ['spaceloop_no_delegation']),
    # E: the reaper journal is written into preallocated spares (class Reserve); without them, at 0 bytes free it cannot be.
    'breakdown_journal_not_preallocated': ('worktree.py', "        want = [(f'spare-{i}', self.SPARE_BYTES) for i in range(self.SPARES)] + [(self.COUNTER, 4096)]", "        want = [(self.COUNTER, 4096)]", ['e_reserve_reap_at_zero_bytes']),
    # status breakdown: the cache volumes are measured; without it they vanish into outside_engine.
    'breakdown_omits_consumer': ('breakdown.go', '\t\tfor _, name := range slices.Sorted(mapKeys(p.caches)) {', '\t\tfor _, name := range slices.Sorted(mapKeys(map[string]cacheVolume(nil))) {', ['go:TestSpaceBreakdownSums']),
    # admission only requests the background sweep; with the sweep inline again, a due admission waits for all removals.
    'breakdown_sweep_in_admission': ('publication.go', "\t\t\tif rerr := requestMaintenance(cfg, reason); rerr != nil {", "\t\t\tif _, rerr := sweep(ctx, cfg, sn, nil, true, false, nil); rerr != nil {", ['admission_bounded_during_sweep']),
    # I2 labels: down reports what it did; exec read failure is not "down"; per-uid caps and a read-only pool.
    # Integration: down drains (R8) and cancels no landing; lb_down_no_count and
    # lb_cancel_not_recorded are re-pointed at the drained count and the drain.
    'lb_down_no_count': ('compose.go', "\tdrained := depth\n", "\tdrained := 0\n", ['labels_down']),
    'lb_cancel_not_recorded': ('compose.go', "\tfor depth > 0 {\n\t\tif time.Now().After(deadline) {", "\tfor false && depth > 0 {\n\t\tif time.Now().After(deadline) {", ['labels_down']),
    'lb_drain_timeout_retry': ('compose.go', '\t\t\treturn fmt.Errorf("down: project %s is not down yet: %d landings of project %s are still in the train after %s (publication_wait_seconds); the train stays closed to new landings (run down again to keep draining, or up to reopen it)", name, depth, name, cfg.publicationWait())', '\t\t\treturn refusal{fmt.Errorf("down: project %s is not down yet: %d landings of project %s are still in the train after %s (publication_wait_seconds); the train stays closed to new landings (run down again to keep draining, or up to reopen it)", name, depth, name, cfg.publicationWait())}', ['labels_down']),
    'lb_read_error_is_down': ('project.go', "\t\t\tif err != nil {\n\t\t\t\treadErr = err\n\t\t\t\tclose(stopped)", "\t\t\tif err != nil {\n\t\t\t\treadErr = err\n\t\t\t\tclose(wentDown)", ['labels_exec_record']),
    'lb_no_per_uid': ('daemon.go', "\tif a.generalByUID[uid] >= a.perUID {", "\tif false {", ['labels_slots']),
    'lb_no_read_only_pool': ('daemon.go', "\tif readOnly && a.readOnly < a.maxRO {", "\tif false {", ['labels_reserved']),
    'lb_unit_no_per_uid': ('daemon.go', "\tif a.generalByUID[uid] >= a.perUID {", "\tif false {", ['go:TestAdmissionCaps']),
    'lb_slot_not_released': ('daemon.go', "\t\ta.general--\n\t\tif a.generalByUID[uid]--; a.generalByUID[uid] == 0 {", "\t\ta.general--\n\t\tif a.generalByUID[uid] += 0; a.generalByUID[uid] == 0 {", ['labels_slots']),
    # Slice explain (I2): one request id, explain, logs of one request.
    'i2_explain_omits_cause': ('explain.go', '		line("cause", s.cause)\n', '', ['explain_refused_landing']),
    'i2_id_not_printed': ('ops.go', '			fmt.Fprintf(clientStderr, "build-snapshotter: request %s (explain: build-snapshotter explain %s)\\n", requestID, requestID)\n', '', ['explain_refused_landing', 'explain_published_landing']),
    # Review of slice explain (gpt-5.6-sol E-1..E-5).
    'e1_rejection_log_no_request': ('train.go', '"project: %s\\nrequest: %s\\nticket: %s:%d\\n', '"project: %s\\nrequest: %.0s\\nticket: %s:%d\\n', ['explain_refused_landing']),
    'e2_argv_unredacted': ('explain.go', '	if full {\n		var words []string', '	if true {\n		var words []string', ['explain_redaction_and_history']),
    'e3_exec_no_note': ('explain.go', '	if first == "exec" {', '	if first == "exec" && false {', ['explain_redaction_and_history']),
    'e4_previous_log_ignored': ('explain.go', '		bases = []string{cfg.PreviousLogFile, cfg.LogFile}', '		bases = []string{cfg.LogFile}', ['explain_redaction_and_history']),
    'e5_client_gone_unrecorded': ('daemon.go', '"event", "client_gone", ', '', ['explain_redaction_and_history']),
    # Re-review of slice explain: E-2 in log text, -full-argv cut, unreadable legacy log, client gone phase.
    'e2b_full_not_cut': ('explain.go', '			for i, w := range words {\n				cutWords[i] = truncateArg(w)\n			}\n', '			copy(cutWords, words)\n', ['explain_redaction_and_history']),
    'e4b_legacy_unreadable_fatal': ('explain.go', '		if err != nil && legacy[path] {', '		if false {', ['explain_redaction_and_history']),
    'e5b_gone_phase_dropped': ('explain.go', '		if s.phase != "" {\n			s.outcome += " during " + s.phase\n		}\n', '', ['go:TestSummarizeClientGone']),
    # Third review of slice explain (owner's ruling A): no argv in the readable log, targets checked, decoded redaction.
    'x2_argv_inline': ('argv.go', '			return slog.Attr{Key: a.Key, Value: redactedArgv(list, ref, a.Key == "argv")}', '			return a', ['explain_redaction_and_history', 'go:TestRedactingHandler']),
    'x3_targets_unchecked': ('overlay-land.sh', '    [[ $target =~ ^[A-Za-z0-9][A-Za-z0-9._/+-]{0,63}$ ]] && continue', '    continue', ['explain_redaction_and_history', 'compose_land']),
    'x4_raw_text_redaction': ('explain.go', '		redactFreeText(r.fields, hide)\n', '		_, _ = r, hide\n', ['go:TestRequestSecrets', 'explain_redaction_and_history']),
    'x4_project_mangled': ('argv.go', ' && a != project {', ' && (a != project || true) {', ['explain_redaction_and_history']),
    'x5_utf8_cut_by_bytes': ('argv.go', '	for n > 0 && !utf8.RuneStart(s[n]) {', '	for n > 0 && false && !utf8.RuneStart(s[n]) {', ['explain_redaction_and_history', 'go:TestCommandRedaction']),
    # X-3: redaction only in free-text fields.
    'x3b_redact_all_fields': ('argv.go', '		if freeText[k] {\n', '		if true {\n', ['explain_redaction_and_history']),
    'x3b_handler_all_fields': ('argv.go', 'h.hide != nil && freeText[a.Key] && ', 'h.hide != nil && ', ['go:TestRedactingHandler']),
    # R4/I5: journal-points is the export of the kill hooks in the source; R1 counts effective calls.
    'jp_point_unexported': ('journalpoints.go', '"gc-record", "gc-object")', '"gc-object")', ['r4_journal_points_exported']),
    'jp_hook_renamed': ('worktree.py', "self.kill_point('dedup-link')", "self.kill_point('dedup-linked')", ['r4_journal_points_exported']),
    'r1_fixture_shrunk': ('integration_test.py', "if p.name != '.git'), key=lambda p: -len(p.parts))", "if p.name != '.git'), key=lambda p: -len(p.parts))[:8]", ['r1_r2_mount_cannot_harm']),
    # Slice names (red-team finding 7): worktree names validated at entry.
    'names_reserved_parts': ('worktree.py', "RESERVED_NAME_PARTS = ('.orphan-', '.reaping', '.rechain')", "RESERVED_NAME_PARTS = ()", ['review_names']),
    'names_json_suffix': ('worktree.py', "RESERVED_NAME_SUFFIXES = ('.json',)", "RESERVED_NAME_SUFFIXES = ()", ['review_names']),
    'names_no_ref_format': ('worktree.py', "            if subprocess.run(['git', 'check-ref-format', ref], capture_output=True).returncode != 0:", "            if False:", ['review_names']),
    'names_live_listed_as_orphan': ('worktree.py', "if '.orphan-' in n and n not in live and", "if '.orphan-' in n and", ['review_names_orphan_discard']),
    'names_discard_mounted': ('worktree.py', "        if own or self.mount_state(self.wt_path(orphan)) != 'absent':", "        if own:", ['review_names_orphan_discard']),
    'names_discard_unlocked': ('worktree.py', "        self.name_lock(owner, 0)\n        try:\n            self.discard_orphan_locked", "        try:\n            self.discard_orphan_locked", ['review_names_orphan_discard']),
    'names_journal_unchecked': ('worktree.py', "            except (OSError, ValueError, WtError) as err:\n                done.append({'journal': e,", "            except ZeroDivisionError as err:\n                done.append({'journal': e,", ['review_names_journal']),
    'names_daemon_schema_unchecked': ('daemon.go', 'check: checkWtchainRequest, ', '', ['go:TestWorktreeNameRules', 'review_names']),
    'names_daemon_wtchain_unchecked': ('worktree.go', '\tif why := wtchainNameProblem(op, wtName, legacyName); why != "" {', '\tif why := wtchainNameProblem(op, wtName, legacyName); false && why != "" {', ['go:TestWorktreeNameRules']),
    'names_daemon_ref_rules': ('worktree.go', '\tcase strings.Contains(name, ".."):', '\tcase false:', ['go:TestWorktreeNameRules', 'review_names']),
    'names_reaper_lock_invalid': ('worktree.py', "        why = name_problem(name)\n        if why:\n            out.append({'name': name, 'action': None,", "        why = None\n        if why:\n            out.append({'name': name, 'action': None,", ['review_names_orphan_discard']),
    'names_remove_unchecked': ('worktree.py', "        check_name(name)\n        if name in self._held:", "        if name in self._held:", ['review_names_commit_loss']),
    # Owner's ruling of 2026-12-08: remove --legacy-name.
    'names_legacy_no_lost_ref': ('worktree.py', "        refs = self.keep_unsaved_head(name, admin)\n", "        refs = [] if name_problem(name) else self.keep_unsaved_head(name, admin)\n", ['review_names_commit_loss']),
    'names_legacy_lost_ref_unsanitized': ('worktree.py', "    part = name if name_problem(name) is None else hashlib.sha256(name.encode()).hexdigest()[:12]", "    part = name", ['review_names_commit_loss']),
    'names_legacy_any_op': ('worktree.go', '\tcase legacy && op != "unregister":', '\tcase false:', ['go:TestWorktreeNameRules']),
    'names_legacy_unaudited': ('worktree.py', "            if legacy:\n                self.audit('legacy-name-remove',", "            if False:\n                self.audit('legacy-name-remove',", ['review_names_commit_loss']),
    # gpt-5.6-sol on 55b9d10a7676: N-1 the held rechain registration, N-2 a final newline.
    'names_release_suffix_from_client': ('worktree.py', "            gone = reg.pop(f'{self.uid}/{args.name}.rechain', None)\n            write_json(os.path.join(self.root, 'registry.json'), reg)\n        finally:\n            os.close(fd)\n        return [{'released'", "            gone = reg.pop(f'{self.uid}/{args.name}', None)\n            write_json(os.path.join(self.root, 'registry.json'), reg)\n        finally:\n            os.close(fd)\n        return [{'released'", ['space_rechain']),
    'names_newline_accepted': ('worktree.py', "        if not (legacy and NAME_RE.fullmatch(name)):", "        if not (legacy and re.match(r'^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$', name)):", ['review_names_commit_loss']),
    'names_go_newline_accepted': ('worktree.go', "{0,63}\\z`)", "{0,63}(?m)$`)", ['go:TestWorktreeNameRules']),
    'names_release_without_name_daemon': ('worktree.go', '\tcase name == "" && op == "release":', '\tcase false:', ['go:TestWorktreeNameRules', 'review_names']),
    'names_release_without_name_service': ('worktree.py', "        if not args.name:\n            raise WtError('release needs --name", "        if False:\n            raise WtError('release needs --name", ['review_names']),
    # Redteam finding 9: the reaper timer's pass removes only idle worktrees, idle reaping is on by default,
    # and no unit grants a capability.
    'reaper_idle_check_skipped': ('worktree.py', '    return idle >= hours\n', '    return True\n', ['worktree_reaper_timer']),
    'reaper_idle_default_0': ('project.go', 'const defaultIdleReapHours = 24.0', 'const defaultIdleReapHours = 0.0', ['worktree_reaper_timer']),
    'unit_grants_setuid': ('deploy/overlayfs-pipeline.service', 'User=@NAME@\n', 'User=@NAME@\nAmbientCapabilities=CAP_SETUID CAP_SETGID\n', ['go:TestUnitsGrantNoCapabilities']),
    # Reviews of slice-reaper (RP-3: submodule work; RP-4/RP-5: staleness is the daemon's own watch; git hardened).
    'rp3_submodules_unchecked': ('worktree.py', "        work = self.submodule_checkout_work(wt, gitdir, env)\n        if work:\n", "        work = ''\n        if work:\n", ['worktree_reaper_timer']),
    'rp4_watch_off': ('daemon.go', '\tstartRegistrationWatch(ctx, cfg)\n', '', ['worktree_reaper_timer']),
    # rp4_stale_at_once REMOVED by integrate-g10: NOT SHOWN 2/2 alone on main 74e5aee87f95 and on the group-2 tree
    # (logs/nc-rpm-, nc-rp-rp4_stale_at_once.log). On fb9299eee227 it HOLDS only at 'a stale registration was removed'
    # (logs/nc-rpb-...), the assertion the unmutated scenario also failed when its 'held' holder (sleep 120) exited
    # midway; slice-fails (bf91a58) made the holder live to the end, and worktree_reaper_timer then passes with the
    # 2 * reap_interval age rule disabled. The rule and the scenario stay. Text was: 'rp4_stale_at_once': ('worktree.py', "            if e is None or age <= 2 * self.reap_interval:\n", "            if e is None:\n", ['worktree_reaper_timer']),
    'rp5_git_not_hardened': ('worktree.py', "        if args.cmd == 'reap':\n            harden_git_for_reaper()\n", "", ['worktree_reaper_timer']),
    # R5: the service's in-use record, not the clients' registry.json, decides gc roots.
    'r5_gc_trusts_registry': ('worktree.py', "                keep = {e['chain'] for e in inuse.values() if e.get('chain')}", "                keep = {e['chain'] for e in self.registry().values()}", ['r5_inuse_record_authority']),
    'r5_inuse_kept_on_remove': ('worktree.py', "            self.inuse_drop(args.name)\n", "", ['r5_inuse_record_authority']),
    'r5_inuse_not_rebuilt_at_start': ('worktree.py', "            self.reconcile()\n", "", ['r5_inuse_record_authority']),
    'r5_gc_ignores_unattributed': ('worktree.py', "                          for mp in self.unattributed(inuse or {}, mounts)]", "                          for mp in []]", ['r5_inuse_record_authority']),
    'r5_scan_own_process_only': ('worktree.go', "\t\tif _, err := strconv.Atoi(pid); err != nil {\n\t\t\tcontinue\n\t\t}\n\t\tif cmdline", "\t\tif pid != strconv.Itoa(os.Getpid()) {\n\t\t\tcontinue\n\t\t}\n\t\tif cmdline", ['r5_inuse_record_authority']),
    'r5_reaper_keeps_lost': ('worktree.py', "            out += self.unregister_lost(apply)\n", "", ['r5_stale_registration_unpins']),
    # Slice removesafe (red-team 3, 4, 5, 7, 11).
    'rs_global_prune': ('worktree.py', '        refs = self.keep_unsaved_head(name, admin)\n        if admin is not None:\n            # R4 (slice r4-none)', "        refs = self.keep_unsaved_head(name, admin)\n        self.git('worktree', 'unlock', wt, check=False)\n        self.git('worktree', 'prune')\n        if False:\n            # R4 (slice r4-none)", ['removesafe_parallel_prune']),
    # rs_refs_after_unregister, rs_global_prune re-pointed by integrate-g10: slice-r4-none (9c84e24) replaced unregister's
    # shutil.rmtree(admin) with a rename aside plus rmtree; same mutations on the new text.
    'rs_refs_after_unregister': ('worktree.py', '        refs = self.keep_unsaved_head(name, admin)\n        if admin is not None:\n            # R4 (slice r4-none)', '        refs = []\n        if admin is not None:\n            # R4 (slice r4-none)', ['removesafe_parallel_prune', 'removesafe_lost_refs_every_path']),
    'rs_no_worktree_refs': ('worktree.py', "        cands += g('for-each-ref', '--format=%(objectname)', *[p.rstrip('/') for p in own]).split()\n", "", ['removesafe_lost_refs_every_path', 'removesafe_lost_refs_reftable']),
    'rs_trash_not_work': ('worktree.py', "            work = self.trash_work_at(os.path.join(aside, 'trash'))", "            work = ''", ['removesafe_trash_is_work']),
    'rs_no_freeze': ('worktree.py', "            try:\n                self.remove_frozen(name, 'manual')\n            finally:\n                os.remove(journal)\n            return\n", "", ['removesafe_frozen_decision']),
    # Integration: removesafe's holders_any_ns is replaced by holders' in_use (one check, any namespace).
    'rs_foreign_ns_ignored': ('worktree.py', '            held = self.in_use(wt, upper, dev, grace=1.0)\n            if held:', '            held = []\n            if held:', ['removesafe_frozen_decision']),
    'rs_repo_unchecked': ('worktree.py', "        if recorded and os.path.realpath(recorded) != os.path.realpath(self.repo):", "        if False:", ['removesafe_recorded_repo']),
    'rs_lock_reason_unchecked': ('worktree.py', "        if meta is None and admin is not None and self.lock_reason(wt) != LOCK_REASON:", "        if False:", ['removesafe_recorded_repo']),
    'rs_watcher_no_restore': ('worktree.py', "                out += self.restore_reaping()\n                out += self.restore_discarding()\n                out += self.restore_undeleting()\n                out += self.settle()\n                out += self.sweep_uppers()\n            for name in self.names():\n                if only is not None", "                pass\n                out += self.restore_discarding()\n                out += self.restore_undeleting()\n                out += self.settle()\n                out += self.sweep_uppers()\n            for name in self.names():\n                if only is not None", ['removesafe_frozen_decision']),
    'rs_reflog_first_old_ignored': ('worktree.py', "                if logged:\n                    cands += g('rev-parse'", "                if False:\n                    cands += g('rev-parse'", ['removesafe_lost_refs_reftable']),
    # redteam-concurrency finding 3: a process USING the worktree in any mount namespace blocks deleting its upper.
    'holders_remove_unchecked': ('worktree.py', '            held = self.in_use(wt, upper, dev, grace=1.0)\n            if held:', '            held = self.in_use(wt, upper, dev, grace=1.0)\n            if False:', ['holders_cross_ns']),
    'holders_own_ns_only': ('worktree_holders.py', "            roots = roots_of[ns] + ([wt] if ns == own else [])", "            roots = ([wt] if ns == own else [])", ['holders_cross_ns']),
    'holders_maps_ignored': ('worktree_holders.py', "            with open(f'{base}/maps') as f:\n                links += [l.split(None, 5)[5].rstrip('\\n') for l in f if len(l.split(None, 5)) == 6]\n", "", ['holders_cross_ns']),
    'holders_idle_daemon_kept': ('worktree.py', '                signal.pidfd_send_signal(pidfd, signal.SIGTERM)\n', '                pass\n', ['holders_cross_ns']),
    'holders_reap_unchecked': ('worktree.py', "            raise WtError(f'not removed: in use by {\", \".join(held)}')\n        if was_mounted:", "            pass\n        if was_mounted:", ['holders_cross_ns']),
    'holders_unimport_unchecked': ('worktree.py', "            held = self.in_use(wt, self.upper_dir(name), dev)\n            if held:", "            held = self.in_use(wt, self.upper_dir(name), dev)\n            if False:", ['holders_cross_ns']),
    'holders_delete_lazy': ('worktree.py', '                p = self.unmount_retrying(wt, upper_dir, dev)\n                if p.returncode:', "                p = subprocess.run(['fusermount3', '-u', '-z', wt], capture_output=True, text=True)\n                if p.returncode:", ['holders_cross_ns']),
    'holders_busy_lock_ignored': ('worktree_holders.py', '    if not found and _busy(lockfile, mode):', '    if False:', ['holders_other_uid_mmap']),
    'holders_finish_upper_unchecked': ('worktree.py', '        held = self.upper_busy(upper_dir)  # recover reaches here too (finding 3)\n        if held:', '        held = self.upper_busy(upper_dir)  # recover reaches here too (finding 3)\n        if False:', ['holders_upper_on_recover']),
    'holders_rollback_upper_unchecked': ('worktree.py', "            held = self.in_use(mp, self.upper_dir(name), dev)\n            if held:\n                raise Refusal(f'{name}: the new upper", "            held = self.in_use(mp, self.upper_dir(name), dev)\n            if False:\n                raise Refusal(f'{name}: the new upper", ['holders_upper_on_recover']),
    'holders_fork_busy_never_taken': ('third_party/fuse-overlayfs/src/overlay.rs', '                if let Err(e) = crate::sys::fs::ofd_setlk(fd.as_raw_fd(), libc::F_WRLCK) {', '                if let Err(e) = Ok::<(), crate::error::FsError>(()) {', ['holders_other_uid_mmap', 'holders_lockfile_service_owned']),
    'holders_busy_by_flock': ('worktree_holders.py', "        busy = _ofd_locked(lockfile + '.busy')\n        if mode == 'any' and busy is False:", "        busy = _held(lockfile + '.busy', fcntl.LOCK_EX)\n        if mode == 'any' and busy is False:", ['holders_lockfile_service_owned']),
    'holders_lockdir_group_writable': ('worktree.py', '        os.chmod(d, 0o2710)', '        os.chmod(d, 0o2770)', ['holders_lockfile_service_owned']),
    'holders_lockfile_in_upper': ('worktree.py', "        path = os.path.join(self.info['layers'], 'locks', f'{os.getuid()}-{os.path.basename(upper_dir)}.lock')", "        path = os.path.join(upper_dir, 'mount.lock')\n        self.svc('info')", ['holders_lockfile_service_owned']),
    'git_refs_not_passed': ('worktree.py', '                 lockfile=self.lockfile_for(upper_dir), git_refs=self.git_refs(),\n                 max_upper=self.upper_cap(upper_dir))', '                 lockfile=self.lockfile_for(upper_dir),\n                 max_upper=self.upper_cap(upper_dir))', ['worktree_git_refs_branch_switch']),
    # Slice gitstate: engine-owned git state, restore, orphan-discard and unregister refusals.
    'gs_create_no_sync': ('worktree.py', "        try:\n            self.sync_engine_refs(name, wt)\n        except WtError as e:\n            # Never fails the create", "        try:\n            pass\n        except WtError as e:\n            # Never fails the create", ['review_gs_restore_admin_deleted']),
    'gs_no_periodic_sync': ('worktree.py', "        refs = self.sync_engine_refs(name, wt)\n        return {'name': name, 'gitstate'", "        refs = None\n        return {'name': name, 'gitstate'", ['review_gs_restore_admin_deleted']),
    'gs_state_overwritten': ('worktree.py', "                run_git(repo, 'update-ref', added, commit, '0' * len(commit))", "                run_git(repo, 'update-ref', '-d', f'{base}/states/{seq - 1:012d}') if seq > 1 else None\n                run_git(repo, 'update-ref', added, commit)", ['review_gs_private_repo']),
    'gs_restore_no_worktree_refs': ('worktree.py', "            if leaf.startswith('refs/worktree/'):\n                run_git(self.repo, *gd, 'update-ref', leaf, oid)", "            if False:\n                run_git(self.repo, *gd, 'update-ref', leaf, oid)", ['review_gs_restore_admin_deleted']),
    'gs_restore_no_branch': ('worktree.py', "            f.write(f'ref: {branch}\\n' if branch else f'{head}\\n')", "            f.write(f'{head}\\n')", ['review_gs_restore_admin_deleted']),
    'gs_restore_lost_unreported': ('worktree.py', "            lost = [c for c in cands if c in unreached]", "            lost = []", ['review_gs_restore_admin_deleted', 'review_gs_currency']),
    'gs_orphan_discard_unchecked': ('worktree.py', "        if mounts or held:\n            raise Refusal(f'orphan {orphan} is in use", "        if False:\n            raise Refusal(f'orphan {orphan} is in use", ['review_gs_orphan_discard_in_use']),
    'gs_orphan_discard_not_held_checked': ('worktree.py', '        held = self.upper_busy(path)\n', '        held = []\n', ['review_gs_orphan_discard_in_use']),
    'gs_unregister_unchecked': ('worktree.py', "        if f'{self.uid}/{args.name}' in self.registry() and mount_lock_held(base, wt):", "        if False:", ['review_gs_unregister_mounted']),
    'gs_no_mount_lockfile': ('worktree.py', 'lockfile=self.lockfile_for(upper_dir), git_refs=self.git_refs(),\n                 max_upper=self.upper_cap(upper_dir))', 'lockfile=None, git_refs=self.git_refs(),\n                 max_upper=self.upper_cap(upper_dir))', ['review_gs_unregister_mounted']),
    'gs_reserved_components_allowed': ('worktree.py', "c.startswith('.') or c in ENGINE_LEAVES for c in name.split('/')", "c.startswith('.') for c in name.split('/')", ['review_gs_engine_ref_names']),
    'gs_reserved_markers_allowed': ('worktree.py', "    elif any(m in name for m in RESERVED_INFIXES) or name.endswith(RESERVED_SUFFIXES):", "    elif False:", ['review_gs_engine_ref_names']),
    # glm review of slice gitstate (G-1 .. G-5).
    'gs_lost_scope_whole_repo': ('worktree.py', "                 if OID_RE.match(c)]\n        lost = []", "                 if OID_RE.match(c)]\n        cands += [l.split()[2] for l in self.git('fsck', '--unreachable', '--no-reflogs', '--no-progress', check=False).splitlines() if l.startswith('unreachable commit ')]\n        lost = []", ['review_gs_currency']),
    'gs_moved_branches_unreported': ('worktree.py', "                if after and tip:", "                if False:", ['review_gs_currency']),
    'gs_gitstate_any_name': ('worktree.py', "        self.registered_here(args.name, 'gitstate')\n", "", ['review_gs_private_repo']),
    'gs_refs_in_canonical': ('worktree.py', "            repo = self.private_repo()\n            if pack:", "            repo = self.repo\n            if pack:", ['review_gs_private_repo']),
    'gs_pointer_trusted': ('worktree.py', "        if named != target:", "        if False:", ['review_gs_pointer_untrusted']),
    'gs_foreign_admin_taken': ('worktree.py', "            if owner not in (None, os.path.join(wt, '.git')):", "            if False:", ['review_gs_pointer_untrusted']),
    'fork_lockfile_ignored': ('third_party/fuse-overlayfs/src/main.rs', "            Ok(fd) => std::mem::forget(fd),", "            Ok(fd) => drop(fd),", ['review_gs_unregister_mounted']),
    # Independent review of slice gitstate (GS-A .. GS-G).
    'gs_advice_discard': ('worktree.py', "            info = self.engine_info(name)\n            if info:", "            info = None\n            if info:", ['review_gs_admin_gone_advice']),
    'gs_recover_no_restore': ('worktree.py', "            if self.engine_info(name):\n                # gpt GS-A", "            if False:\n                # gpt GS-A", ['review_gs_admin_gone_advice']),
    'gs_discard_drops_engine_commits': ('worktree.py', '            state, _, _ = self.engine_read(name)\n            cands = (', '            state = None\n            cands = (', ['review_gs_admin_gone_advice']),
    'gs_missing_lockfile_free': ('worktree.py', "    if fd is None:\n        return bool(mounted_anywhere(mountpoint))", "    if fd is None:\n        return False", ['review_gs_lock_robust']),
    'gs_client_owned_lockfile': ('worktree.py', "        path = os.path.join(self.info['layers'], 'locks', f'{os.getuid()}-{os.path.basename(upper_dir)}.lock')", "        path = os.path.join(upper_dir, 'mount.lock')", ['review_gs_unregister_mounted']),
    'gs_lockfile_blocking_open': ('worktree.py', "    flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC\n", "    flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC\n", ['review_gs_lock_robust']),
    'gs_gitstate_under_chain_lock': ('worktree.py', "        pack = self.read_bounded(sys.stdin.buffer, self.shadow_max_bytes, 'gitstate: the pack')\n        fd = self.private_lock()", "        pack = self.read_bounded(sys.stdin.buffer, self.shadow_max_bytes, 'gitstate: the pack')\n        os.close(self.lock())\n        fd = self.private_lock()", ['review_gs_watcher_cheap']),
    'gs_shadow_no_cap': ('worktree.py', "            while size > self.shadow_max_bytes:", "            while False:", ['review_gs_shadow_bounded']),
    'gs_purge_keeps_shadow': ('compose.go', "\t\t\tcfg.shadowRepo(name), cfg.shadowRepo(name) + \".lock\"}", "\t\t}", ['review_gs_shadow_bounded']),
    'gs_pack_read_first': ('worktree.py', "        self.registered_here(args.name, 'gitstate')\n        pack = self.read_bounded(", "        pack0 = sys.stdin.buffer.read()\n        self.registered_here(args.name, 'gitstate')\n        pack = pack0 or self.read_bounded(", ['review_gs_private_repo']),
    'gs_create_fails_on_sync': ('worktree.py', "            print(f'worktree: engine state of {name} not recorded yet ({e}); the next `worktree gitstate` sends it',\n                  file=sys.stderr)", "            raise", ['review_gs_create_sync_fails']),
    # Owner follow-up: engine-copy entries listed with pid and time; restore --at.
    'gs_restore_at_ignored': ('worktree.py', "            if args.at:\n                picked", "            if False:\n                picked", ['review_gs_restore_at']),
    'gs_entries_not_listed': ('worktree.py', "        if info:\n            rec['engine_copy'], rec['engine_entries'] = self.engine_copy(info)", "        if False:\n            rec['engine_copy'], rec['engine_entries'] = self.engine_copy(info)", ['review_gs_restore_at']),
    'gs_entry_pid_not_recorded': ('worktree.py', "'uid': self.uid, 'pid': str(self.peer_pid or ''), 'refs'", "'uid': self.uid, 'refs'", ['review_gs_restore_at']),
    # Red-team 9 (trash bound): never silent, tracked changed files never evicted, one accounting, versions.
    'trash_expiry_not_reported': ('worktree.py', "            fh.write(json.dumps({'expired': stamp, 'bytes': before - file_bytes(entry)}) + '\\n')", "            pass", ['review_trash_c_expiry_accounted']),
    'trash_version_ignored': ('worktree.py', "            if older[rel] < version:", "            if False:", ['review_trash_d_undelete_version']),
    'trash_bytes_not_reported': ('worktree.py', '                if apply and not name_problem(name):\n                    self.report_trash(name)  # a legacy name is refused by the service\n', '', ['review_trash_e_bytes_reported']),
    # Trash review round 2 (TR-1..TR-4, (b)).
    'b_order_by_clock': ('worktree.py', "            tail = stamp.split('-', 1)[1] if '-' in stamp else ''", "            tail = stamp.split('-', 1)[0]", ['review_trash_g_order_and_seen']),
    'tr4_seen_unvalidated': ('worktree.py', "        if not 0 <= n <= fs.f_blocks * fs.f_frsize:", "        if False:", ['review_trash_g_order_and_seen']),
    # Trash under the fork's content rule (fork 0b11d53a8dab): only entries whose content is in git are evicted.
    'trash_evict_precious': ('third_party/fuse-overlayfs/src/overlay.rs', "            .filter(|(_, e)| e.class == Some(TrashClass::InGit))", "            .filter(|(_, e)| e.class.is_some())", ['review_trash_b_tracked_kept', 'review_e1_trash']),
    'trash_evict_newest_first': ('third_party/fuse-overlayfs/src/overlay.rs', "            .min_by(|a, b| stamp_order(a.0, b.0))", "            .max_by(|a, b| stamp_order(a.0, b.0))", ['review_e1_trash']),
    'trash_oversize_dropped_silently': ('third_party/fuse-overlayfs/src/overlay.rs', "                    trash_log_refused(trash, &plan.rel, plan.size, max, &kept);\n                    drop(guard);\n                    // Content may have been committed since: check again.\n                    self.trash_wake(true);\n                    return Err(libc::ENOSPC);", "                    drop(guard);\n                    return Ok(Staged { plan, stamp: None });", ['review_trash_a_oversize_refused']),
    'trash_lone_oversize_refused': ('third_party/fuse-overlayfs/src/overlay.rs', "|k: &TrashHolding| k.fixed_bytes() + plan.size <= max || k.fixed_count() == 0;", "|k: &TrashHolding| k.fixed_bytes() + plan.size <= max;", ['review_e1_trash']),
    'trash_expiry_not_consumed': ('third_party/fuse-overlayfs/src/overlay.rs', "            trash_consume_expired(trash, entries);\n", "", ['review_trash_c_expiry_accounted']),
    'trash_refusal_forwarded_as_eviction': ('worktree.py', "            if 'evicted' not in ev:\n", "            if False:\n", ['review_e1_trash']),
    # R4 daemon slice: kill points of writeStoreID, down -purge, writeAtomic finished by the automatic passes.
    'r4d_store_id_unfinished': ('storeloss.go', "\tif err := finishStoreID(cfg); err != nil {\n\t\treturn err\n\t}\n", "", ['review_r4_daemon_kill_points']),
    'r4d_purge_not_journaled': ('compose.go', "\t\tif err := writePurgeJournal(cfg, name, paths); err != nil {", "\t\tif err := error(nil); err != nil {", ['review_r4_daemon_kill_points']),
    # r4d_purge_not_finished, r4d_git_locks_kept re-pointed by integrate-g10: slice-r4-none added finishArchives and
    # sweepIncoming (2783b6b, fec4450) beside the calls they remove; same mutations on the new text.
    'r4d_purge_not_finished': ('journal.go', "\tfinishPurges(cfg)\n\tfinishArchives(cfg)\n", "\tfinishArchives(cfg)\n", ['review_r4_daemon_kill_points', 'review_r4_maintenance_round']),
    'r4d_atomic_temps_kept': ('journal.go', "\tsweepAtomicTemps(cfg)\n\tsweepGitLocks(cfg)\n", "\tsweepGitLocks(cfg)\n", ['review_r4_daemon_kill_points', 'review_r4_store_kill_points']),
    'r4d_round_not_periodic': ('daemon.go', "\t\t\t\tsweepExecDirs(cfg)\n\t\t\t\trecoveryPass(ctx, cfg)", "\t\t\t\tsweepExecDirs(cfg)", ['review_r4_maintenance_round']),
    'r4d_purge_round_unlocked': ('journal.go', "\tlock, err := upLock(cfg, name, \"finishing a purge\")\n\tif err != nil {\n\t\treturn err\n\t}\n\tdefer lock.Close()\n", "", ['review_r4_maintenance_round']),
    'r4d_up_not_rolled_back': ('journal.go', "\tfinishUps(ctx, cfg)\n\tfinishReleases", "\tfinishReleases", ['review_r4_project_kill_points']),
    'r4d_up_not_journaled': ('compose.go', "\t\tjournal, jerr := beginUpJournal(cfg, spec.Project)", "\t\tjournal, jerr := (*os.File)(nil), error(nil)", ['review_r4_project_kill_points']),
    'r4d_release_not_finished': ('journal.go', "\tfinishReleases(ctx, cfg)\n", "", ['review_r4_project_kill_points']),
    'r4d_train_not_reconciled': ('journal.go', "\treconcileTrains(cfg)\n", "", ['review_r4_project_kill_points']),
    'r4d_pins_not_finished': ('journal.go', "\tfinishPinCollections(cfg)\n", "", ['review_r4_pins_kill_points']),
    'r4d_pins_marker_ignored': ('modules.go', "\t\tchanged := merr == nil\n", "\t\tchanged := merr == nil && false\n", ['review_r4_pins_kill_points']),
    'r4d_rejections_kept': ('journal.go', "\tsweepRejections(cfg)\n", "", ['review_r4_rejection_and_log_kill_points']),
    'r4d_log_rotation_reshifts': ('ops.go', "\t\tgap := cfg.LogKeep\n\t\tfor i := 1; i < cfg.LogKeep; i++ {", "\t\tgap := cfg.LogKeep\n\t\tfor i := 1; i < 0; i++ {", ['review_r4_rejection_and_log_kill_points']),
    'r4d_queues_not_scanned': ('journal.go', "\tscanQueues(cfg)\n", "", ['review_r4_store_kill_points']),
    'r4d_mount_points_kept': ('journal.go', "\tsweepMountPoints(cfg)\n", "", ['review_r4_store_kill_points']),
    'r4d_git_locks_kept': ('journal.go', "\tsweepGitLocks(cfg)\n\tsweepIncoming(cfg)\n", "\tsweepIncoming(cfg)\n", ['review_r4_stale_git_locks']),
    'r4d_git_lock_age_ignored': ('journal.go', "var gitLockAge = time.Hour", "var gitLockAge = time.Duration(0)", ['review_r4_stale_git_locks']),
    'r4d_existing_up_not_finished': ('journal.go', "\t\t\tif err := finishExistingUp(ctx, cfg, name); err != nil {", "\t\t\tif err := error(nil); err != nil {", ['review_r4_existing_up_kill_points']),
    'r4d_down_keeps_killed_up': ('compose.go', "\tdropKilledUp(cfg, name)\n", "", ['review_r4_existing_up_kill_points']),
    # R4 client lifecycle (slice r4-client): each automatic recovery of a killed create, remove,
    # rechain, undelete, reaper view, import, unimport and reclaim, and the journal-points export.
    'r4c_no_settle': ('worktree.py', '        for name in self.unsettled():\n', '        for name in []:\n', ['review_r4_client_kill_points', 'review_r4_import_kill_points']),
    'r4c_create_not_undone': ('worktree.py', "                self.undo_create(name)\n                out.append('create undone')", "                out.append('create undone')", ['review_r4_client_kill_points']),
    'r4c_remove_not_completed': ('worktree.py', "        self.finish_remove(name)\n        self.audit('remove', name=name, discard=j.get('discard'), settled=True)", "        self.audit('remove', name=name, discard=j.get('discard'), settled=True)", ['review_r4_client_kill_points']),
    'r4c_remove_ignores_late_work': ('worktree.py', '            if work:\n                admin, locked = self.registration(wt)', '            if False:\n                admin, locked = self.registration(wt)', ['review_r4_client_kill_points']),
    'r4c_rechain_no_forward': ('worktree.py', "        if m is not None and (j['phase'] == 'switching' or served_new):", "        if False:", ['review_r4_client_kill_points']),
    'r4c_rechain_remounted_rolled_back': ('worktree.py', "        if m is not None and (j['phase'] == 'switching' or served_new):", "        if m is not None and j['phase'] == 'switching':", ['review_r4_client_kill_points']),
    'r4c_undelete_not_completed': ('worktree.py', "                    self.copy_rest(j['src'], out, offset)\n", '                    os.close(out)\n', ['review_r4_client_kill_points']),
    'r4c_reap_view_kept': ('worktree.py', '            # its private read-only view of the aside still stands.\n            self.detach_and_wait(view)', '            pass', ['review_r4_client_kill_points']),
    'r4c_import_not_settled': ('worktree.py', '                    out.append(self.recover_import(name))\n', '                    pass\n', ['review_r4_import_kill_points']),
    'r4c_unimport_rechecks_moved_upper': ('worktree.py', "        if j['phase'] == 'unimport-mounting':\n", '        if False:\n', ['review_r4_import_kill_points']),
    'r4c_reclaim_not_marked': ('worktree.py', "            if not j.get('reclaiming'):\n", '            if False:\n', ['review_r4_import_kill_points']),
    # r4c_points_not_exported re-pointed by integrate-g10: slice-r4-none (3d53722) names Client.drop_trash_entry for trash-expiring.
    'r4c_points_not_exported': ('journalpoints.go', '\t{"trash", []string{"worktree.py:Client.drop_trash_entry"}, []string{"trash-expiring"}},\n', '', ['review_r4_client_kill_points']),
    # R4 client, second round: settle killed in its own recovery, git-unreadable and held removes, orphan discard, fuse self-test.
    'r4c_status_failure_is_clean': ('worktree.py', "                    raise WtError(f'remove of {name} waits: its worktree could not be checked for work ({e})') from None\n", "                    work = ''\n", ['review_r4_client_settle_kills']),
    'r4c_holder_ignored': ('worktree.py', "            work = self.in_use(wt, upper, dev)\n            if not work and not j.get('discard'):", "            work = []\n            if not work and not j.get('discard'):", ['review_r4_client_settle_kills']),
    'r4c_orphan_discard_not_finished': ('worktree.py', "        if j['phase'] == 'discarding':\n", '        if False:\n', ['review_r4_client_settle_kills']),
    'r4c_orphan_listed_while_discarding': ('worktree.py', '                      and not self.discarding(os.path.join(self.uppers, n)))', '                      )', ['review_r4_client_settle_kills']),
    'r4c_selftest_not_swept': ('worktree.py', '        done = self.sweep_selftests()\n', '        done = []\n', ['review_r4_client_settle_kills']),
    'r4c_stray_rollback_not_settled': ('worktree.py', '                    out.append(self.recover_import(name))\n', '                    pass\n', ['review_r4_client_settle_kills']),
    # Restores per project, supervised, bounded, cancelled by up (slice restore).
    'rst_restores_serial': ('storeloss.go', "		err := superviseRestore(rctx, cfg, name)", "		for blocked := true; blocked; time.Sleep(50 * time.Millisecond) {\n			restorer.Lock()\n			blocked = false\n			for n, o := range restorer.state {\n				blocked = blocked || (n < name && o.running)\n			}\n			restorer.Unlock()\n		}\n		err := superviseRestore(rctx, cfg, name)", ['review_r7_restore_independent', 'review_r7_restore_lifecycle']),
    'rst_no_deadline': ('storeloss.go', "	tctx, cancel := context.WithTimeout(ctx, cfg.restoreTimeout())", "	tctx, cancel := context.WithCancel(ctx)", ['review_r7_restore_independent']),
    'rst_outlives_daemon': ('storeloss.go', "	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true, Pdeathsig: syscall.SIGKILL}", "	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}", ['review_r7_restore_independent']),
    'rst_seed_not_stopped': ('storeloss.go', "	case <-ctx.Done():\n		_ = cmd.Process.Kill()", "	case <-make(chan struct{}):\n		_ = cmd.Process.Kill()", ['review_r7_restore_independent']),
    'rst_up_no_takeover': ('daemon.go', "			takeOverRestore(name)\n", "", ['review_r7_restore_independent']),
    # R7 (slice recreate): create NAME after a store loss clears the stale registration, keeping its commits.
    'r7_recreate_no_clear': ('worktree.py', '        self.recreated = self.clear_lost_registration(name, wt)\n', '        self.recreated = None\n', ['review_r7_recreate_after_loss']),
    'r7_recreate_no_keep': ('worktree.py', "            kept = self.unregister(name, wt)\n", "            kept = []\n            shutil.rmtree(admin)\n", ['review_r7_recreate_after_loss']),
    'r7_lost_no_worktree_refs': ('worktree.py', "        own = ('refs/worktree/', 'refs/bisect/', 'refs/rewritten/')", "        own = ('refs/bisect/', 'refs/rewritten/')", ['review_r7_recreate_after_loss']),
    # Slice discard (R3, R4, R6): remove --discard parks instead of deleting.
    'discard_deletes': ('worktree.py', "            self.discard_park(name, wt, upper, self.meta(name), state or 'settled', legacy)\n", "            pass\n", ['review_discard_parks', 'review_discard_undelete']),
    'discard_parked_open': ('worktree.py', "            os.chmod(dest, 0o700)  # readable only by its owner while parked", "            pass", ['review_discard_unreachable']),
    'discard_index_not_restored': ('worktree.py', "            if admin and os.path.isdir(saved):", "            if False:", ['review_discard_undelete']),
    'discard_expiry_before_sweep': ('worktree.py', "            if last_sweep <= expiry:", "            if False:", ['review_discard_expiry']),
    'discard_never_expires': ('worktree.py', "            if time.time() < expiry:\n                continue", "            if True:\n                continue", ['review_discard_expiry']),
    'discard_not_resumed': ('worktree.py', "        out = []\n        reaper = self.reaper_lock() if apply else None\n        try:\n            if apply:\n                out += self.restore_reaping()\n                out += self.restore_discarding()\n", "        out = []\n        reaper = self.reaper_lock() if apply else None\n        try:\n            if apply:\n                out += self.restore_reaping()\n", ['review_discard_killed']),
    # The full pass (reap --apply) resumes a killed discard as well.
    'discard_not_resumed_full_pass': ('worktree.py', "24)\n        reaper = self.reaper_lock() if apply else None\n        try:\n            if apply:\n                out += self.restore_reaping()\n                out += self.restore_discarding()\n", "24)\n        reaper = self.reaper_lock() if apply else None\n        try:\n            if apply:\n                out += self.restore_reaping()\n", ['review_discard_killed']),
    'discard_not_counted': ('status.go', "\t\tst.DiscardedBytes, st.DiscardedRecords = n, recs", "\t\tst.DiscardedBytes, st.DiscardedRecords = n-n, recs", ['review_discard_parks']),
    # Slice discard, gaps D-1 and D-4: journaled undelete --discarded, selectable entry.
    'undelete_not_rolled_back': ('worktree.py', "                    self.undelete_rollback(j)\n                    what =", "                    pass\n                    what =", ['review_discard_undelete_killed']),
    'undelete_rollback_keeps_new_git': ('worktree.py', "            if os.path.lexists(aside):\n                if os.path.lexists(top):", "            if False:\n                if os.path.lexists(top):", ['review_discard_undelete_killed']),
    'create_ignores_pending_undelete': ('worktree.py', "        if pending:\n            raise Refusal(", "        if False:\n            raise Refusal(", ['review_discard_undelete_killed']),
    'discarded_stamp_ignored': ('worktree.py', "        if stamp:\n            cands = ", "        if False:\n            cands = ", ['review_discard_select']),
    # Slice durable: core.fsync of engine repositories, flushed publication, B9 usrquota precondition.
    'dur_canonical_no_fsync': ('compose.go', '\t\t{"-C", staging, "config", "core.fsync", gitFsync},\n', '', ['review_b9_git_fsync']),
    'dur_no_ref_flush': ('overlay-land.sh', '            sync -- "$reffile" "$(dirname -- "$reffile")" || {', '            true || {', ['review_b9_git_fsync']),
    'dur_not_enforced': ('storeloss.go', '\tenforceGitFsync(cfg)\n', '', ['review_b9_git_fsync']),
    'dur_status_silent': ('status.go', 'p.ReposWithoutFsync = reposWithoutFsync(cfg)', 'p.ReposWithoutFsync = nil', ['review_b9_git_fsync']),
    'dur_covers_lax': ('durable.go', '\treturn set["reference"] && set["loose-object"] && set["pack"]', '\treturn true', ['review_b9_git_fsync']),
    'quota_mount_unchecked': ('durable.go', '\tif enabled {\n\t\treturn nil\n\t}\n\tline, err := fstabWithQuota(path)', '\tif enabled || true {\n\t\treturn nil\n\t}\n\tline, err := fstabWithQuota(path)', ['review_b9_quota_mount_precondition']),
    'quota_unit_no_check': ('deploy/overlayfs-pipeline.service', 'ExecStartPre=@PREFIX@/current/build-snapshotter check-quota-mount @QUOTAFS@\n', '', ['review_b9_quota_mount_precondition']),
    'quota_provision_no_check': ('deploy/provision.sh', 'if [[ ,$mountopts, != *,usrquota,* ]]; then', 'if false; then', ['review_b9_quota_mount_precondition']),
    'quota_status_silent': ('durable.go', '\tif !enabled {\n\t\treturn fmt.Sprintf("not enforced, %s has no usrquota", target)', '\tif !enabled && false {\n\t\treturn fmt.Sprintf("not enforced, %s has no usrquota", target)', ['review_b9_quota_mount_precondition']),
    'dur_mirror_no_fsync': ('modules.go', '\t\t\t\t{"-C", mirror, "config", "core.fsync", gitFsync},\n', '', ['review_b9_mirror_fsync']),
    'r5_lost_not_recorded': ('worktree.go', "\t\t\tif err := recordWorktreeLost(cfg, name, uid, wtName); err != nil {", "\t\t\tif err := error(nil); err != nil {", ['r5_stale_registration_unpins']),
    # R8 shadow snapshots.
    'shadow_no_recheck': ('worktree.py', "            if key == (st2.st_size, st2.st_mtime_ns, st2.st_ctime_ns, st2.st_ino, st2.st_mode) and copied == st2.st_size:", "            if True:", ['shadow_file_written_during_snapshot']),
    'shadow_no_deletions': ('worktree.py', "info = [f'0 {\"0\" * 40}\\t{p}' for p in drop] + entries", "info = entries", ['shadow_survives_store_loss']),
    'shadow_keeps_ignored': ('worktree.py', "        todo = [x for x in files if x not in ignored]", "        todo = list(files)", ['shadow_survives_store_loss']),
    'shadow_no_push': ('worktree.py', "        for remote in self.git('remote').split():", "        for remote in []:", ['shadow_survives_store_loss']),
    'shadow_not_periodic': ('worktree.py', "\n                                    ('shadow', 'shadow --all', mounts_interval),", "", ['shadow_survives_store_loss']),
    'restore_no_refusal': ('worktree.py', "        if not hdr.get('commit'):\n            # The engine refs rebuild", "        if False:\n            # The engine refs rebuild", ['shadow_restore_refused_without_snapshot']),
    'restore_keeps_deleted': ('worktree.py', "                if os.path.lexists(full):\n                    os.unlink(full)\n                removed += 1", "                removed += 1", ['shadow_survives_store_loss']),
    # R8 review SH-1..SH-4 and the private repository.
    'shadow_data_unchecked': ('worktree.py', "                if not (isinstance(d, int) and 0 <= d < 1 << 30):\n                    return f'data", "                if False:\n                    return f'data", ['shadow_manifest_confined']),
    'shadow_vanished_fatal': ('worktree.py', "            except FileNotFoundError:\n                return {'vanished': True}", "            except KeyError:\n                return {'vanished': True}", ['shadow_vanished_nested_and_gitlink']),
    'shadow_no_gitlink_skip': ('worktree.py', "                if '/'.join(parts[:i]) in links:", "                if False:", ['shadow_vanished_nested_and_gitlink']),
    'shadow_no_nested_skip': ('worktree.py', "            if '.git' in parts:\n                return 'nested", "            if False:\n                return 'nested", ['shadow_vanished_nested_and_gitlink']),
    'shadow_index_lost': ('worktree.py', "        if index:\n            self.git('update-index', '-z', '--add', '--index-info'", "        if False:\n            self.git('update-index', '-z', '--add', '--index-info'", ['shadow_restore_index_and_modes']),
    'shadow_modes_lost': ('worktree.py', "int(modes[path], 8) if path in modes else ", "", ['shadow_restore_index_and_modes']),
    'shadow_always_commits': ('worktree.py', "            if same:\n                rec.update(commit=prev, unchanged=True)", "            if False:\n                rec.update(commit=prev, unchanged=True)", ['shadow_unchanged_no_commit']),
    'shadow_not_fast_forward': ('worktree.py', "*(['-p', prev] if prev else [])", "*([])", ['shadow_unchanged_no_commit']),
    'shadow_in_canonical': ('worktree.py', "        repo = self.private_repo()\n        ref = shadow_ref(self.uid, name)", "        repo = self.repo\n        ref = shadow_ref(self.uid, name)", ['shadow_survives_store_loss']),
    # R8 re-review SH-5, SH-6.
    'shadow_link_uncharged': ('worktree.py', "                            charge(rel, len(target))\n", "", ['shadow_manifest_confined']),
    'shadow_entry_unvalidated': ('worktree.py', "                    if why:\n                        self.shadow_refuse(name, f'manifest {kind} entry", "                    if False:\n                        self.shadow_refuse(name, f'manifest {kind} entry", ['shadow_manifest_confined']),
    # Ruling 2026-12-08: restore says which source it used.
    'restore_source_unsaid': ('worktree.py', "        rec['restored_from'] = f'engine refs, as of {rec.get(\"as_of\")}'\n", "", ['shadow_restore_says_engine_refs']),
    # Verify hook from the published line at the base, never from the candidate's tree.
    'vh_hook_from_candidate': ('overlay-land.sh', 'PIPELINE_CANDIDATE=$candidate "./$run" "$@" &', 'PIPELINE_CANDIDATE=$candidate "./$verify" "$@" &', ['train_verify_hook_forged', 'train_verify_hook_change_after_publish']),
    'vh_executed_hash_not_audited': ('train.go', '\t\t\texecuted, proposed := verifyHooks(base, candidate)\n\t\t\tl.log.Warn("rejected", "base", base, "candidate", candidate, "error", verdict, "verify_log", kept, "verify_last_line", l.verifyLastLine(), "verify_hook", executed, ', '\t\t\t_, proposed := verifyHooks(base, candidate)\n\t\t\tl.log.Warn("rejected", "base", base, "candidate", candidate, "error", verdict, "verify_log", kept, "verify_last_line", l.verifyLastLine(), ', ['train_verify_hook_forged']),
    # B1 of the activation rehearsal: a config without restore_timeout_seconds (or 0) means 1800, not a refusal.
    'restore_timeout_zero_rejected': ('config.go', '\tif c.RestoreTimeoutSeconds < 0 {', '\tif c.RestoreTimeoutSeconds < 1 {', ['config_restore_timeout_default', 'go:TestRestoreTimeoutDefault']),
    # Review F4: the fork's FUSE binary in releases (bin/SHA256SUMS, the default FUSE path).
    'bin_unverified_install': ('install.sh', '    [[ ! -e $release/bin ]] ||\n', '    true ||\n', ['install_ships_fork_fuse']),
    'bin_unverified_handover': ('handover.go', '\t\tif _, err := verifyManifest(filepath.Join(dir, "bin")); err != nil {', '\t\tif _, err := verifyManifest(dir); err != nil {', ['handover_activation']),
    'bin_unverified_unit': ('deploy/overlayfs-pipeline.service', 'test ! -e bin ||', 'true ||', ['hygiene_unit_verifies_release']),
    'default_fuse_ignored': ('worktree.py', "os.environ.get('OVERLAYFS_PIPELINE_FUSE') or default_fuse()", "os.environ.get('OVERLAYFS_PIPELINE_FUSE') or 'fuse-overlayfs'", ['install_ships_fork_fuse']),
    # Review F4/F5: systemd notification (MAINPID handover, BARRIER confirmation).
    'notify_socket_unused': ('handover.go', '\tpath := os.Getenv("NOTIFY_SOCKET")\n', '\tpath := ""\n', ['handover_activation']),
    'notify_no_barrier': ('handover.go', '\terr = unix.Sendmsg(fd, []byte("BARRIER=1"), unix.UnixRights(pipe[1]), addr, 0)', '\terr = nil', ['handover_activation']),
    # A readiness timeout stops the attempt's plugin server before the attempt fails (re-review item 2).
    'slow_open_server_not_stopped': ('daemon.go', '\t\tstopServe()\n\t\t<-ended\n', '', ['plugin_slow_store_open']),
    # Re-review items 3, 4: FUSE build identity and the clients' stable FUSE path.
    'same_fuse_ignores_deleted': ('worktree.py', "        if os.readlink(f'/proc/{pid}/exe').endswith(' (deleted)'):\n            return False\n", '', ['fuse_build_identity']),
    'remount_needed_not_reported': ('worktree.py', "                    if not os.path.isfile(fuse):\n", "                    if False:\n", ['fuse_build_identity']),
    'stable_fuse_unchecked': ('install.sh', '        "${sudo[@]}" cmp -s "$release/bin/fuse-overlayfs" "$stable" ||', '        true ||', ['install_ships_fork_fuse']),
    # flagValue reads name/value pairs: a value is never read as a flag name.
    'flag_value_not_skipped': ('worktree.go', '\t\t\tout[name] = args[i+1]\n\t\t\ti++\n', '\t\t\tout[name] = args[i+1]\n', ['go:TestFlagValuePairs']),
    'vh_fallback_to_candidate_hook': ('overlay-land.sh', '            exit 80\n        fi\n', '            hook_entry=$(git -C "$repo" ls-tree "$candidate" -- "$OVERLAY_LAND_VERIFY")\n        fi\n', ['train_verify_hook_added_refused']),
    # Slice mutants: the duplicate sites slice-small's report listed as left without a mutant.
    # reaper.go: the registration watch's ticker arm (its first round runs unconditionally).
    'regwatch_no_periodic_rounds': ('reaper.go', "\t\t\tselect {\n\t\t\tcase <-ctx.Done():\n\t\t\t\treturn\n\t\t\tcase <-ticker.C:\n\t\t\t}\n\t\t}\n\t}()\n}", "\t\t\tselect {\n\t\t\tcase <-ctx.Done():\n\t\t\t\treturn\n\t\t\t}\n\t\t}\n\t}()\n}", ['worktree_reaper_timer']),
    # worktree.py reaper_lock: a contended reaper lock must skip the pass naming the holder, not queue behind it.
    # wt_reaper_lock_blocking re-pointed by integrate-g10 to reaper_locks alone: since slice-fails bf91a58 the 'held'
    # holder of worktree_reaper_timer lives to the end, so under this mutant that scenario blocks on the lock for good
    # (HUNG 2/2 alone, logs/nc-z2-*), and a HUNG first scenario ends the run before reaper_locks is reached.
    'wt_reaper_lock_blocking': ('worktree.py', "        deadline = time.monotonic() + float(os.environ.get('WT_REAPER_LOCK_WAIT', wait))\n        while True:\n            try:\n                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)\n                return fd", "        deadline = time.monotonic() + float(os.environ.get('WT_REAPER_LOCK_WAIT', wait))\n        while True:\n            try:\n                fcntl.flock(fd, fcntl.LOCK_EX)\n                return fd", ['reaper_locks']),
    # worktree.py keep_unsaved_head: the per-worktree reflogs (HEAD, refs/worktree/*) are read through git.
    'keep_head_no_reflog': ('worktree.py', "        for log in (g('reflog', 'list').split() if admin is not None else []):\n            if log == 'HEAD' or log.startswith(own):\n                logged = g('reflog', 'show', '--format=%H', log, '--').split()\n                cands += logged", "        for log in []:\n            if log == 'HEAD' or log.startswith(own):\n                logged = g('reflog', 'show', '--format=%H', log, '--').split()\n                cands += logged", ['review_r7_recreate_after_loss', 'removesafe_lost_refs_reftable']),
    # Sites of the slice-small list that survived every run and are NOT guarded (no mutant added):
    # - worktree.py undelete --discarded `--lock` (line ~4656): wt_undelete_no_lock survived even after
    #   review_discard_undelete was extended (locked status + a prune right after the add, probe
    #   prune_after_undelete_add); a scenario would have to make the prune actually race the window
    #   between the unlocked `worktree add` and the mount, which the probe cannot hit deterministically.
    # - worktree.py private_lock LOCK_NB loop (line ~1887): wt_private_lock_blocking survived; the
    #   extended review_gs_shadow_bounded holds the lock and asserts a 75 refusal, but the blocking
    #   mutant's flock still fails the same way once the holder releases within the wait, so no
    #   scenario fails; catching it needs a holder that never releases and an assertion that the
    #   request returns 75 in bounded time instead of hanging past the wait.
    # - overlay-land.sh seed alternate (line ~172) and train alternate (line ~298):
    #   seed_alternate_not_borrowing / train_alternate_not_borrowing survived; the seed path only runs
    #   on the first `up` of a fresh project (snapshot_git_borrows_and_never_gcs's exec path uses the
    #   train site, whose snapshot already has HEAD == gen so no fetch happens without the alternate
    #   either); catching the seed site needs a seed-time fetch that actually reads a canonical-only
    #   object (a first landing whose tip's objects are not yet local), and the train site needs a
    #   landing whose candidate is fetched into a snapshot that already has the alternate removed.
    # Slice messages, item 1 (I2): a prepare conflict must carry the adapter's
    # own conflict text and paths to the client, not a bare exit status.
    'msg1_prepare_stderr_dropped': ('train.go', 'msg = fmt.Errorf("%w; adapter overlay-land.sh phase prepare refused: %s", msg, prepareErr)', '_ = prepareErr', ['messages_prepare_conflict_paths']),
    # Slice messages, item 2 (I2): a client-side git failure names the directory
    # it ran in and quotes git's own stderr.
    'msg2_git_stderr_not_quoted': ('project.go', 'return "", strings.TrimSpace(errbuf.String()), fmt.Errorf("client: git %s in %s failed: %w; git said: %s", strings.Join(args, " "), where, err, strings.TrimSpace(errbuf.String()))', 'return "", "", fmt.Errorf("git %s: %w", strings.Join(args, " "), err)', ['messages_client_git_stderr']),
    # Slice messages, item 3 (I2): "already contained" says whether the
    # containing commit is the published tip or only a train candidate.
    'msg3_contained_kind_unsaid': ('overlay-land.sh', 'already contained in $base, the published tip', 'already contained in $base', ['messages_candidate_only']),
    # Not guarded: removing ', a train candidate only, not the published tip' from overlay-land.sh
    # (msg3_candidate_kind_unsaid) survives -- messages_candidate_only covers only the published-tip
    # case, because holding a landing in front as a train candidate is racy (slice-messages report,
    # item 3); integrate-g7 ran it once more on the merged tree: NOT SHOWN.
    # Slice messages, item 4 (I2): a request line closed before it was complete
    # and one over the limit are refused as different causes, each with the
    # byte count received.
    'msg4_line_causes_merged': ('daemon.go', 'if errors.Is(err, io.EOF) || errors.Is(err, syscall.ECONNRESET) {', 'if false {', ['messages_request_line']),
    'msg4_over_limit_uncounted': ('daemon.go', 'request line too long: %d bytes without a newline (limit %d)', 'request line missing or too long', ['messages_request_line']),
    # Memory ceiling (incident 2026-12-09): the harness caps every daemon; memory thresholds come from memory;
    # a reservation has an absolute ceiling.
    'harness_no_memory_max': ('integration_test.py', "    (cg / 'memory.max').write_text('max' if MEMORY_MAX == 'max' else str(memory_bytes(MEMORY_MAX)))\n", '', ['memory_runaway_capped']),
    # Shows only when the run inherits oom_score_adj < 0 (an OOM-protected session, the gate's).
    'daemon_oom_protected': ('daemon.go', '\tkillableByOOM()\n\ttheCgroups = setupJobCgroups()', '\ttheCgroups = setupJobCgroups()',
                             ['memory_runaway_capped', 'daemon_memory_leaf_limit']),
    'daemon_leaf_unlimited': ('daemon.go', '\t} else if err := limitDaemonLeaf(theCgroups.service, cfg.serviceMemoryMax()); err != nil {', '\t} else if err := error(nil); err != nil {',
                              ['daemon_memory_leaf_limit']),
    'memory_thresholds_from_store': ('spaceloop.go', 'func (s spaceSample) memory() thresholds { return thresholdsFor(s.MemSize, lowBytesCap) }',
                                     'func (s spaceSample) memory() thresholds { return s.FS[0].bytes() }', ['go:TestSpaceMemoryThresholdsFromMemory']),
    'reservation_uncapped': ('spaceloop.go', '\t\tif c, why := l.ceiling(kind, project); c != 0 && r > c {', '\t\tif c, why := l.ceiling(kind, project); false && c != 0 && r > c {',
                             ['go:TestSpaceReservationCeiling', 'spaceloop_job_bound']),
    # slice hygiene3: status reads and the gate's project load go through the fsguard; the lost-worktree list is pruned.
    'hy3_fsread_no_inflight_mark': ('fsread.go', '\t\tif !abstractListening(name + "/abandoned") {\n\t\t\treturn nil\n\t\t}\n', '\t\tif true {\n\t\t\treturn nil\n\t\t}\n', ['go:TestFSReadOneInFlight', 'go:TestReadOnlyCommandHelper']),
    'hy3_status_format_unbounded': ('fsread.go', '\tvar found int\n\terr := fsRead(cfg, cfg.path, "format", cfg.fsTimeout(), &found)\n', '\tfound, err := checkStateFormat(cfg)\n', ['go:TestStateFormatHungBounded']),
    'hy3_gate_load_unbounded': ('storeloss.go', 'boundedFS("load project "+name+" (its record and file in "+cfg.Projects+")", cfg.fsTimeout(), func() (*project, error) { return loadProject(cfg, name) })', 'loadProject(cfg, name)', ['go:TestRuntimeGateHungProjectLoad']),
    'hy3_lost_list_not_pruned': ('maintenance.go', '\tif err := pruneWorktreesLost(cfg); err != nil {', '\tif err := error(nil); err != nil {', ['go:TestMaintenancePrunesWorktreesLost']),
    # Slice uppercap (red team: one runaway worktree filled /dev/shm to 0 bytes; owner's ruling F-4: two budgets).
    'uppercap_not_passed': ('worktree.py', "    if max_upper:\n        opts += f',max_upper_bytes={max_upper}'\n", "", ['uppercap_enospc_usable', 'uppercap_oversize_kept']),
    'uppercap_write_unmetered': ('third_party/fuse-overlayfs/src/overlay.rs', "    let ticket = crate::quota::reserve(growth)?;\n", "    let ticket = crate::quota::reserve(0 * growth)?;\n", ['uppercap_enospc_usable']),
    # uppercap_leftovers_not_awaited REMOVED by integrate-g8: NOT SHOWN on the merged tree (twice) and on slice-uppercap
    # 240c08e itself (uppercap_remount_verified passes without it; logs nc-g3r-/nc-g3x-/nc-up-...log).
    'uppercap_removal_keeps_charge': ('third_party/fuse-overlayfs/src/overlay.rs', "        crate::quota::release(release);\n\n        // Remove from parent's children", "        let _ = release;\n\n        // Remove from parent's children", ['uppercap_enospc_usable', 'uppercap_two_budgets']),
    'uppercap_lone_entry_refused': ('third_party/fuse-overlayfs/src/overlay.rs', "k.fixed_bytes() + plan.size <= max || k.fixed_count() == 0;", "k.fixed_bytes() + plan.size <= max;", ['uppercap_two_budgets']),
    'uppercap_no_trash_empty': ('worktree.py', "        for stamp in sorted(os.listdir(top)) if os.path.isdir(top) else []:\n            self.drop_trash_entry(top, stamp)\n", "", ['uppercap_two_budgets']),
    'uppercap_trash_full_unnamed': ('worktree.py', "                    write_json(os.path.join(self.upper_dir(name), 'trash.refused'), ev)\n", "", ['uppercap_two_budgets']),
    # Behaviour slice item 1: exec -o streams the artifacts of a failing command.
    'b1_exec_fail_no_stream': ('overlay-land.sh', '"$@" >&2 || status=$?\n', '"$@" >&2\n', ['behaviour_exec_o_failure_streams']),
    # Slice unlanded: a candidate whose parent was never landed is rebased by
    # prepare onto the base (the published tip at the head of the train); the
    # up-front refusal of behaviour slice item 2 (c879f7a) is gone because it
    # refused every lagging candidate (compose_land). The rebased commit's
    # parent must be the base, not the candidate's own parent.
    'b2_rebase_keeps_own_parent': ('overlay-land.sh', 'git -C "$repo" commit-tree "$tree" -p "$base")', 'git -C "$repo" commit-tree "$tree" -p "$parent")', ['behaviour_unlanded_parent_rebased']),
    # Behaviour slice item 3: remove/recover/ls accept the directory name w-NAME-src.
    'b3_dir_alias_not_applied': ('worktree.py', "            n = check_name(alias) if alias is not None else args.name\n", "            n = args.name\n", ['behaviour_dir_name_alias']),
    # Slice unmount: an unmount right after a commit races the detached git
    # maintenance child (EBUSY, measured 2026-12-08: exit <= 2.8 ms before the
    # failed unmount); the retry loop in unmount_retrying covers it.
    # unmount_no_ebusy_retry REMOVED by integrate-g8: NOT SHOWN twice on the merged tree with slice-unmount at f2fa00f
    # (unmount_after_commit passes without the EBUSY retry: the race with the maintenance child was not hit;
    # logs nc-g3r-/nc-g3x-unmount_no_ebusy_retry.log). The retry and the scenario stay.
    # R4/B6 slice r4-chain: chain and store steps, the client's restore_reaping reruns, uppers leftovers.
    'r4ch_gc_temp_taken_as_layer': ('worktree.py', "                                 if not e.endswith('.json') and not e.startswith('.') and '.json.tmp-' not in e\n", "                                 if not e.endswith('.json') and not e.startswith('.')\n", ['r4_chain_kill_points']),
    'r4ch_gc_temps_kept': ('worktree.py', "                for t in temps:\n                    os.remove(t)\n", "                for t in []:\n                    os.remove(t)\n", ['r4_chain_kill_points']),
    'r4ch_rerun_journal_kept': ('worktree.py', "        os.remove(os.path.join(self.uppers, e))\n        self.audit('reaping-restored', **done[-1])\n", "        self.audit('reaping-restored', **done[-1])\n", ['r4_restore_reaping_kill_points']),
    'r4ch_lock_files_kept': ('worktree.py', "                        os.remove(full)\n                        done.append({'name': name, 'action': 'sweep', 'swept': e, 'why': 'lock", "                        done.append({'name': name, 'action': 'sweep', 'swept': e, 'why': 'lock", ['b6_uppers_sweep']),
    'r4ch_held_lock_removed': ('worktree.py', "                    os.close(fd)\n                    continue  # an operation on the name is running", "                    pass", ['b6_uppers_sweep']),
    'r4ch_selftest_markers_kept': ('worktree.py', "            elif e.startswith('.fuse-selftest-') and key and", "            elif False and", ['b6_uppers_sweep']),
    'r4ch_audit_not_rotated': ('worktree.py', "                while rotate_log(fd, path, AUDIT_MAX_BYTES):", "                while False:", ['b6_uppers_sweep']),
    'r4ch_fuse_log_uncapped': ('worktree.py', "            cap_log(os.path.join(self.upper_dir(name), 'fuse.log'), FUSE_LOG_MAX_BYTES)\n", "            pass\n", ['b6_uppers_sweep']),
    'r4ch_flat_locks_kept': ('gc.go', "\t\tif os.Remove(path) == nil {\n\t\t\tremoved++\n\t\t}\n\t\tprobed.Close()", "\t\tprobed.Close()", ['go:TestPruneFlatLocks']),
    'r4ch_lock_inode_unchecked': ('ops.go', "unix.Stat(path, &current) == nil && held.Ino == current.Ino {\n\t\t\treturn file, nil", "unix.Stat(path, &current) == nil && held.Ino == current.Ino || true {\n\t\t\treturn file, nil", ['go:TestPruneFlatLocks']),
    'r4ch_b6_every_upper_live': ('integration_test.py', "parts[0] == 'uppers' and parts[1] in live:", "parts[0] == 'uppers':", ['b6_lifecycle_table']),
    # slice r4-chain re-derivation against main: client write_json temporaries, gitstate records.
    'r4c_client_temps_kept': ('worktree.py', "        for t in stale_temps(dirs):\n            os.remove(t)\n", "        for t in []:\n            os.remove(t)\n", ['b6_uppers_sweep']),
    'r4c_temps_no_age': ('worktree.py', "            if stat.S_ISREG(st.st_mode) and now - st.st_mtime >= age:", "            if stat.S_ISREG(st.st_mode):", ['b6_uppers_sweep']),
    'r4c_mount_scan_kept': ('journal.go', "				if os.Remove(filepath.Join(cfg.WorktreeLayers, n)) == nil {", "				if false {", ['go:TestSweepAtomicTempsR4Chain']),
    # r4c_restore_temps_kept re-pointed by integrate-g10: slice-r4-none (2783b6b) appended archiveDir(cfg) to that line.
    'r4c_restore_temps_kept': ('journal.go', '\t\tfilepath.Join(cfg.State, "restore"), discardedDir(cfg), archiveDir(cfg),\n', '\t\tarchiveDir(cfg),\n', ['go:TestSweepAtomicTempsR4Chain']),
    # R4/B6 slice r4-chain (re-applied on main; r4c_* of the old branch renamed r4k_* because main took the r4c_ prefix).
    'r4k_gc_temp_taken_as_layer': ('worktree.py', "                                 if not e.endswith('.json') and not e.startswith('.') and '.json.tmp-' not in e\n", "                                 if not e.endswith('.json') and not e.startswith('.')\n", ['r4_chain_kill_points']),
    'r4k_gc_temps_kept': ('worktree.py', '                for t in temps:\n                    os.remove(t)\n', '                for t in []:\n                    os.remove(t)\n', ['r4_chain_kill_points']),
    'r4k_restore_journal_kept': ('worktree.py', "        os.remove(os.path.join(self.uppers, e))\n        self.audit('reaping-restored', **done[-1])\n", "        self.audit('reaping-restored', **done[-1])\n", ['r4_restore_reaping_kill_points']),
    'r4k_selftest_markers_kept': ('worktree.py', "            elif e.startswith('.fuse-selftest-') and key and", '            elif False and', ['b6_uppers_sweep']),
    'r4k_fuse_log_uncapped': ('worktree.py', "            cap_log(os.path.join(self.upper_dir(name), 'fuse.log'), FUSE_LOG_MAX_BYTES)\n", '            pass\n', ['b6_uppers_sweep']),
    'r4k_flat_locks_kept': ('gc.go', '\t\tif os.Remove(path) == nil {\n\t\t\tremoved++\n\t\t}\n\t\tprobed.Close()', '\t\tprobed.Close()', ['go:TestPruneFlatLocks']),
    'r4k_b6_every_upper_live': ('integration_test.py', "parts[0] == 'uppers' and parts[1] in live:", "parts[0] == 'uppers':", ['b6_lifecycle_table']),
    'r4k_lock_inode_unchecked': ('ops.go', 'unix.Stat(path, &current) == nil && held.Ino == current.Ino {\n\t\t\treturn file, nil', 'unix.Stat(path, &current) == nil && held.Ino == current.Ino || true {\n\t\t\treturn file, nil', ['go:TestPruneFlatLocks']),
    'r4k_lock_files_kept': ('worktree.py', "                        os.remove(full)\n                        done.append({'name': name, 'action': 'sweep', 'swept': e, 'why': 'lock", "                        done.append({'name': name, 'action': 'sweep', 'swept': e, 'why': 'lock", ['b6_uppers_sweep']),
    'r4k_held_lock_removed': ('worktree.py', '                except BlockingIOError:\n                    os.close(fd)\n                    continue  # an operation on the name is running\n', '                except BlockingIOError:\n                    pass\n', ['b6_uppers_sweep']),
    'r4k_audit_not_rotated': ('worktree.py', '                while rotate_log(fd, path, AUDIT_MAX_BYTES):', '                while False:', ['b6_uppers_sweep']),
    'r4k_no_rechain_settle': ('worktree.py', "            j = self.read_op(name, 'rechaining')\n            if j is not None:", '            j = None\n            if j is not None:', ['r4_chain_kill_points']),
    # r4ch_lock_kept_for_discarded REMOVED by integrate-g9: NOT SHOWN 2/2 (6-parallel and alone): b6_uppers_sweep passes without the discarded-name check of sweep_uppers' lock rule (reading suggests the scenario has no .discarded entry for a lock's name; not established). The protection and its scenario stay. Text was: 'r4ch_lock_kept_for_discarded': ('worktree.py', "                        or any(x == name or x.startswith(name + '.') for x in discarded):", "                        or False:", ['b6_uppers_sweep']),
    # r4c_gitstate_kept REMOVED by integrate-g9: NOT SHOWN 2/2: with the gitstate branch disabled the .gitstate.json falls to the lock branch, which flocks and removes it as well, so b6_uppers_sweep sees the same file outcome (reading, not measured separately). The protection and its scenario stay. Text was: 'r4c_gitstate_kept': ('worktree.py', "                if suffix == '.gitstate.json':\n", "                if suffix == '.gitstate.json' and False:\n", ['b6_uppers_sweep']),
    # r4k_gitstate_of_live_name_removed REMOVED by integrate-g9: NOT SHOWN 2/2: the inner lexists recheck guards only a NAME created between listdir and the lock; the outer 'x == name' test over the listing already skips a live name, and b6_uppers_sweep does not race a create (reading, not measured separately). The protection and its scenario stay. Text was: 'r4k_gitstate_of_live_name_removed': ('worktree.py', "                        if not os.path.lexists(os.path.join(self.uppers, name)):\n                            os.remove(full)\n                            done.append({'name': name, 'action': 'sweep', 'swept': e,\n                                         'why': 'gitstate", "                        if True:\n                            os.remove(full)\n                            done.append({'name': name, 'action': 'sweep', 'swept': e,\n                                         'why': 'gitstate", ['b6_uppers_sweep']),
    # slice-linebuf: without the bound an asyncWriter's pending line grows without limit.
    'linebuf_no_bound': ('ops.go', '\t\tif len(w.partial) >= w.lineMax && rest[0] != \'\\n\' {', '\t\tif false {', ['linebuf_land_no_newlines']),
    # slice-fullargv: without the record the disclosure of a request's full command line is not on record.
    'fullargv_record_dropped': ('explain.go', '\t\tauditLogger.Warn("full argv disclosed", "event", "full_argv", "subject", key)\n', '', ['explain_redaction_and_history']),
    # Slice unmount-ctl: re-added against unmount_ebusy_retry, whose test hook
    # WT_TEST_UNMOUNT_EBUSY_N makes the EBUSY deterministic. No retry: the
    # first EBUSY (injected or real) is returned to the caller.
    'unmount_no_ebusy_retry': ('worktree.py', "            if 'busy' not in p.stderr.lower():\n                return p  # not EBUSY: retrying cannot help\n", "            if True:\n                return p\n", ['unmount_ebusy_retry']),
    # slice-auditbound: the daemon writes the audit log itself, unbounded (appendBatch opens the
    # rotating log and writes in its own goroutine instead of through the bounded audit-append
    # helper). With the log filesystem frozen that write hangs in the kernel, no drop is ever
    # counted, and the real-hang selftest's audit section fails it.
    'ab_audit_written_by_daemon': ('auditbound.go', '\treturn auditAppendViaHelper(a.cfg, records, argvs, a.cfg.fsTimeout())',
        '\tfile, err := openRotatingPath(a.cfg, a.cfg.LogFile, auditLogMode)\n\tif err != nil {\n\t\treturn err\n\t}\n\tdefer file.Close()\n\tfor _, r := range records {\n\t\tif _, err := file.Write([]byte(r)); err != nil {\n\t\t\treturn err\n\t\t}\n\t}\n\treturn nil', ['auditbound_dstate_selftest']),
}


# Output that means a scenario failed before reaching what it tests.
SETUP_SIGNATURES = (
    r'records no commit for third_party/fuse-overlayfs',
    r'third_party/fuse-overlayfs lacks commit',
    r'third_party/fuse-overlayfs is not at the recorded commit',
    r'third_party/fuse-overlayfs has local changes',
    r'no cargo for user',
    r'is not a test build',
    r'needs passwordless sudo',
)
# Only for integration scenarios: their daemons admit on the host's memory, so a refusal there is the host
# (too many mutants at once, B3 admission). A go: unit test feeds synthetic samples, and the refusal text is
# what its assertions print (memory_thresholds_from_store fails TestSpaceMemoryThresholdsFromMemory with it).
SCENARIO_SETUP_SIGNATURES = (
    r'admission refused \(memory\)',
)

# The self-check: a mutant that changes nothing, over scenarios that use install.sh and a Go test.
NOOP_CONTROL = 'noop_control'
MUTANTS[NOOP_CONTROL] = ('README.md', '\n## Operations\n', '\n## Operations\n',
                         ['review_r9_release_manifest', 'handover_activation', 'go:TestFlagValuePairs'])

STOP = threading.Event()

SCENARIO_LIMIT = int(os.environ.get('NEGATIVE_CONTROLS_SCENARIO_LIMIT', '900'))


def mutant_sites(text, old):
    """Line numbers at which OLD starts in TEXT."""
    lines, at = [], text.find(old)
    while at >= 0:
        lines.append(text.count('\n', 0, at) + 1)
        at = text.find(old, at + 1)
    return lines


def compiler_lines(text, n=12):
    """The first N non-empty lines of a compiler's output, joined by ' | '."""
    return ' | '.join([l for l in text.splitlines() if l.strip()][:n])


def build_step(cmd, cwd, env, log, what):
    """Run one build command of the mutated tree, output to LOG (appended).
    None when it succeeds; otherwise the ERROR detail with the compiler's
    first lines: a mutant that does not compile proves nothing."""
    with open(log, 'a') as out:
        start = out.tell()
        r = subprocess.run(cmd, cwd=cwd, stdout=out, stderr=subprocess.STDOUT, env=env)
    if not r.returncode:
        return None
    with open(log, errors='replace') as f:
        f.seek(start)
        return f'{what} of the mutated tree does not compile (log {log}): {compiler_lines(f.read())}'


def run(name, work, src, binary_dir):
    file, old, new, scenarios = MUTANTS[name]
    if STOP.is_set():
        return name, 'SKIPPED', 'the run stopped on a setup failure'
    tree = work / name
    subprocess.run(['rm', '-rf', tree], check=True)
    tree.mkdir(parents=True)
    subprocess.run(f'git -C {src} archive HEAD | tar -x -C {tree}', shell=True, check=True)
    # The fork submodule as a checkout of the recorded commit (git archive
    # leaves submodules out): install.sh builds it, and a mutant of the fork
    # edits it; every other mutant runs with the fork binary of that commit.
    fork = 'third_party/fuse-overlayfs'
    recorded = subprocess.run(['git', '-C', src, 'ls-tree', 'HEAD', fork], capture_output=True, text=True, check=True).stdout.split()[2]
    fuse = Path(scratch_paths.scratch_root(src) / 'fuse-build' / f'fuse-overlayfs-{recorded[:12]}')
    subprocess.run(['rm', '-rf', tree / fork], check=True)
    subprocess.run(['git', 'clone', '-q', '--shared', '--no-checkout', src / fork, tree / fork], check=True)
    subprocess.run(['git', '-C', tree / fork, 'checkout', '-q', '--detach', recorded], check=True)
    path = tree / GO_DIR / file if file.endswith('.go') else tree / file
    if not path.is_file():
        return name, 'ERROR', f'file not found: {GO_DIR + "/" + file if file.endswith(".go") else file}'
    text = path.read_text()
    sites = mutant_sites(text, old)
    if len(sites) != 1:
        return name, 'ERROR', f'text to remove occurs {len(sites)} times in {file}, at lines {sites} (must be exactly one)'
    path.write_text(text.replace(old, new))
    # install.sh builds the committed HEAD of its repository: the mutant is one.
    genv = dict(os.environ, GIT_AUTHOR_NAME='m', GIT_AUTHOR_EMAIL='m@m', GIT_COMMITTER_NAME='m', GIT_COMMITTER_EMAIL='m@m',
                GIT_CONFIG_GLOBAL='/dev/null')
    # The fork's commit (not its edited working tree) becomes the gitlink, as in a developer checkout.
    subprocess.run(f'git init -q . && git add -A 2>/dev/null && git commit -qm "mutant {name}"', shell=True, cwd=tree, check=True, env=genv)
    if subprocess.run(['git', '-C', tree, 'ls-tree', 'HEAD', fork], capture_output=True, text=True).stdout.split()[2:3] != [recorded]:
        STOP.set()
        return name, 'ERROR', f'setup: the mutant repository records no gitlink {recorded[:12]} for {fork}'

    log = work / f'{name}.log'
    log.write_text('')
    goenv = dict(os.environ, GO111MODULE='on')
    err = build_step(['go', 'build', '-tags', 'testhooks', '-o', tree / 'bs', './cmd/build-snapshotter'], tree, goenv, log, 'go build')
    if err is None and any(s.startswith('go:') for s in scenarios):
        # The test binary, compiled once: `go test` would fold a compile or
        # vet failure into the same non-zero exit as a failing test.
        err = build_step(['go', 'test', '-c', '-vet=off', '-o', tree / 'bs.test', './cmd/build-snapshotter'], tree, goenv, log, 'go test -c')
    if err is None and file.startswith(fork + '/'):
        target = work / 'cargo-target' / name
        err = build_step(['cargo', 'build', '--release', '--locked', '--offline'], tree / fork,
                         dict(os.environ, CARGO_TARGET_DIR=str(target),
                              CARGO_HOME=os.environ.get('CARGO_HOME_OVERRIDE') or scratch_paths.scratch_root(src) / 'fuse-build' / 'cargo-home'),
                         log, 'cargo build of the fork')
        fuse = target / 'release/fuse-overlayfs'
    if err is not None:
        return name, 'ERROR', err
    with open(log, 'a') as out:
        if not fuse.is_file():
            # The harness's FUSE binary (a missing FUSE binary inside a
            # scenario can be the mechanism under test, so it is no signature).
            STOP.set()
            return name, 'ERROR', f'setup: the fork binary {fuse} for the scenarios is missing'
        tenv = dict(os.environ, WT_TEST_FUSE=str(fuse))
        failed = []
        for scenario in scenarios:
            if STOP.is_set():
                return name, 'SKIPPED', 'the run stopped on a setup failure'
            slog = work / f'{name}.{scenario.replace(":", "_")}.log'
            if scenario.startswith('go:'):
                # A Go unit test of the mutated tree (go:TestName), from the
                # test binary compiled above, in the package directory as `go test` runs it.
                # -test.timeout=10m is `go test`'s default, which a test binary run
                # directly does not have: without it a test a mutant hangs (fs_call_unbounded:
                # TestReadOnlyCommandHelper) hangs the run forever instead of failing.
                with open(slog, 'w') as so:
                    r = subprocess.run([tree / 'bs.test', '-test.count=1', '-test.timeout=10m', '-test.run', '^' + scenario[3:] + '$'], cwd=tree / GO_DIR,
                                       stdout=so, stderr=subprocess.STDOUT, env=goenv)
            else:
                # A scenario that hangs under a mutant proves nothing: it is
                # reported as HUNG (not as held) after SCENARIO_LIMIT seconds.
                # Output to a file, never a pipe: a daemon a scenario leaves
                # behind under a mutant keeps a pipe open and the read never ends.
                try:
                    with open(slog, 'w') as so:
                        r = subprocess.run([sys.executable, tree / 'integration_test.py', tree / 'bs', '-k', scenario], cwd=tree,
                                           stdout=so, stderr=subprocess.STDOUT, env=tenv, timeout=SCENARIO_LIMIT)
                except subprocess.TimeoutExpired:
                    out.write(slog.read_text(errors='replace'))
                    return name, 'HUNG', f'{scenario} did not end within {SCENARIO_LIMIT} s (log {log})'
            text = slog.read_text(errors='replace')
            out.write(text)
            out.flush()
            if r.returncode:
                hit = next((sig for sig in SETUP_SIGNATURES + (() if scenario.startswith('go:') else SCENARIO_SETUP_SIGNATURES) if re.search(sig, text)), None)
                if hit:
                    STOP.set()
                    return name, 'ERROR', f'setup: {scenario} failed with the setup-failure signature {hit!r}, not at its assertions (log {log})'
                failed.append(scenario)
    if failed:
        return name, 'HOLDS', f'failing without it: {" ".join(failed)} (log {log})'
    return name, 'NOT SHOWN', f'all of {" ".join(scenarios)} pass without it (log {log})'


def main():
    ap = argparse.ArgumentParser(description='Remove one protection at a time and show that the integration '
                                             'scenario guarding it fails. Without NAME every mutant runs.')
    ap.add_argument('workdir', type=Path, nargs='?', help='each mutant is unpacked into WORKDIR/<name> and built there')
    ap.add_argument('names', nargs='*', metavar='NAME', help='mutants to run (default: all, see --list)')
    ap.add_argument('--list', action='store_true', help='list the mutant names and their scenarios, run nothing')
    args = ap.parse_args()
    if args.list:
        for name, (file, _, _, scenarios) in MUTANTS.items():
            print(f'{name}\t{file}\t{" ".join(scenarios)}')
        return 0
    if args.workdir is None:
        ap.error('WORKDIR is required (each mutant is unpacked into WORKDIR/<name> and built there)')
    unknown = [n for n in args.names if n not in MUTANTS]
    if unknown:
        ap.error(f'unknown mutant(s) {unknown}; --list names them all')
    work = args.workdir.resolve()
    names = args.names or list(MUTANTS)
    src = Path(__file__).resolve().parent.parent
    work.mkdir(parents=True, exist_ok=True)
    names = [n for n in names if n != NOOP_CONTROL]
    with concurrent.futures.ThreadPoolExecutor(len(names) + 1) as pool:
        results = list(pool.map(lambda n: run(n, work, src, None), [NOOP_CONTROL] + names))
    (_, noop_verdict, noop_detail), results = results[0], results[1:]
    for name, verdict, detail in results:
        print(f'{verdict:9} {name}: {detail}')
    print(f'self-check {NOOP_CONTROL}: {noop_verdict} {noop_detail}')
    held = sum(v == 'HOLDS' for _, v, _ in results)
    print(f'total={len(results)} held={held} not_held={len(results) - held}')
    if STOP.is_set() or noop_verdict != 'NOT SHOWN':
        print('negative-controls: the run is void: a setup failure, or the no-op mutant was not NOT SHOWN (above)')
        return 2
    return 0 if held == len(results) else 1


if __name__ == '__main__':
    sys.exit(main())

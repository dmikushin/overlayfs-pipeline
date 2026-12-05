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
    'no_flag_check': ('daemon.go', '\t\t\treturn fmt.Errorf("%s: flag %q is not allowed through the control socket", argv[0], arg)', '\t\t\tcontinue',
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
    'reaper_not_periodic': ('reaper.go', '\t\t\tcase <-ticker.C:\n', '', ['review_t5_request_reclaim']),
    'supervisor_not_namespace_init': ('supervisor.go', '\tif os.Getenv(supervisorInitEnv) == "" {', '\tif false {', ['review_s5_supervisor_killed', 'review_t5_request_reclaim']),
    'request_no_pid_namespace': ('supervisor.go', 'syscall.CLONE_NEWUSER | syscall.CLONE_NEWPID | syscall.CLONE_NEWNS,', 'syscall.CLONE_NEWUSER | syscall.CLONE_NEWNS,',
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
    'descriptor_cap_per_message': ('daemon.go', '\t\tif len(files) > maxDescriptors {', '\t\tif false {', ['review_s3_descriptor_fragments']),
    'lease_fd_inherited': ('main.go', '\t\t\t\tunix.CloseOnExec(fd)\n', '\t\t\t\t_ = fd\n', ['review_s6_lease_fd']),
    'reply_no_write_deadline': ('daemon.go', '\t\t_ = conn.SetWriteDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))\n', '',
                                ['review_t3_unread_error_reply']),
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
    'adapter_lines_not_audited': ('ops.go', '\t\t\t\tauditLogger.Info("adapter", "line", string(bytes.TrimSpace(line)))\n', '', ['review_r12_2_outcome_lines']),
    'reread_failure_ignored': ('overlay-land.sh', '                now=$(git -C "$repo" rev-parse --verify "$ref") || {', '                now=$(git -C "$repo" rev-parse --verify "$ref") || true; [[ -n x ]] || {',
                               ['review_r12_3_reread_failure']),
    'backoff_not_interruptible': ('train.go', '\t\t\t\tif err := l.pause(backoff); err != nil {\n\t\t\t\t\treturn err\n\t\t\t\t}', '\t\t\t\ttime.Sleep(backoff)', ['review_r12_4_backoff_interruptible']),
    'transient_update_final': ('overlay-land.sh', '                exit 78\n', '                exit 1\n', ['review_r12_5_transient_publish_failure']),
    # Round 13.
    'sighup_kills_daemon': ('daemon.go', 'signal.Notify(signals, syscall.SIGHUP, syscall.SIGTERM, syscall.SIGINT)', 'signal.Notify(signals, syscall.SIGTERM, syscall.SIGINT)', ['review_p4_daemon_signals']),
    'daemon_stop_unlogged': ('daemon.go', '\t\t\tlogger.Info("daemon stopped")\n', '', ['review_p4_daemon_signals']),
    'caches_not_created': ('compose.go', '\t\tfor _, dir := range spec.Landing.Caches {\n\t\t\tif err := preparePath(dir); err != nil {', '\t\tfor _, dir := range []string{} {\n\t\t\tif err := preparePath(dir); err != nil {', ['review_p2_caches']),
    'purge_keeps_caches': ('compose.go', '\t\t\tfor _, dir := range p.file.Landing.Caches {\n\t\t\t\tpaths = append(paths, dir)', '\t\t\tfor _, dir := range p.file.Landing.Caches {\n\t\t\t\t_ = dir', ['review_p2_caches']),
    'cache_path_unchecked': ('project.go', '\t\t\t\tproblems = append(problems, pathProblems(cfg, "landing.caches."+name, dir)...)\n', '', ['review_p2_caches']),
    'build_shares_host_network': ('main.go', '\tif isolate != nil && !isolate.Network {', '\tif false {', ['review_p3_network']),
    'loopback_left_down': ('isolation.go', '\tif err := unix.IoctlIfreq(fd, unix.SIOCSIFFLAGS, ifr); err != nil {', '\tif err := error(nil); err != nil {', ['review_p3_network']),
    'modules_not_sent': ('modules.go', '\t\terr := collectModulePacks(tw, gitDir, commit, old, "")', '\t\terr := collectModulePacks(tw, gitDir, commit, commit, "")', ['review_p1_submodules']),
    'modules_not_checked': ('modules.go', '\treturn p.checkModules(p.repo, commit, "")', '\treturn nil', ['review_p1_missing_submodule_commit']),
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
    'streams_read_under_lock': ('compose.go', '\tif modulesFD >= 0 {\n\t\tif modules, err = spool(cfg, modulesFD, "modules"); err != nil {\n\t\t\treturn err\n\t\t}\n\t}\n\tlock, err := upLock(cfg, spec.Project)\n\tif err != nil {\n\t\treturn err\n\t}\n\tdefer lock.Close()',
                                '\tlock, err := upLock(cfg, spec.Project)\n\tif err != nil {\n\t\treturn err\n\t}\n\tdefer lock.Close()\n\tif modulesFD >= 0 {\n\t\tif modules, err = spool(cfg, modulesFD, "modules"); err != nil {\n\t\t\treturn err\n\t\t}\n\t}',
                                ['review_s4_slow_modules_stream']),
    'claims_unchecked': ('compose.go', '\t\t\t\tif overlaps(dir, their) {', '\t\t\t\tif false && overlaps(dir, their) {', ['review_s1_path_claims']),
    'claims_unlocked': ('compose.go', '\tlock, err := lockFile(cfg, "projects.lock", unix.LOCK_EX, cfg.publicationWait(), "projects")', '\tlock, err := os.Open(os.DevNull)', ['review_s1_path_claims']),
    'pins_never_collected': ('gc.go', '\t\t\t\t\tif n, err := p.collectPins(); err != nil {', '\t\t\t\t\tif n, err := len(p.name)*0, error(nil); err != nil {', ['review_s6_pins_collected']),
    'pins_tip_dropped': ('modules.go', '\t\t\tif used[modPath][oid] || time.Since', '\t\t\tif _, _ = used, modPath; time.Since', ['review_s6_pins_collected']),
    # Round 15.
    'no_minimal_root': ('isolation.go', '\t\tiso.MinimalRoot = true\n', '', ['review_t1_minimal_root']),
    'mounts_not_bound': ('isolation.go', '\t\tfor _, dir := range filepath.SplitList(os.Getenv("OVERLAY_LAND_MOUNTS")) {\n\t\t\tiso.Exposes = append(iso.Exposes, cover{Dir: dir, Mount: true})', '\t\tfor _, dir := range filepath.SplitList(os.Getenv("OVERLAY_LAND_MOUNTS")) {\n\t\t\t_ = dir', ['review_t1_minimal_root']),
    'mounts_unchecked': ('compose.go', '\t\tif err := checkMountIdentity(fd, dir, forbidden); err != nil {\n\t\t\tproblems = append(problems, err.Error())', '\t\tif err := error(nil); err != nil {\n\t\t\tproblems = append(problems, err.Error())', ['review_u1_mount_identity']),
    'live_pins_ignored': ('modules.go', '\troots := p.liveCommits()\n', '\tvar roots []string\n', ['review_t2_live_pins']),
    # Round 16.
    'mount_symlinks_followed': ('isolation.go', '\t\tcase st.Mode&unix.S_IFMT != unix.S_IFDIR:', '\t\tcase false:', ['review_u1_mount_sources']),
    'allowed_mounts_ignored': ('project.go', 'if !slices.ContainsFunc(cfg.AllowedMounts, func(prefix string) bool { return dir == prefix || strings.HasPrefix(dir, prefix+"/") }) {', 'if false {', ['review_u1_mount_sources']),
    'live_marker_unlocked': ('modules.go', '\tlock, err := modulesLock(p.cfg, p.name, unix.LOCK_EX)\n\tif err != nil {\n\t\treturn nil, err\n\t}\n\tdefer lock.Close()\n\tif err := os.MkdirAll(p.liveModulesDir(), 0700); err != nil {',
                             '\tif err := os.MkdirAll(p.liveModulesDir(), 0700); err != nil {', ['review_u2_live_marker_race']),
    'operator_sees_claims': ('isolation.go', '\t\t\t\tif current == "" {\n\t\t\t\t\tro = append(ro, dirs...)', '\t\t\t\tif false {\n\t\t\t\t\tro = append(ro, dirs...)', ['review_u3_operator_run']),
    'operator_sees_control': ('isolation.go', '\tif absolute(c.Control) {\n\t\tro = append(ro, filepath.Dir(c.Control))', '\tif false {\n\t\tro = append(ro, filepath.Dir(c.Control))', ['review_u3_operator_run']),
    'hook_caches_unnamed': ('project.go', '\t\tenv = append(env, "PIPELINE_CACHE_"+strings.ToUpper(strings.ReplaceAll(name, "-", "_"))+"="+dir)', '\t\t_, _ = name, dir', ['review_u4_hook_environment']),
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
    'worktree_accepted': ('project.go', '\tif file.Worktree != nil {', '\tif false {', ['compose_project_file']),
    'path_overlap_allowed': ('project.go', '\tfor _, own := range pipelineDirs(cfg) {\n\t\tif overlapsDir(dir, own) {\n\t\t\tproblems = append(problems, fmt.Sprintf("%s %q overlaps', '\tfor _, own := range []string{} {\n\t\tif overlapsDir(dir, own) {\n\t\t\tproblems = append(problems, fmt.Sprintf("%s %q overlaps', ['compose_project_file']),
    'up_unlocked': ('compose.go', '\tlock, err := upLock(cfg, spec.Project)', '\tlock, err := os.Open(os.DevNull)', ['review_r4_seed_sandbox']),
    'no_reseed_on_change': ('compose.go', '\t\t\tepoch, fresh = epoch+1, true', '\t\t\tepoch, fresh = epoch, fresh', ['compose_project_file']),
    'down_train_stays_open': ('train.go', '\tif _, err := os.Stat(l.closed); err == nil {', '\tif _, err := os.Stat(l.closed); err == nil && false {', ['compose_project_file']),
    'down_keeps_snapshots': ('compose.go', '\tremoved, err := releaseProjectSnapshots(ctx, cfg, name)', '\tremoved, err := 0, error(nil)', ['compose_project_file']),
    'purge_from_client': ('daemon.go', '\t"down":   {values: map[string]*regexp.Regexp{"project": projectName}, needs: []string{"project"}},',
                          '\t"down":   {bools: []string{"purge"}, values: map[string]*regexp.Regexp{"project": projectName}, needs: []string{"project"}},', ['compose_project_file']),
    'verify_args_dropped': ('overlay-land.sh', '"./$verify" "$@"', '"./$verify"', ['compose_land']),
    'land_prints_nothing': ('overlay-land.sh', '\ngit -C "$repo" rev-parse --verify "$ref"\n', '\ntrue\n', ['compose_land']),
    # Round 6: one project record, its locks, exec under down, build path, names.
    'publish_ignores_epoch': ('overlay-land.sh', '[[ $active == "$OVERLAY_LAND_EPOCH" ]] || {', '[[ -n x ]] || {', ['review_w1a_epoch_switch']),
    'activation_ignores_ref': ('compose.go', 'if fresh && spec.Landing != nil && now != current {', 'if false {', ['review_w1a_epoch_switch']),
    'seed_not_leased': ('compose.go', 'if lease, err = acquireLease(cfg, probe.prefix(epoch)+current, unix.LOCK_SH); err != nil {',
                        'if lease, err = os.Open(os.DevNull); err != nil {', ['review_w1c_seed_kept_until_active']),
    'down_without_up_lock': ('compose.go', 'func down(ctx context.Context, cfg *Config, name string, purge bool) error {\n\tlock, err := upLock(cfg, name)',
                             'func down(ctx context.Context, cfg *Config, name string, purge bool) error {\n\tlock, err := os.Open(os.DevNull)', ['review_w1d_down_during_up']),
    'exec_not_cancelled': ('project.go', '\t\t\tif isDown() {\n\t\t\t\tclose(wentDown)', '\t\t\tif isDown() && false {\n\t\t\t\tclose(wentDown)', ['review_w2_down_stops_exec']),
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
    'noop_up_takes_locks': ('compose.go', '\tif oldErr == nil && old.state.File == string(data) && !fresh && epoch == old.state.Epoch {', '\tif false {',
                            ['review_y1_up_behind_maintenance']),
    'activation_short_wait': ('compose.go', 'unix.LOCK_SH, cfg.publicationWait(), "maintenance")', 'unix.LOCK_SH, cfg.lockTimeout(), "maintenance")',
                              ['review_y1_up_behind_maintenance']),
    'sweep_unbounded': ('gc.go', '\tbound := time.Duration(cfg.SweepTimeoutSeconds) * time.Second\n', '\tbound := time.Hour\n', ['review_y3_sweep_bound']),
    'build_keeps_workdir_locked': ('publication.go', '\trestoreWorkdirs(mounts)\n\tif err != nil {', '\tif err != nil {', ['compose_land']),
    # Round 9.
    'sweep_prints_under_lock': ('main.go', 'func(name string) { names = append(names, name) })', 'func(name string) { fmt.Println(name) })', ['review_z2_sweep_unread_output']),
    'generation_git_unbounded': ('project.go', 'out, err := exec.CommandContext(ctx, "git", "-C", p.repo, "rev-list"', 'out, err := exec.Command("git", "-C", p.repo, "rev-list"',
                                 ['review_z2_sweep_hung_git']),
    'bounded_sweep_no_stamp': ('gc.go', '\t\t\t_ = writeAtomic(filepath.Join(cfg.State, "maintenance.stamp"), []byte(fmt.Sprintln(os.Getpid())))\n', '',
                               ['review_z3_bounded_sweep_stamp']),
    # Round 10.
    'stderr_synchronous': ('ops.go', '\tstderr := slog.NewTextHandler(clientStderr, nil)', '\tstderr := slog.NewTextHandler(os.Stderr, nil)', ['review_z5_sweep_unread_stderr']),
    'stderr_queue_blocks': ('ops.go', '\tcase w.queue <- bytes.Clone(p):\n\tdefault:\n\t\tw.dropped.Add(1)\n\t}', '\tcase w.queue <- bytes.Clone(p):\n\t}', ['review_z5_sweep_unread_stderr']),
    # R9: release verification.
    'no_release_verify': ('install.sh', 'if [[ -n $activate ]]; then\n    verify\n', 'if [[ -n $activate ]]; then\n', ['review_r9_release_manifest']),
    # R10
    'no_quarantine': ('project.go', '\tindex.Env = append(os.Environ(), "GIT_OBJECT_DIRECTORY="+quarantine, "GIT_ALTERNATE_OBJECT_DIRECTORIES="+store)\n', '',
                      ['review_r10_pack_cleanup']),
    # Round one.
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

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
run in parallel (--jobs N at once, default all). A mutated tree that does not compile proves nothing: the
mutant is ERROR with the compiler's first lines, never HOLDS or NOT SHOWN, and
the run continues with the other mutants. The Go unit tests (go:TestName) run
from a test binary compiled before any scenario, so a compile (or vet) failure
of `go test` can never be read as a failing test.

Each mutant repository is a git repository with the fork submodule checked out
at the recorded commit (install.sh needs it), like a developer checkout: the
submodule is cloned from this checkout's own submodule directory, or, when a
git worktree left that empty, from the superproject's .git/modules/<fork> that
every worktree shares. A
scenario whose output carries a setup-failure signature (SETUP_SIGNATURES: a
missing commit, binary, toolchain...) proves nothing about the mutated
mechanism: the mutant is reported ERROR, never HOLDS, and the run stops (no
further mutant starts) and exits 2. A witness the tree no longer has runs nothing and
exits 0, and is ERROR by the same rule, so a dropped name cannot pass for a witness:
a scenario name integration_test.py does not define (its summary says total=0) and a
go:TestName internal/engine does not define (go test says no tests to run). The no-op
mutant NOOP_CONTROL (a change that alters nothing) always runs too: it must be
NOT SHOWN; if it HOLDS, the scenarios fail for a reason of the runner's, and the run
exits 2.

Nothing runs at import (a tool that loads this module starts no mutant, no
build and no mount); --list names every mutant without running one, and
--selftest builds only its two deliberately broken fixtures, in a temporary
WORKDIR, to prove that a tree which does not compile is ERROR, never HOLDS.

The fork binary is under the scratch root of the checkout
($OVERLAYFS_PIPELINE_SCRATCH, else CHECKOUT/.scratch/fuse-build; the trees
themselves are under WORKDIR).
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import tempfile
import threading
import sys
import time
from pathlib import Path

# The Go daemon's sources live under this directory; mutant entries name the
# file relative to it.
GO_DIR = 'internal/engine'  # R3: the engine is a library; cmd/ holds only the two main packages
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'tests'))
import scratch_paths  # noqa: E402  (host paths: $OVERLAYFS_PIPELINE_SCRATCH or CHECKOUT/.scratch)

MUTANTS = {
    # R4 and project namespaces.
    'no_path_chmod': ('git_source.go', '\treturn unix.Fchmod(fd, 0700)', '\treturn nil', ['review_w3_symlinked_path']),
    # R3: the inner supervisor is started through engineBin (the engine's own binary); the mutant floors that branch.
    'supervisor_not_namespace_init': ('supervisor.go', '\tif os.Getenv(supervisorInitEnv) == "" {\n\t\tself, err := engineBin()', '\tif false {\n\t\tself, err := engineBin()', ['review_s5_supervisor_killed']),
    'request_no_pid_namespace': ('supervisor.go', 'syscall.CLONE_NEWUSER | syscall.CLONE_NEWPID | syscall.CLONE_NEWNS,', 'syscall.CLONE_NEWUSER | syscall.CLONE_NEWNS,',
                                 ['review_r5_supervisor', 'review_s5_supervisor_killed']),
    'request_no_pdeathsig': ('supervisor.go', '\t\tPdeathsig:   syscall.SIGKILL,\n', '', ['review_s5_supervisor_killed']),
    # R6: daemon lifetime and limits.
    'no_shutdown_close': ('daemon.go', '\t\tfor conn := range conns {\n\t\t\tconn.Close()\n\t\t}\n', '', ['review_r6_daemon_lifetime']),
    'accept_error_fatal': ('daemon.go', '\t\t// EMFILE and the like: the connection stays queued; retry.\n',
                           '\t\treturn fmt.Errorf("daemon: accept: %w", err)\n', ['review_r6_daemon_lifetime']),
    'no_request_deadline': ('daemon.go', '\t_ = conn.SetReadDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))\n', '',
                            ['review_r6_request_limits']),
    'no_max_clients': ('daemon.go', 'func (a *admission) connect(uid uint32) (func(), string) {\n', 'func (a *admission) connect(uid uint32) (func(), string) {\n\treturn func() {}, ""\n',
                       ['review_r6_request_limits']),
    'descriptor_cap_per_message': ('daemon.go', '\t\tif len(files) > maxDescriptors {', '\t\tif false {', ['review_s3_descriptor_fragments']),
    # The reply's write deadline: a reply beyond the 212992-byte send buffer to a client that never reads held its
    # handler and slot until it closed (slice replydeadline measured it on a live daemon, through a sweep root
    # onlyNames then quoted unclipped). TestUnreadOversizedReply now sends a 400 KB start-gate refusal. The deadline
    # line is the one in handle's reply.
    'reply_no_write_deadline': ('daemon.go', '\t\t_ = conn.SetWriteDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))\n\t\t_, _ = conn.Write(append(data, \'\\n\'))\n\t}\n\t// An idle',
                                '\t\t_, _ = conn.Write(append(data, \'\\n\'))\n\t}\n\t// An idle', ['go:TestUnreadOversizedReply']),
    'no_ctrunc_check': ('daemon.go', '\t\tif err == nil && flags&unix.MSG_CTRUNC != 0 {', '\t\tif err == nil && flags&unix.MSG_CTRUNC != 0 && false {',
                        ['review_t4_truncated_descriptors']),
    'ctrunc_fds_not_taken': ('daemon.go', 'return req, files, fmt.Errorf("request carries more than %d descriptors in one message', 'return req, nil, fmt.Errorf("request carries more than %d descriptors in one message',
                             ['review_u1_truncated_fds_closed']),
    # Round 13.
    'sighup_kills_daemon': ('daemon.go', 'signal.Notify(signals, syscall.SIGHUP, syscall.SIGTERM, syscall.SIGINT, syscall.SIGUSR2)', 'signal.Notify(signals, syscall.SIGTERM, syscall.SIGINT, syscall.SIGUSR2)', ['review_p4_daemon_signals']),
    'daemon_stop_unlogged': ('daemon.go', '\t\t\tlogger.Info("daemon stopped")\n', '', ['review_p4_daemon_signals']),
    'streams_read_under_lock': ('git_source.go', '\tif modulesFD >= 0 {\n\t\tif modules, err = spool(cfg, modulesFD, "modules"); err != nil {\n\t\t\treturn err\n\t\t}\n\t\tdefer modules.Close()\n\t}\n\tlock, err := upLock(cfg, spec.Project, "bringing up")\n\tif err != nil {\n\t\treturn err\n\t}\n\tdefer lock.Close()',
                                '\tlock, err := upLock(cfg, spec.Project, "bringing up")\n\tif err != nil {\n\t\treturn err\n\t}\n\tdefer lock.Close()\n\tif modulesFD >= 0 {\n\t\tif modules, err = spool(cfg, modulesFD, "modules"); err != nil {\n\t\t\treturn err\n\t\t}\n\t\tdefer modules.Close()\n\t}',
                                ['review_s4_slow_modules_stream']),
    'client_flags_changed': ('modules.go', '\tbuf := make([]byte, 1<<20)\n\tvar total int64\n\tfor {\n\t\tfds :=', '\t_ = unix.SetNonblock(fd, true)\n\tbuf := make([]byte, 1<<20)\n\tvar total int64\n\tfor {\n\t\tfds :=', ['review_x20_client_flags']),
    'seed_not_leased': ('git_source.go', 'if lease, err = acquireLease(cfg, probe.prefix(epoch)+current, unix.LOCK_SH); err != nil {',
                        'if lease, err = os.Open(os.DevNull); err != nil {', ['review_w1c_seed_kept_until_active']),
    'path_follows_symlinks': ('git_source.go', 'Resolve: unix.RESOLVE_NO_SYMLINKS}', 'Resolve: 0}', ['review_w3_symlinked_path']),
    'reserved_prefixes_allowed': ('project.go', '\tfor _, prefix := range reservedPrefixes {', '\tfor _, prefix := range []string{} {', ['review_w4_reserved_names']),
    'noop_up_takes_locks': ('git_source.go', '\tif oldErr == nil && old.state.File == string(data) && !fresh && !advanced && epoch == old.state.Epoch {', '\tif false {',
                            ['review_y1_up_behind_maintenance']),
    'activation_short_wait': ('git_source.go', 'unix.LOCK_SH, cfg.lockWait(), "maintenance")', 'unix.LOCK_SH, cfg.lockTimeout(), "maintenance")',
                              ['review_y1_up_behind_maintenance']),
    'generation_git_unbounded': ('git_base.go', 'out, err := sessionCommandContext(ctx, "git", "-C", p.repo, "rev-list", "--first-parent", "--max-count=256", publishedRef', 'out, err := sessionCommandContext(context.Background(), "git", "-C", p.repo, "rev-list", "--first-parent", "--max-count=256", publishedRef',
                                 ['review_z2_sweep_hung_git']),
    # R9: release verification.
    'no_release_verify': ('install.sh', 'if [[ -n $activate ]]; then\n    verify\n', 'if [[ -n $activate ]]; then\n', ['review_r9_release_manifest']),
    # Release review round 1.
    'rel1_legacy_worktree_claim_ignored': ('git_source.go', '\t\t\tif strings.HasPrefix(entry, legacyWorktreeClaimPrefix) {', '\t\t\tif false {', ['release1_worktree_claims']),
    # Release review round 2.
    'xr_resolver_any_target': ('isolation.go', '\t_ = target\n\treturn []string{"/run/systemd/resolve"}', '\tdirs := []string{"/run/systemd/resolve"}\n\tif d := filepath.Dir(target); strings.HasPrefix(d+"/", "/run/systemd/") && d != dirs[0] {\n\t\tdirs = append(dirs, d)\n\t}\n\treturn dirs', ['go:TestResolverDirs']),
    'engine_names_a_project': ('main.go', 'package engine', 'package engine\n\n// tuned for openhrs', ['engine_has_no_project_identifiers']),
    # gpt on a5c8978: P1 the mark of a refused build, P2 a write racing the flush.
    'p2_queue_after_close': ('ops.go', "	if w.closed {\n		return\n	}\n", "", ['go:TestAsyncWriterWriteAfterFlush']),
    # R7 restart policy (owner's ruling 2026-12-08).
    'rp_no_recovery': ('daemon.go', "	if err := recoverStore(cfg); err != nil {", "	if err := error(nil); err != nil {", ['review_r7_recovery_kill_points']),
    'rpx_up_waits': ('project.go', '\treturn upLockWithin(cfg, name, what, 0)\n', '\treturn upLockWithin(cfg, name, what, cfg.lockWait())\n', ['review_r7_up_exclusive']),
    'rpx_ps_no_activity': ('project.go', "	return fmt.Sprintf(\"%s, pid %d, since %s\", held.What, held.PID, held.Since)", "	return \"\"", ['review_r7_up_exclusive']),
    'rpx_stale_lease_kept': ('storeloss.go', "	dropStaleLeases(ctx, cfg)\n", "", ['review_r7_up_exclusive']),
    # Hygiene slice: no test hooks in a release, a verified release at start, loud selftest prerequisites.
    'hy_env_not_stripped': ('hooks_release.go', '\t\tif !strings.Contains(name, "_TEST_") {', '\t\tif name != "" || true {', ['go:TestScrubEnvStripsTestVariables']),
    'hy_checksum_check_removed': ('deploy/overlayfs-pipeline.service', "ExecStartPre=/bin/sh -c 'cd @PREFIX@/current && /usr/bin/sha256sum --quiet --strict -c SHA256SUMS &&", "ExecStartPre=/bin/sh -c 'cd @PREFIX@/current && true &&", ['hygiene_unit_verifies_release']),
    'hy_state_format_bricks': ('daemon.go', '\tif formatErr != nil {\n\t\treturn refuseAll(ctx, cfg, listener, formatErr)', '\tif formatErr != nil {\n\t\treturn formatErr', ['hygiene_identity']),
    'hy_no_forward_migration': ('identity.go', '\t\tif err := steps[v](cfg); err != nil {', '\t\tif err := error(nil); err != nil {', ['go:TestStateFormatMigration']),
    'hy_record_before_format_check': ('daemon.go', '\t// An older state is migrated before anything reads it.', '\t_ = writeDaemonRecord(cfg)\n\t// An older state is migrated before anything reads it.', ['hygiene_identity']),
    'hy_refusals_serialised': ('daemon.go', '\t\tgo func() {\n\t\t\tdefer func() { conn.Close(); <-slots }()', '\t\tfunc() {\n\t\t\tdefer func() { conn.Close(); <-slots }()', ['hygiene_identity']),
    # Loss record, serving through a failed recovery, durable restore state, boot-keyed reset.
    'lr_record_overwritten': ('storeloss.go', "os.O_CREATE|os.O_WRONLY|os.O_APPEND", "os.O_CREATE|os.O_WRONLY|os.O_TRUNC", ['review_r7_loss_journal']),
    'lr_stale_adopt_mark_kept': ('storeloss.go', "\t\tif mark := readTrim(adoptPendingPath(cfg)); mark != \"\" {", "\t\tif mark := readTrim(adoptPendingPath(cfg)); false && mark != \"\" {", ['review_r7_loss_journal']),
    # The readiness exchange: a connect-only check reports serving for a plugin server that never answers.
    'readiness_connect_only': ('daemon.go', "\tgo func() { ready <- pluginAnswers(ctx, cfg) }()", "\tgo func() {\n\t\tc, err := net.Dial(\"unix\", cfg.Socket)\n\t\tif err == nil {\n\t\t\tc.Close()\n\t\t}\n\t\tready <- err\n\t}()", ['plugin_readiness_exchange']),
    # Inner layers are masked at run time by the outer ones: the structural test catches them.
    'te_supervisor_command_without_setsid': ('supervisor.go', ',\n\t\tSys: &syscall.SysProcAttr{Setsid: true}})', '})', ['go:TestSpawnsLeadSessions']),
    'te_inner_supervisor_without_setsid': ('supervisor.go', '\t\t\tSetsid:      true, // kill(0) of the request stays inside it\n', '', ['go:TestSpawnsLeadSessions']),
    'te_git_inline': ('modules.go', '\t\t\t\tgit := exec.Command("git", args...)\n\t\t\t\tgit.SysProcAttr = &syscall.SysProcAttr{Setsid: true} // see TestSpawnsLeadSessions\n\t\t\t\tif out, err := git.CombinedOutput(); err != nil {', '\t\t\t\tif out, err := exec.Command("git", args...).CombinedOutput(); err != nil {', ['go:TestSpawnsLeadSessions']),
    'te_session_helper_no_setsid': ('ops.go', '\tcmd := exec.Command(name, args...)\n\tcmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}', '\tcmd := exec.Command(name, args...)\n\tcmd.SysProcAttr = &syscall.SysProcAttr{}', ['go:TestSpawnsLeadSessions']),
    'te_gate_attr_not_copied': ('main.go', '\tgated.SysProcAttr, gated.Dir, gated.ExtraFiles = cmd.SysProcAttr, cmd.Dir, []*os.File{gateR}', '\tgated.Dir, gated.ExtraFiles = cmd.Dir, []*os.File{gateR}', ['go:TestSpawnsLeadSessions']),
    'readonly_no_plugin_deadline': ('main.go', '\tprobeCtx, cancel := context.WithTimeout(context.Background(), cfg.readonlyPluginTimeout())\n', '\tprobeCtx, cancel := context.WithCancel(context.Background())\n', ['review_readonly_plugin_hang']),
    'readonly_timeout_not_configurable': ('config.go', '\treturn time.Duration(c.ReadonlyPluginTimeoutSeconds) * time.Second\n', '\treturn 10 * time.Second\n', ['review_readonly_plugin_hang']),
    # Review G-2: hung filesystem calls are bounded and coalesced per operation.
    # slice-hygiene3 review H11: the fsguard of a read-only command is the fs-read helper's timeout (fsread.go).
    'fs_call_unbounded': ('fsread.go', '\t\tcase <-deadline.C:\n\t\t\t_ = unix.Kill(-cmd.Process.Pid, unix.SIGKILL)\n', '\t\tcase <-make(chan time.Time):\n\t\t\t_ = unix.Kill(-cmd.Process.Pid, unix.SIGKILL)\n', ['go:TestStatusHungHeadRead', 'go:TestStatusHungReadGroups', 'go:TestReadOnlyCommandHelper']),
    'fs_call_per_request': ('fsguard.go', '\tc := fsCalls.inFlight[op]\n\tif c == nil {', '\tc := fsCalls.inFlight[op]\n\tif true {', ['go:TestBoundedFSHung']),
    # O7 rollback: the target release must accept the state on disk.
    'o7_rollback_unchecked': ('install.sh', '    if ! check=$("${as_service[@]}" "$release/workspaced" check-state -config "$config" 2>&1); then', '    if ! check=unchecked; then', ['review_o7_rollback']),
    # compose.go's down moved to git_source.go (then git_source.go, f03293a); review_h1_down_drains went with the train (slice adoptfix).
    'h_down_releases_snapshots': ('git_source.go', '\tif purge {\n\t\t// The purge removes the folder-private', '\tif true {\n\t\t// The purge removes the folder-private', ['review_r4_project_kill_points', 'review_r4_existing_up_kill_points']),
    # Self-balancing (B1-B4, B8; slice spaceloop).
    'sl_no_background_loop': ('spaceloop.go', "\tgo l.loop(ctx)\n", "\t_ = l.loop\n", ['spaceloop_reclaim_idle']),
    'sl_reclaim_order_reversed': ('spaceloop.go', "\tfor _, step := range l.steps {", "\tfor _, step := range slices.Backward(l.steps) {",
                                  ['go:TestSpaceReclaimOrder']),
    'sl_reservation_ignored': ('spaceloop.go', "kind: kind, project: project, key: key, reserve: reserve,", "kind: kind, project: project, key: key, reserve: 0,",
                               ['go:TestSpaceReservationRefuses']),
    'sl_inodes_unchecked': ('spaceloop.go', "\t\tif v.FreeInodes < ti.Critical+ti.Low+1 {", "\t\tif false {", ['go:TestSpaceInodesNamed']),
    'sl_fuse_limit_off': ('spaceloop.go', "\t\tif s.FuseMounts+creating > s.FuseMountMax {", "\t\tif false {",
                          ['go:TestSpaceFuseMountLimit']),
    'sl_default_zero': ('spaceloop.go', "\tr, basis := max(floor, 1), \"default\"", "\tr, basis := uint64(0), \"default\"", ['go:TestSpaceDefaultReservation']),
    'sl_folder_released_at_create': ('spaceloop.go', "\tif ok {\n\t\tj.created = true\n", "\tif ok {\n\t\tdelete(l.live, j.id)\n",
                                       ['go:TestSpaceFolderLifetime']),
    'sl_memory_not_admitted': ('spaceloop.go', "\t\tbooked, n := l.sums(0, j)\n\t\tif s.MemHeadroom < satAdd(booked, tb.Critical+tb.Low+1) {", "\t\tbooked, n := l.sums(0, j)\n\t\tif false {",
                               ['go:TestSpaceMemoryAdmission']),
    # F27: the reservation's measured peaks (remember and l.history) went with their last producer in 458befe;
    # the warm tree is what a job is measured from, and it stays over the default floor.
    # Review of 366ad7e4d7fc (gpt-5.6-sol): sums saturate. (SP-2's worktree upper and cache trim went with the
    # worktree ledger in c47dcbc.)
    # (SP-1, the job cgroups' shmem + anon accounting, and SP-3, no delegation -> 78, went with the land/exec job
    # cgroups in slice train2; their mutants sl_reserve_counts_page_cache and sl_oom_event_fails_job with them.)
    'sl_oom_protected_jobs': ('supervisor.go', "\tif os.Getenv(supervisorInitEnv) == \"\" {\n\t\tkillableByOOM()\n\t}\n", "", ['spaceloop_job_oom_killable']),
    'sl_sum_wraps': ('spaceloop.go', "\t\t\ttotal = satAdd(total, j.booked())\n\t\t\tn++\n\t\t}\n\t}\n\tfor _, j := range l.queue {",
                     "\t\t\ttotal += j.booked()\n\t\t\tn++\n\t\t}\n\t}\n\tfor _, j := range l.queue {", ['go:TestSpaceSumSaturates']),
    # status breakdown: the cache volumes are measured; without it they vanish into outside_engine.
    'breakdown_omits_consumer': ('breakdown.go', '\tw.measure(cfg.View, "store.temporary", "", temp, nil)\n', '\t_ = temp\n', ['go:TestSpaceBreakdownSums']),
    'lb_unit_no_per_uid': ('daemon.go', "\tif a.generalByUID[uid] >= a.perUID {", "\tif false {", ['go:TestAdmissionCaps']),
    'e5b_gone_phase_dropped': ('explain.go', '		if s.phase != "" {\n			s.outcome += " during " + s.phase\n		}\n', '', ['go:TestSummarizeClientGone']),
    # Third review of slice explain (owner's ruling A): no argv in the readable log, targets checked, decoded redaction.
    'x2_argv_inline': ('argv.go', '			return slog.Attr{Key: a.Key, Value: redactedArgv(list, ref, a.Key == "argv")}', '			return a', ['go:TestRedactingHandler']),
    'x4_raw_text_redaction': ('explain.go', '		redactFreeText(r.fields, hide)\n', '		_, _ = r, hide\n', ['go:TestExplainDedentsOldExecText']),
    'x5_utf8_cut_by_bytes': ('argv.go', '	for n > 0 && !utf8.RuneStart(s[n]) {', '	for n > 0 && false && !utf8.RuneStart(s[n]) {', ['go:TestCommandRedaction']),
    # R4/I5: journal-points is the export of the kill hooks in the source; R1 counts effective calls.
    'jp_point_unexported': ('journalpoints.go', '"boot-reset", "boot-id")', '"boot-id")', ['r4_journal_points_exported']),
    'unit_grants_setuid': ('deploy/overlayfs-pipeline.service', 'User=@NAME@\n', 'User=@NAME@\nAmbientCapabilities=CAP_SETUID CAP_SETGID\n', ['go:TestUnitsGrantNoCapabilities']),
    # R4 daemon slice: kill points of writeStoreID, down -purge, writeAtomic finished by the automatic passes.
    'r4d_store_id_unfinished': ('storeloss.go', "\tif err := finishStoreID(cfg); err != nil {\n\t\treturn err\n\t}\n", "", ['review_r4_daemon_kill_points']),
    'r4d_purge_not_journaled': ('git_source.go', "\t\tif err := writePurgeJournal(cfg, name, paths); err != nil {", "\t\tif err := error(nil); err != nil || paths == nil {", ['review_r4_daemon_kill_points']),
    # r4d_purge_not_finished, r4d_git_locks_kept re-pointed by integrate-g10: slice-r4-none added finishArchives and
    # sweepIncoming (2783b6b, fec4450) beside the calls they remove; same mutations on the new text.
    'r4d_purge_not_finished': ('journal.go', "\tfinishPurges(cfg)\n\tfinishArchives(cfg)\n", "\tfinishArchives(cfg)\n", ['review_r4_daemon_kill_points', 'review_r4_maintenance_round']),
    'r4d_atomic_temps_kept': ('journal.go', "\tsweepAtomicTemps(cfg)\n\tsweepGitLocks(cfg)\n", "\tsweepGitLocks(cfg)\n", ['review_r4_daemon_kill_points']),
    'r4d_round_not_periodic': ('daemon.go', "\t\t\t\trecoveryPass(ctx, cfg)\n\t\t\t\tagentChannelsPtr", "\t\t\t\tagentChannelsPtr", ['review_r4_maintenance_round']),
    'r4d_purge_round_unlocked': ('journal.go', "\tlock, err := upLock(cfg, name, \"finishing a purge\")\n\tif err != nil {\n\t\treturn err\n\t}\n\tdefer lock.Close()\n", "", ['review_r4_maintenance_round']),
    'r4d_git_locks_kept': ('journal.go', "\tsweepGitLocks(cfg)\n\tsweepIncoming(cfg)\n", "\tsweepIncoming(cfg)\n", ['review_r4_stale_git_locks']),
    'r4d_git_lock_age_ignored': ('journal.go', "var gitLockAge = time.Hour", "var gitLockAge = time.Duration(0)", ['review_r4_stale_git_locks']),
    'dur_mirror_no_fsync': ('modules.go', '\t\t\t\t{"-C", mirror, "config", "core.fsync", gitFsync},\n', '', ['review_b9_mirror_fsync']),
    # B1 of the activation rehearsal: a config without restore_timeout_seconds (or 0) means 1800, not a refusal.
    'restore_timeout_zero_rejected': ('config.go', '\tif c.RestoreTimeoutSeconds < 0 {', '\tif c.RestoreTimeoutSeconds < 1 {', ['go:TestRestoreTimeoutDefault']),
    # Review F4: the fork's FUSE binary in releases (bin/SHA256SUMS, the default FUSE path).
    'bin_unverified_install': ('install.sh', '    [[ ! -e $release/bin ]] ||\n', '    true ||\n', ['install_ships_fork_fuse']),
    'bin_unverified_unit': ('deploy/overlayfs-pipeline.service', 'test ! -e bin ||', 'true ||', ['hygiene_unit_verifies_release']),
    # A readiness timeout stops the attempt's plugin server before the attempt fails (re-review item 2).
    'slow_open_server_not_stopped': ('daemon.go', '\t\tstopServe()\n\t\t<-ended\n', '', ['plugin_slow_store_open']),
    # Re-review items 3, 4: FUSE build identity and the clients' stable FUSE path.
    'stable_fuse_unchecked': ('install.sh', '        "${sudo[@]}" cmp -s "$release/bin/fuse-overlayfs" "$stable" ||', '        true ||', ['install_ships_fork_fuse']),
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
    # daemon_oom_protected_parent starts the daemon in an OOMScoreAdjust=-1000 unit (sudo): memory_runaway_capped
    # inherits the harness's score and showed nothing outside an OOM-protected session (signed-lists6).
    'daemon_oom_protected': ('daemon.go', '\tkillableByOOM()\n\ttheCgroups = setupJobCgroups()', '\ttheCgroups = setupJobCgroups()',
                             ['daemon_oom_protected_parent']),
    'memory_thresholds_from_store': ('spaceloop.go', 'func (s spaceSample) memory() thresholds { return thresholdsFor(s.MemSize, lowBytesCap) }',
                                     'func (s spaceSample) memory() thresholds { return s.FS[0].bytes() }', ['go:TestSpaceMemoryThresholdsFromMemory']),
    'reservation_uncapped': ('spaceloop.go', '\t\tif c, why := l.ceiling(kind, project); c != 0 && r > c {', '\t\tif c, why := l.ceiling(kind, project); false && c != 0 && r > c {',
                             ['go:TestSpaceReservationCeiling']),
    # slice hygiene3: status reads and the gate's project load go through the fsguard.
    'hy3_fsread_no_inflight_mark': ('fsread.go', '\t\tif !abstractListening(name + "/abandoned") {\n\t\t\treturn nil\n\t\t}\n', '\t\tif true {\n\t\t\treturn nil\n\t\t}\n', ['go:TestFSReadOneInFlight', 'go:TestReadOnlyCommandHelper']),
    'hy3_status_format_unbounded': ('fsread.go', '\tvar found int\n\terr := fsRead(cfg, cfg.path, "format", cfg.fsTimeout(), &found)\n', '\tfound, err := checkStateFormat(cfg)\n', ['go:TestStateFormatHungBounded']),
    'hy3_gate_load_unbounded': ('storeloss.go', 'boundedFS("load project "+name+" (its record and file in "+cfg.Projects+")", cfg.fsTimeout(), func() (*project, error) { return loadProject(cfg, name) })', 'loadProject(cfg, name)', ['go:TestRuntimeGateHungProjectLoad']),
    # R4/B6 slice r4-chain: chain and store steps, the client's restore_reaping reruns, uppers leftovers.
    'r4ch_flat_locks_kept': ('gc.go', "\t\tif os.Remove(path) == nil {\n\t\t\tremoved++\n\t\t}\n\t\tprobed.Close()", "\t\tprobed.Close()", ['go:TestPruneFlatLocks']),
    'r4ch_lock_inode_unchecked': ('ops.go', "unix.Stat(path, &current) == nil && held.Ino == current.Ino {\n\t\t\treturn file, nil", "unix.Stat(path, &current) == nil && held.Ino == current.Ino || true {\n\t\t\treturn file, nil", ['go:TestPruneFlatLocks']),
    # r4c_restore_temps_kept re-pointed by integrate-g10: slice-r4-none (2783b6b) appended archiveDir(cfg) to that line.
    'r4c_restore_temps_kept': ('journal.go', '\t\tfilepath.Join(cfg.State, "restore"), archiveDir(cfg),\n', '\t\tarchiveDir(cfg),\n', ['go:TestSweepAtomicTempsR4Chain']),
    # R4/B6 slice r4-chain (re-applied on main; r4c_* of the old branch renamed r4k_* because main took the r4c_ prefix).
    'r4k_flat_locks_kept': ('gc.go', '\t\tif os.Remove(path) == nil {\n\t\t\tremoved++\n\t\t}\n\t\tprobed.Close()', '\t\tprobed.Close()', ['go:TestPruneFlatLocks']),
    'r4k_lock_inode_unchecked': ('ops.go', 'unix.Stat(path, &current) == nil && held.Ino == current.Ino {\n\t\t\treturn file, nil', 'unix.Stat(path, &current) == nil && held.Ino == current.Ino || true {\n\t\t\treturn file, nil', ['go:TestPruneFlatLocks']),
    # slice-auditbound: the daemon writes the audit log itself, unbounded (appendBatch opens the
    # rotating log and writes in its own goroutine instead of through the bounded audit-append
    # helper). With the log filesystem frozen that write hangs in the kernel, no drop is ever
    # counted, and the real-hang selftest's audit section fails it.
    'ab_audit_written_by_daemon': ('auditbound.go', '\treturn auditAppendViaHelper(a.cfg, records, argvs, a.cfg.fsTimeout())',
        '\tfile, err := openRotatingPath(a.cfg, a.cfg.LogFile, auditLogMode)\n\tif err != nil {\n\t\treturn err\n\t}\n\tdefer file.Close()\n\tfor _, r := range records {\n\t\tif _, err := file.Write([]byte(r)); err != nil {\n\t\t\treturn err\n\t\t}\n\t}\n\treturn nil', ['auditbound_dstate_selftest']),
    # `folder adopt-worktree` (folder_adopt_worktree.go; slice adoptfix, review signed-lists6): no name the client
    # creates may outlive a SIGKILL. The reply files are named again (CreateTemp in TMPDIR, as before beside <uppers>).
    # The aside root of unregistered git registrations is not emptied: a kill between rename and delete leaks it.
}


# Output that means a scenario failed before reaching what it tests.
SETUP_SIGNATURES = (
    r'records no commit for third_party/fuse-overlayfs',
    r'third_party/fuse-overlayfs lacks commit',
    r'third_party/fuse-overlayfs is not at the recorded commit',
    r'third_party/fuse-overlayfs has local changes',
    r'no cmake for user',
    r'no ninja for user',
    r'is not a test build',
    r'needs passwordless sudo',
)
# Only for integration scenarios: their daemons admit on the host's memory, so a refusal there is the host
# (too many mutants at once, B3 admission). A go: unit test feeds synthetic samples, and the refusal text is
# what its assertions print (memory_thresholds_from_store fails TestSpaceMemoryThresholdsFromMemory with it).
SCENARIO_SETUP_SIGNATURES = (
    r'admission refused \(memory\)',
)
# The harness's summary when -k named no scenario of the tree: it runs nothing and exits 0, which the block
# below would read as the scenario passing. A name a rewrite dropped from integration_test.py is a broken
# manifest, not a witness (74cd3ca removed the handover_activation scenario and left it named here). Only
# integration_test.py prints this line; no go: test does (grep 'total=' internal/engine/*_test.go is empty).
NO_SCENARIO = 'total=0 passed=0 failed=0'
# The same silent pass for a go: witness: `bs.test -test.run ^Name$` with no such test prints this line and exits
# 0. Only the Go test binary of the package prints it.
NO_TEST = 'testing: warning: no tests to run'

# The self-check: a mutant that changes nothing, over scenarios that use install.sh and a Go test.
NOOP_CONTROL = 'noop_control'
MUTANTS[NOOP_CONTROL] = ('README.md', '\n## Operations\n', '\n## Operations\n',
                         ['review_r9_release_manifest', 'review_o7_rollback', 'go:TestFlagValuePairs'])

# The fixtures of --selftest: a tree that does not compile must be ERROR with the compiler's own text, never HOLDS
# or NOT SHOWN (the defect 0f4730e fixed: go:TestName scenarios ran through `go test`, which folds a test-file
# compile failure into the failing-test exit, so a broken mutant read as HOLDS). They are not MUTANTS: they are a
# broken tree on purpose, and only --selftest adds them, in its own process.
SELFTEST_FIXTURES = {
    # The package itself does not compile: an undefined identifier.
    'fixture_no_compile': ('publication.go', 'func publishHead(state, expected, next string) error {\n',
                           'var _ = undefinedByFixture\n\nfunc publishHead(state, expected, next string) error {\n',
                           ['go:TestSpaceReclaimOrder']),
    # Only the test files do not compile: `go build` passes, `go test -c` fails to build.
    'fixture_test_no_compile': ('spaceloop_test.go', 'func TestSpaceReclaimOrder(t *testing.T) {\n',
                                'func TestSpaceReclaimOrder(t *testing.T) {\n\tundefinedByFixture()\n',
                                ['go:TestSpaceReclaimOrder']),
}
# The compiler's own text either fixture must carry in its ERROR verdict: the name they inject, undefined.
SELFTEST_COMPILER_TEXT = 'undefinedByFixture'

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


def submodule_repository(src, fork):
    """(the repository to clone the submodule at FORK from, None), or (None, why there is none and what fixes it).

    A checkout has the submodule's repository in its own directory. A git worktree leaves that directory empty,
    but the submodule's repository is the superproject's (.git/modules/<fork>), shared by every worktree, so a
    worktree needs no second checkout. Neither present: the message names the fix."""
    if (src / fork / '.git').exists():
        return src / fork, None
    common = Path(subprocess.run(['git', '-C', str(src), 'rev-parse', '--git-common-dir'],
                                 capture_output=True, text=True, check=True).stdout.strip())
    modules = (common if common.is_absolute() else src / common) / 'modules' / fork
    if (modules / 'HEAD').exists():
        return modules, None
    return None, (f'{src}/{fork} is not a git repository and {modules} does not exist; that submodule was '
                  f'never initialized here. Initialize it in a checkout of this repository '
                  f'(git -C {src} submodule update --init {fork}) and run the mutants from that checkout')


def run(name, work, src, binary_dir):
    file, old, new, scenarios = MUTANTS[name]
    if STOP.is_set():
        return name, 'SKIPPED', 'the run stopped on a setup failure'
    tree = work / name
    subprocess.run(['rm', '-rf', tree], check=True)
    tree.mkdir(parents=True)
    subprocess.run(f'git -C {src} archive HEAD | tar -x -C {tree}', shell=True, check=True)
    # Every gitlink third_party/ records, as a checkout of its recorded commit: git archive leaves submodules
    # out, install.sh builds the fork and refuses a HEAD whose submodule is not at that commit, and a mutant of
    # the fork edits it. Every other mutant runs with the fork binary of the recorded commit.
    fork = 'third_party/fuse-overlayfs'
    links = subprocess.run(['git', '-C', str(src), 'ls-tree', 'HEAD', 'third_party/'], capture_output=True, text=True, check=True).stdout
    submodules = []
    for line in links.splitlines():
        meta, path = line.split('\t', 1)
        mode, kind, sha = meta.split()
        if kind == 'commit' and mode == '160000':
            submodules.append((path, sha))
    recorded = dict(submodules)[fork]
    fuse = Path(scratch_paths.scratch_root(src) / 'fuse-build' / f'fuse-overlayfs-{recorded[:12]}')
    for path, sha in submodules:
        source, why = submodule_repository(src, path)
        if source is None:                            # no repository to clone from: no mutant can be judged
            STOP.set()
            return name, 'ERROR', f'setup: {why}'
        subprocess.run(['rm', '-rf', tree / path], check=True)
        subprocess.run(['git', 'clone', '-q', '--shared', '--no-checkout', source, tree / path], check=True)
        subprocess.run(['git', '-C', tree / path, 'checkout', '-q', '--detach', sha], check=True)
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
    # Every gitlink the source records is written into the index explicitly: git add -A records the fork
    # (a checkout) but not a submodule the archive left as an empty directory, and install.sh refuses a HEAD
    # that records no commit for one of them (third_party/bubblewrap, third_party/fuse-overlayfs).
    subprocess.run('git init -q .', shell=True, cwd=tree, check=True, env=genv)
    for path, sha in submodules:
        subprocess.run(['git', '-C', str(tree), 'update-index', '--add', '--cacheinfo', f'160000,{sha},{path}'], check=True, env=genv)
    subprocess.run('git add -A 2>/dev/null && git commit -qm "mutant {name}"', shell=True, cwd=tree, check=True, env=genv)
    recorded_links = subprocess.run(['git', '-C', tree, 'ls-tree', 'HEAD', 'third_party/'], capture_output=True, text=True, check=True).stdout
    if sorted(recorded_links.splitlines()) != sorted(links.splitlines()):
        STOP.set()
        return name, 'ERROR', f'setup: the mutant repository records {recorded_links.split() or "no"} gitlinks, the source {links.split() or "none"}'

    log = work / f'{name}.log'
    log.write_text('')
    goenv = dict(os.environ, GO111MODULE='on')
    # The two programs of the tree (R3): workspaced runs the daemon and the scenarios'
    # service-side commands, workspace the user's. install.sh names them the same way.
    err = build_step(['go', 'build', '-tags', 'testhooks', '-o', tree / 'bs', './cmd/workspaced'], tree, goenv, log, 'go build')
    if err is None:
        err = build_step(['go', 'build', '-tags', 'testhooks', '-o', tree / 'workspace', './cmd/workspace'], tree, goenv, log, 'go build')
    if err is None and any(s.startswith('go:') for s in scenarios):
        # The test binary, compiled once: `go test` would fold a compile or
        # vet failure into the same non-zero exit as a failing test.
        err = build_step(['go', 'test', '-c', '-vet=off', '-o', tree / 'bs.test', './' + GO_DIR], tree, goenv, log, 'go test -c')
    if err is None and file.startswith(fork + '/'):
        # The fork is C++ (CMake, C++23, Ninja): the mutated tree's own source
        # is built, so a mutant's edit is what the scenarios run.
        target = work / 'fuse-target' / name
        err = build_step(['cmake', '-S', str(tree / fork), '-B', str(target), '-G', 'Ninja',
                          '-DCMAKE_BUILD_TYPE=Release'], tree, dict(os.environ), log, 'cmake configure of the fork')
        if err is None:
            err = build_step(['ninja', '-C', str(target), 'fuse-overlayfs'], tree, dict(os.environ), log, 'build of the fork')
        fuse = target / 'fuse-overlayfs'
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
            if NO_SCENARIO in text:
                STOP.set()
                return name, 'ERROR', (f'setup: {scenario} names no scenario of this tree\'s integration_test.py '
                                       f'(the harness reported {NO_SCENARIO!r}); it cannot judge {name} (log {log})')
            if NO_TEST in text:
                STOP.set()
                return name, 'ERROR', (f'setup: {scenario} names no test of the mutated tree (the test binary '
                                       f'reported {NO_TEST!r}); it cannot judge {name} (log {log})')
            if r.returncode:
                hit = next((sig for sig in SETUP_SIGNATURES + (() if scenario.startswith('go:') else SCENARIO_SETUP_SIGNATURES) if re.search(sig, text)), None)
                if hit:
                    STOP.set()
                    return name, 'ERROR', f'setup: {scenario} failed with the setup-failure signature {hit!r}, not at its assertions (log {log})'
                failed.append(scenario)
    if failed:
        return name, 'HOLDS', f'failing without it: {" ".join(failed)} (log {log})'
    return name, 'NOT SHOWN', f'all of {" ".join(scenarios)} pass without it (log {log})'


def selftest():
    """Prove, through run() itself, that a mutant whose tree does not compile is ERROR carrying the compiler's
    text, never HOLDS or NOT SHOWN.

    The two SELFTEST_FIXTURES run in parallel in a temporary WORKDIR. They need what any mutant needs (this
    checkout's fork submodule as a repository, a Go toolchain and module cache); their build fails before any
    scenario, so no FUSE binary and no daemon is involved. A green run removes the trees; a red one keeps them.
    """
    src = Path(__file__).resolve().parent.parent
    MUTANTS.update(SELFTEST_FIXTURES)
    work = Path(tempfile.mkdtemp(prefix='negative-controls-selftest-'))
    started = time.monotonic()
    try:
        with concurrent.futures.ThreadPoolExecutor(len(SELFTEST_FIXTURES)) as pool:
            results = list(pool.map(lambda n: run(n, work, src, None), SELFTEST_FIXTURES))
    except BaseException:
        shutil.rmtree(work, ignore_errors=True)
        raise
    passed = 0
    for name, verdict, detail in results:
        ok = verdict == 'ERROR' and SELFTEST_COMPILER_TEXT in detail
        passed += ok
        print(f'{"PASS" if ok else "FAIL"} {name}: expected ERROR carrying {SELFTEST_COMPILER_TEXT!r}, '
              f'got {verdict}: {detail}')
    print(f'selftest total={len(results)} passed={passed} failed={len(results) - passed} '
          f'took={time.monotonic() - started:.1f}s')
    if passed == len(results):
        shutil.rmtree(work, ignore_errors=True)
    else:
        print(f'selftest: the trees and logs of the failed fixtures stay under {work}')
    return 0 if passed == len(results) else 1


def main():
    ap = argparse.ArgumentParser(description='Remove one protection at a time and show that the integration '
                                             'scenario guarding it fails. Without NAME every mutant runs.')
    ap.add_argument('workdir', type=Path, nargs='?', help='each mutant is unpacked into WORKDIR/<name> and built there')
    ap.add_argument('names', nargs='*', metavar='NAME', help='mutants to run (default: all, see --list)')
    ap.add_argument('--jobs', type=int, metavar='N',
                    help='mutants to run at once (default: all of them, which needs a large host)')
    ap.add_argument('--list', action='store_true', help='list the mutant names and their scenarios, run nothing')
    ap.add_argument('--selftest', action='store_true',
                    help='on a temporary WORKDIR, prove a mutant whose tree does not compile is ERROR, then exit')
    args = ap.parse_args()
    if args.list:
        for name, (file, _, _, scenarios) in MUTANTS.items():
            print(f'{name}\t{file}\t{" ".join(scenarios)}')
        return 0
    if args.selftest:
        return selftest()
    if args.jobs is not None and args.jobs < 1:
        ap.error('--jobs must be at least 1')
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
    with concurrent.futures.ThreadPoolExecutor(args.jobs or len(names) + 1) as pool:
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

package main

// journal-points (ENGINE-GOALS I5): every kill point of every destructive
// engine action, for the R4 tests. A kill point is a step at which a test
// SIGKILLs the acting process through an environment variable; after a
// restart the action must end rolled back or rolled forward.
//
// This table is the export, not the inventory: tests/destructive-inventory.txt
// is derived from the source by a reviewer, and the scenario
// r4_journal_points_exported checks this table against the kill hooks found in
// the source (worktree.py kill_point/phase/WT_TEST_KILL_AT, storeKillPoint).

import (
	"fmt"
	"io"
	"strings"
)

type journalPoint struct {
	family, point, env string
	sites              []string // FILE:Class.method or FILE:func that holds the hook
}

// The kill hooks exist only in the test build (hooks_test_build.go; a
// release strips every *_TEST_* variable from what it runs and has no
// daemon hook): a release names none.
var (
	envImport = testHookEnv("WT_TEST_KILL_AT")
	envStore  = testHookEnv("WTP_TEST_KILL_AT")
	envDaemon = testHookEnv(testHookPrefix + "STORE_KILL_AT")
	// killPoint (journal.go): the daemon's destructive actions (slice
	// r4-daemon); BUILD_SNAPSHOTTER_TEST_KILL_ONCE limits it to one process.
	envKill = testHookEnv(testHookPrefix + "KILL_AT")
)

func journalPoints() []journalPoint {
	var out []journalPoint
	add := func(family, env string, sites []string, points ...string) {
		for _, p := range points {
			out = append(out, journalPoint{family, p, env, sites})
		}
	}
	importTxn := []string{"worktree.py:Client.import_txn"}
	add("import", envImport, importTxn, "preparing", "staged", "detaching", "frozen", "mounted")
	add("unimport", envImport, []string{"worktree.py:Client.unimport"}, "unimporting")
	add("unimport", envImport, []string{"worktree.py:Client.recover_unimport", "worktree.py:Client.unimport"}, "unimport-frozen")
	add("unimport", envImport, []string{"worktree.py:Client.unimport_finish"}, "unimport-mounting")
	add("reap", envImport, []string{"worktree.py:Client.remove_frozen"}, "reaping-frozen", "reaping-deleting")
	add("reap-restore", envImport, []string{"worktree.py:Client.restore_one"}, "parking")
	add("store", envStore, []string{"worktree.py:Chain.op_started"}, "store-op-mark")
	add("store", envStore, []string{"worktree.py:Chain.store_object"}, "store-object")
	add("store", envStore, []string{"worktree.py:Chain.write_layer_tree"}, "build-link")
	add("store", envStore, []string{"worktree.py:Chain.add_layer"}, "build-renamed")
	add("store", envStore, []string{"worktree.py:Chain.op_dedup"}, "dedup-created", "dedup-link")
	add("store", envStore, []string{"worktree.py:Chain.op_gc"}, "gc-record", "gc-object")
	// Chain and store steps without a journal of their own (slice r4-chain):
	// each is idempotent, rerun by the daemon's maintenance round (recover,
	// extend, compact, gc -apply), whose gc removes write_json temporaries.
	// rechain-held and switch-record are the service's half of a rechain,
	// ended by the client's rechaining record (Client.settle_rechain).
	add("chain", envStore, []string{"worktree.py:Chain.build_layer"}, "build-tmp")
	add("chain", envStore, []string{"worktree.py:Chain.add_layer"}, "layer-record")
	add("chain", envStore, []string{"worktree.py:Chain.save_chain"}, "chain-record")
	add("chain", envStore, []string{"worktree.py:Chain.op_gc"}, "gc-temp", "gc-chain", "gc-layer")
	add("chain", envStore, []string{"worktree.py:Chain.op_rechain"}, "rechain-held")
	add("chain", envStore, []string{"worktree.py:Chain.op_switch"}, "switch-record")
	// The rerun of a killed reaper removal (Client.restore_one, every reaper
	// and watcher pass), killed itself: the next pass ends it.
	add("reap-rerun", envImport, []string{"worktree.py:Client.restore_one"}, "rerun-putback", "rerun-deleting")
	add("store-boot", envDaemon, []string{"storeloss.go:resetBoot"}, "boot-reset", "boot-id")
	add("store-adoption", envDaemon, []string{"storeloss.go:recoverStore"}, "adopt-marked", "adopted-id")
	add("store-adoption", envDaemon, []string{"storeloss.go:checkAdoption"}, "adopt-recorded")
	add("store-recovery", envDaemon, []string{"storeloss.go:recoverStore"}, "record", "reset", "quota", "id")
	add("restore", envDaemon, []string{"storeloss.go:startRestore"}, RestoreKillPoints...)
	// The daemon's own destructive actions (R4, slice r4-daemon): each is
	// finished or undone by recoveryPass (daemon start and every reap
	// interval), dropStaleLeases, or the next process start. A family is the
	// set of points one scenario kills (KILL_DRIVERS in integration_test.py).
	// atomic-temp:<base> is one hook in writeAtomic named after the file it
	// writes (atomic-temp:head, atomic-temp:<project>.claim, ...).
	// archive (slice r4-none): ended by finishArchives in recoveryPass.
	add("daemon-archive", envKill, []string{"archive.go:archiveSnapshot"}, "archive-partial")
	add("daemon-purge", envKill, []string{"storeloss.go:writeStoreID"}, "storeid-pending", "storeid-store")
	add("daemon-purge", envKill, []string{"volume_source.go:down"}, "purge-journaled")
	add("daemon-purge", envKill, []string{"journal.go:runPurge"}, "purge-removing")
	add("daemon-purge", envKill, []string{"ops.go:writeAtomic"}, "atomic-temp")
	add("daemon-project", envKill, []string{"volume_source.go:up"}, "up-journaled", "up-canonical", "up-state-saved")
	add("daemon-project", envKill, []string{"volume_source.go:createVolumeSourceRepository"}, "canonical-staged")
	add("daemon-project", envKill, []string{"volume_source.go:down"}, "down-state-saved")
	add("daemon-project", envKill, []string{"volume_source.go:releaseProjectSnapshots"}, "down-released-one")
	add("daemon-up-existing", envKill, []string{"volume_source.go:up"}, "up-seeded")
	add("daemon-store", envKill, []string{"daemon.go:daemon"}, "control-removed")
	add("daemon-store", envKill, []string{"gc.go:sweep"}, "sweep-removed")
	add("daemon-store", envKill, []string{"gc.go:pruneLeases"}, "prune-lease-removed")
	add("daemon-store", envKill, []string{"gc.go:safeRemove"}, "remove-snapshot-removed")
	add("daemon-store", envKill, []string{"ops.go:writeAtomic", "reserve.go:writeReserved"}, "atomic-temp:<base>")
	add("daemon-store", envKill, []string{"publication.go:runBuild"}, "build-lease-left")
	add("daemon-store", envKill, []string{"publication.go:close"}, "transient-close")
	add("daemon-pins", envKill, []string{"modules.go:receiveModules"}, "modules-ref-created")
	add("daemon-pins", envKill, []string{"modules.go:collectPins"}, "pins-collecting", "pins-ref-dropped", "pins-written")
	add("daemon-rejection", envKill, []string{"ops.go:openRotatingPath"}, "log-rotating")
	// A folder's rechain (folder.go): journal <state>/folders/<id>.rechain,
	// ended by folderRecover in recoveryPass: rolled back before the job's
	// plan exists, rolled forward from it.
	add("folder-rechain", envKill, []string{"folder.go:folderRechain"}, "folder-journaled", "folder-view", "folder-stopped")
	add("folder-rechain", envKill, []string{"folder_rechain.py:main"}, "folder-planned")
	add("folder-rechain", envKill, []string{"folder_rechain.py:apply"}, "folder-applying", "folder-written", "folder-applied")
	add("folder-rechain", envKill, []string{"folder.go:finishRechain"}, "folder-recorded", "folder-old-view-removed")
	// A folder's create (folder.go, folder_repo.go): journal
	// <state>/folders/<id>.create, the record as planned, written before
	// anything of the folder exists; folderRecover undoes the create from it.
	add("folder-create", envKill, []string{"folder.go:folderCreate"}, "folder-create-journaled", "folder-create-view")
	add("folder-create", envKill, []string{"folder_repo.go:buildFolderRepo"}, "folder-create-repo")
	add("folder-create", envKill, []string{"folder.go:folderCreate"}, "folder-create-prepared", "folder-create-mounted")
	// A folder adopt (folder_adopt.go): the create's journal
	// <state>/folders/<id>.create, so a kill is undone by the adopt or by
	// folderRecover (recoveryPass); the client's side is family client-adopt.
	add("folder-adopt", envKill, []string{"folder_adopt.go:folderAdopt"}, "folder-adopt-journaled", "folder-adopt-received", "folder-adopt-view")
	add("folder-adopt", envKill, []string{"folder_adopt.go:folderAdoptJob"}, "folder-adopt-extracted")
	add("folder-adopt", envKill, []string{"folder_adopt.py:main"}, "folder-adopt-written", "folder-adopt-applied")
	add("folder-adopt", envKill, []string{"folder_adopt.go:folderAdopt"}, "folder-adopt-prepared", "folder-adopt-mounted")
	// Its client half (folder_adopt_worktree.go, `folder adopt-worktree`):
	// journal <uppers>/NAME.adopting.json; the next run (or --settle) rolls
	// back before the service adopted, finishes after.
	add("worktree-adopt", envKill, []string{"folder_adopt_worktree.go:adoptWorktreeLocked"}, "worktree-adopt-journaled", "worktree-adopt-state-written", "worktree-adopt-upper-written", "worktree-adopt-sent")
	add("worktree-adopt", envKill, []string{"folder_adopt_worktree.go:finishWorktreeAdopt"}, "worktree-adopt-detached", "worktree-adopt-unregistered", "worktree-adopt-parked")
	// A folder's removal (release, reap; folder_shadow.go removeFolder):
	// journal <state>/folders/<id>.remove, the record as removed;
	// folderRecover (recoveryPass) runs the removal again from it.
	add("folder-remove", envKill, []string{"folder_shadow.go:removeFolder"}, "folder-remove-journaled", "folder-remove-store-removed")
	add("folder-remove", envKill, []string{"folder.go:folderRemove"}, "folder-remove-job-store")
	add("folder-remove", envKill, []string{"folder_shadow.go:removeFolder"}, "folder-remove-record-removed")
	// A folder's restore after a store loss (folder_shadow.go
	// folderRestoreLost): journal <state>/folders/<id>.restore; the folder
	// pass and folderRecover run it again, or finish it once recorded.
	add("folder-restore", envKill, []string{"folder_shadow.go:folderRestoreLost"}, "folder-restore-journaled", "folder-restore-view", "folder-restore-recorded")
	// A verification folder (forkmount.go, design S4): a build killed at
	// each point leaves no daemon and no mount (they die with its PID
	// namespace); the active snapshot goes by the next sweep once the build's
	// lease is free.
	add("verify-folder", envKill, []string{"publication.go:runBuild"}, "vfolder-prepared", "vfolder-ran", "vfolder-committed")
	add("verify-folder", envKill, []string{"forkmount.go:mount"}, "vfolder-mounted")
	// Slice discard: `worktree remove --discard` parks the upper under
	// <uppers>/.discarded (journal <entry>.discarding.json, finished by
	// Client.restore_discarding in every reaper and watcher pass) and
	// `worktree undelete NAME --discarded` re-creates it (journal
	// <entry>.undeleting.json, ended by Client.restore_undeleting: rolled
	// back before phase restored, finished from it).
	add("discard", envImport, []string{"worktree.py:Client.discard_park"}, "discard-journaled")
	add("discard", envImport, []string{"worktree.py:Client.discard_finish"}, "discard-moved")
	add("undelete-discarded", envImport, []string{"worktree.py:Client.undelete_discarded"},
		"undelete-discarded-journaled", "undelete-registered", "undelete-moved", "undelete-admin", "undelete-mounted", "undelete-restored")
	// The client lifecycle (worktree.py CLIENT_KILL_POINTS): each family is
	// one operation; Client.settle, run by every mount-watcher and reaper
	// pass, finishes or undoes it.
	for _, f := range clientKillPoints {
		add("client-"+f.op, envImport, f.sites, f.points...)
	}
	return out
}

// printJournalPoints writes one point per line:
// FAMILY TAB POINT TAB ENV TAB SITE[,SITE...]
func printJournalPoints(w io.Writer) error {
	for _, p := range journalPoints() {
		if _, err := fmt.Fprintf(w, "%s\t%s\t%s\t%s\n", p.family, p.point, p.env, strings.Join(p.sites, ",")); err != nil {
			return err
		}
	}
	return nil
}

// clientKillPoints mirrors worktree.py CLIENT_KILL_POINTS (the scenario
// review_r4_client_kill_points checks that both list the same points).
var clientKillPoints = []struct {
	op     string
	sites  []string
	points []string
}{
	// One row per group of points that share their sites, in the order of
	// the family in CLIENT_KILL_POINTS.
	{"create", []string{"worktree.py:Client.create"}, []string{"create-journaled", "create-ensured", "create-registered", "create-mounted", "create-meta"}},
	{"remove", []string{"worktree.py:Client.remove_locked"}, []string{"remove-journaled"}},
	{"remove", []string{"worktree.py:Client.remove_locked", "worktree.py:Client.settle_remove"}, []string{"remove-unmounted"}},
	{"remove", []string{"worktree.py:Client.finish_remove"}, []string{"remove-pruned", "remove-upper-gone", "remove-unregistered"}},
	{"rechain", []string{"worktree.py:Client.rechain"}, []string{"rechain-journaled", "rechain-reserved", "rechain-remounted", "rechain-switched"}},
	{"rollback", []string{"worktree.py:Client.rollback"}, []string{"rollback-legacy-mounted", "rollback-upper-gone"}},
	{"commit", []string{"worktree.py:Client.commit"}, []string{"commit-lower-kept", "commit-meta-moved"}},
	{"unimport", []string{"worktree.py:Client.unimport_finish"}, []string{"unimport-kept"}},
	{"reclaim", []string{"worktree.py:Client.reclaim"}, []string{"reclaim-marked", "reclaim-partial"}},
	{"reap", []string{"worktree.py:Client.frozen_unfinished_work"}, []string{"reaping-view"}},
	{"undelete", []string{"worktree.py:Client.undelete"}, []string{"undelete-journaled"}},
	{"undelete", []string{"worktree.py:Client.copy_rest"}, []string{"undelete-partial"}},
	{"undelete", []string{"worktree.py:Client.undelete"}, []string{"undelete-written"}},
	{"trash", []string{"worktree.py:Client.drop_trash_entry"}, []string{"trash-expiring"}},
	{"settle", []string{"worktree.py:Client.undo_create"}, []string{"create-undo-pruned", "create-undo-unregistered"}},
	{"settle", []string{"worktree.py:Client.settle_rechain"}, []string{"rechain-settle-switched", "rechain-settle-released"}},
	{"orphan-discard", []string{"worktree.py:Client.discard_orphan_locked"}, []string{"orphan-discard-marked", "orphan-discard-deleted"}},
	{"fuse-selftest", []string{"worktree.py:Client.fuse_selftest"}, []string{"fuse-selftest-mounted"}},
	{"stray", []string{"worktree.py:Client.clear_mountpoint"}, []string{"stray-moved"}},
	{"recover", []string{"worktree.py:Client.recover"}, []string{"recover-unregistered", "recover-ensured"}},
	{"restore", []string{"worktree.py:Client.restore_from_shadow"}, []string{"restore-journaled", "restore-created"}},
	{"restore", []string{"worktree.py:Client.apply_shadow"}, []string{"restore-partial"}},
	{"engine-restore", []string{"worktree.py:Client.restore_from_engine_refs"}, []string{"engine-restore-journaled", "engine-restore-aside", "engine-restore-written"}},
	{"adopt", []string{"worktree.py:Client.adopt_locked"}, []string{"adopt-journaled", "adopt-detached", "adopt-sent"}},
	{"adopt", []string{"worktree.py:Client.adopt_finish"}, []string{"adopt-unregistered", "adopt-parked"}},
}

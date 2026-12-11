package main

// journal-points (ENGINE-GOALS I5): every kill point of every destructive
// engine action, for the R4 tests. A kill point is a step at which a test
// SIGKILLs the acting process through an environment variable; after a
// restart the action must end rolled back or rolled forward.
//
// This table is the export, not the inventory: tests/destructive-inventory.txt
// is derived from the source by a reviewer, and the scenario
// r4_journal_points_exported checks this table against the kill hooks found in
// the source (storeKillPoint, killPoint).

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
	// Both sites while the Python still serves shadow and restore: the script's own
	// kill hooks stay in the release, and the derivation scans it.
	add("folder-rechain", envKill, []string{"folder_rechain.py:main", "folder_rechain_go.go:runRechainGo"}, "folder-planned")
	add("folder-rechain", envKill, []string{"folder_rechain.py:apply", "folder_rechain_go.go:apply"}, "folder-applying", "folder-written", "folder-applied")
	add("folder-rechain", envKill, []string{"folder.go:finishRechain"}, "folder-recorded", "folder-old-view-removed")
	// A folder's create (folder.go, folder_repo.go): journal
	// <state>/folders/<id>.create, the record as planned, written before
	// anything of the folder exists; folderRecover undoes the create from it.
	add("folder-create", envKill, []string{"folder.go:folderCreate"}, "folder-create-journaled", "folder-create-view")
	add("folder-create", envKill, []string{"folder_repo.go:buildFolderRepo"}, "folder-create-repo")
	add("folder-create", envKill, []string{"folder.go:folderCreate"}, "folder-create-prepared", "folder-create-mounted")
	// A folder adopt (folder_adopt.go): the create's journal
	// <state>/folders/<id>.create, so a kill is undone by the adopt or by
	// folderRecover (recoveryPass); the client's side is family worktree-adopt.
	add("folder-adopt", envKill, []string{"folder_adopt.go:folderAdopt"}, "folder-adopt-journaled", "folder-adopt-received", "folder-adopt-view")
	add("folder-adopt", envKill, []string{"folder_adopt.go:folderAdoptJob"}, "folder-adopt-extracted")
	add("folder-adopt", envKill, []string{"folder_adopt.go:adoptApply"}, "folder-adopt-written", "folder-adopt-applied")
	add("folder-adopt", envKill, []string{"folder_adopt.go:folderAdopt"}, "folder-adopt-prepared", "folder-adopt-mounted")
	// Its client half (folder_adopt_worktree.go, `folder adopt-worktree`):
	// journal <uppers>/NAME.adopting.json; the next run (or --settle) rolls
	// back before the service adopted, finishes after.
	add("worktree-adopt", envKill, []string{"folder_adopt_worktree.go:adoptWorktreeLocked"}, "worktree-adopt-journaled", "worktree-adopt-state-written", "worktree-adopt-upper-written", "worktree-adopt-sent")
	add("worktree-adopt", envKill, []string{"folder_adopt_worktree.go:finishWorktreeAdopt"}, "worktree-adopt-detached")
	add("worktree-adopt", envKill, []string{"folder_adopt_worktree.go:unregisterWorktree"}, "worktree-adopt-unregistered")
	add("worktree-adopt", envKill, []string{"folder_adopt_worktree.go:finishWorktreeAdopt"}, "worktree-adopt-parked")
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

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
	add("daemon-purge", envKill, []string{"storeloss.go:writeStoreID"}, "storeid-pending", "storeid-store")
	add("daemon-purge", envKill, []string{"compose.go:down"}, "purge-journaled")
	add("daemon-purge", envKill, []string{"journal.go:runPurge"}, "purge-removing")
	add("daemon-purge", envKill, []string{"ops.go:writeAtomic"}, "atomic-temp")
	add("daemon-project", envKill, []string{"compose.go:up"}, "up-journaled", "up-canonical", "up-state-saved")
	add("daemon-project", envKill, []string{"compose.go:createCanonical"}, "canonical-staged")
	add("daemon-project", envKill, []string{"compose.go:down"}, "down-state-saved")
	add("daemon-project", envKill, []string{"compose.go:releaseProjectSnapshots"}, "down-released-one")
	add("daemon-up-existing", envKill, []string{"compose.go:up"}, "up-seeded")
	add("daemon-store", envKill, []string{"daemon.go:daemon"}, "control-removed")
	add("daemon-store", envKill, []string{"gc.go:sweep"}, "sweep-removed")
	add("daemon-store", envKill, []string{"gc.go:pruneLeases"}, "prune-lease-removed")
	add("daemon-store", envKill, []string{"gc.go:safeRemove"}, "remove-snapshot-removed")
	add("daemon-store", envKill, []string{"modules.go:liveCommits"}, "live-marker-removed")
	add("daemon-store", envKill, []string{"ops.go:writeAtomic", "reserve.go:writeReserved"}, "atomic-temp:<base>")
	add("daemon-store", envKill, []string{"publication.go:runBuild"}, "build-lease-left")
	add("daemon-store", envKill, []string{"publication.go:close"}, "transient-close")
	add("daemon-store", envKill, []string{"reservation.go:enqueue"}, "ticket-created")
	add("daemon-store", envKill, []string{"reservation.go:release"}, "ticket-releasing")
	add("daemon-store", envKill, []string{"reservation.go:scan"}, "ticket-discarding")
	add("daemon-store", envKill, []string{"reservation.go:write"}, "ticket-truncated")
	add("daemon-pins", envKill, []string{"modules.go:receiveModules"}, "modules-ref-created")
	add("daemon-pins", envKill, []string{"modules.go:collectPins"}, "pins-collecting", "pins-ref-dropped", "pins-written")
	add("daemon-rejection", envKill, []string{"train.go:keepRejection"}, "rejection-tmp", "rejection-evicting")
	add("daemon-rejection", envKill, []string{"ops.go:openRotatingPath"}, "log-rotating")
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

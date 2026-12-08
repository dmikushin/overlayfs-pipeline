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

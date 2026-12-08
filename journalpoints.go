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

const (
	envImport = "WT_TEST_KILL_AT"
	envStore  = "WTP_TEST_KILL_AT"
	envDaemon = "BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT"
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
	add("reap", envImport, []string{"worktree.py:Client.reap_remove"}, "reaping-frozen", "reaping-deleting")
	add("reap-restore", envImport, []string{"worktree.py:Client.restore_one"}, "parking")
	add("store", envStore, []string{"worktree.py:Chain.op_started"}, "store-op-mark")
	add("store", envStore, []string{"worktree.py:Chain.store_object"}, "store-object")
	add("store", envStore, []string{"worktree.py:Chain.write_layer_tree"}, "build-link")
	add("store", envStore, []string{"worktree.py:Chain.add_layer"}, "build-renamed")
	add("store", envStore, []string{"worktree.py:Chain.op_dedup"}, "dedup-created", "dedup-link")
	add("store", envStore, []string{"worktree.py:Chain.op_gc"}, "gc-record", "gc-object")
	add("store-recovery", envDaemon, []string{"storeloss.go:recoverStore"}, StoreRecoverySteps...)
	// Slice discard: `worktree remove --discard` parks the upper under
	// <uppers>/.discarded (journal <entry>.discarding.json, finished by
	// Client.restore_discarding in every reaper and watcher pass) and
	// `worktree undelete NAME --discarded` re-creates it (journal
	// <entry>.undeleting.json, ended by Client.restore_undeleting: rolled
	// back before phase restored, finished from it).
	add("discard", envImport, []string{"worktree.py:Client.discard_park"}, "discard-journaled")
	add("discard", envImport, []string{"worktree.py:Client.discard_finish"}, "discard-moved")
	add("undelete-discarded", envImport, []string{"worktree.py:Client.undelete_discarded", "worktree.py:Client.undelete_point"},
		"undelete-journaled", "undelete-registered", "undelete-moved", "undelete-admin", "undelete-mounted", "undelete-restored")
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

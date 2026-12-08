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
	{"create", []string{"worktree.py:Client.create"}, []string{"create-journaled", "create-ensured", "create-registered", "create-mounted", "create-meta"}},
	{"remove", []string{"worktree.py:Client.remove", "worktree.py:Client.finish_remove"}, []string{"remove-journaled", "remove-unmounted", "remove-pruned", "remove-upper-gone", "remove-unregistered"}},
	{"rechain", []string{"worktree.py:Client.rechain"}, []string{"rechain-journaled", "rechain-reserved", "rechain-remounted", "rechain-switched"}},
	{"rollback", []string{"worktree.py:Client.rollback"}, []string{"rollback-legacy-mounted", "rollback-upper-gone"}},
	{"commit", []string{"worktree.py:Client.commit"}, []string{"commit-lower-kept", "commit-meta-moved"}},
	{"unimport", []string{"worktree.py:Client.unimport_finish"}, []string{"unimport-kept"}},
	{"reclaim", []string{"worktree.py:Client.reclaim"}, []string{"reclaim-marked", "reclaim-partial"}},
	{"reap", []string{"worktree.py:Client.frozen_unfinished_work"}, []string{"reaping-view"}},
	{"undelete", []string{"worktree.py:Client.undelete", "worktree.py:Client.copy_rest"}, []string{"undelete-journaled", "undelete-partial", "undelete-written"}},
	{"trash", []string{"worktree.py:Client.expire_trash"}, []string{"trash-expiring"}},
	{"settle", []string{"worktree.py:Client.undo_create", "worktree.py:Client.settle_rechain"}, []string{"create-undo-pruned", "create-undo-unregistered", "rechain-settle-switched", "rechain-settle-released"}},
	{"orphan-discard", []string{"worktree.py:Client.discard_orphan"}, []string{"orphan-discard-marked", "orphan-discard-deleted"}},
	{"fuse-selftest", []string{"worktree.py:Client.fuse_selftest"}, []string{"fuse-selftest-mounted"}},
	{"stray", []string{"worktree.py:Client.clear_mountpoint"}, []string{"stray-moved"}},
	{"recover", []string{"worktree.py:Client.recover"}, []string{"recover-unregistered", "recover-ensured"}},
}

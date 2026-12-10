package main

import (
	"os"
	"path/filepath"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// B6: pruneFlatLocks removes a free state/locks/flat-*.lock and keeps a held
// one; a checkpoint that locked a file the sweep then unlinked takes the lock
// again on the file at the path (lockVerified).
func TestPruneFlatLocks(t *testing.T) {
	cfg := &Config{State: t.TempDir()}
	if err := os.MkdirAll(cfg.lockDir(), 0700); err != nil {
		t.Fatal(err)
	}
	free := filepath.Join(cfg.lockDir(), "flat-a.lock")
	if err := os.WriteFile(free, nil, 0600); err != nil {
		t.Fatal(err)
	}
	other := filepath.Join(cfg.lockDir(), "project-a.lock")
	if err := os.WriteFile(other, nil, 0600); err != nil {
		t.Fatal(err)
	}
	heldPath := filepath.Join(cfg.lockDir(), "flat-b.lock")
	held, err := lockVerified(heldPath, unix.LOCK_EX, 0, "checkpoint flat-b", nil)
	if err != nil {
		t.Fatal(err)
	}
	defer held.Close()
	if n := pruneFlatLocks(cfg); n != 1 {
		t.Fatalf("removed %d, want 1", n)
	}
	for path, want := range map[string]bool{free: false, heldPath: true, other: true} {
		if _, err := os.Stat(path); (err == nil) != want {
			t.Fatalf("%s exists=%v, want %v", path, err == nil, want)
		}
	}
	// The race: the file is unlinked between open and flock.
	pruned := 0
	racy := filepath.Join(cfg.lockDir(), "flat-c.lock")
	file, err := lockVerified(racy, unix.LOCK_EX, 0, "checkpoint flat-c", func(p string) {
		if pruned == 0 {
			pruned++
			os.Remove(p)
		}
	})
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	var a, b unix.Stat_t
	if unix.Fstat(int(file.Fd()), &a) != nil || unix.Stat(racy, &b) != nil || a.Ino != b.Ino {
		t.Fatal("the lock is held on an inode that is not at the path")
	}
}

// B6 (slice r4-chain): sweepAtomicTemps removes a stale .mount-scan-*.json
// beside the layer stores and stale writeAtomic temporaries in state/restore
// and state/discarded; fresh ones (a live writer) stay.
func TestSweepAtomicTempsR4Chain(t *testing.T) {
	cfg := &Config{State: t.TempDir(), WorktreeLayers: t.TempDir()}
	old := time.Now().Add(-2 * time.Hour)
	stale := []string{filepath.Join(cfg.WorktreeLayers, ".mount-scan-wp-123.json"),
		filepath.Join(cfg.State, "restore", ".wp.json-456"), filepath.Join(discardedDir(cfg), ".wp-1000-789")}
	fresh := filepath.Join(cfg.WorktreeLayers, ".mount-scan-wp-124.json")
	for _, p := range append(stale, fresh) {
		if err := os.MkdirAll(filepath.Dir(p), 0700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(p, nil, 0600); err != nil {
			t.Fatal(err)
		}
	}
	for _, p := range stale {
		if err := os.Chtimes(p, old, old); err != nil {
			t.Fatal(err)
		}
	}
	sweepAtomicTemps(cfg)
	for _, p := range stale {
		if _, err := os.Stat(p); err == nil {
			t.Fatalf("stale %s kept", p)
		}
	}
	if _, err := os.Stat(fresh); err != nil {
		t.Fatalf("fresh %s removed", fresh)
	}
}

// B6 (slice b6-gaps): sweepAtomicTemps also sweeps the control socket's
// directory, so a kill between writeAtomic's CreateTemp and Rename in
// daemon.go:daemon's handover record leaves no
// run-control/.control.sock.handover-<digits> for the next maintenance round
// to remove it. On the base branch run-control is not in the list: the stale
// temporary is kept there and this test fails.
func TestSweepAtomicTempsHandover(t *testing.T) {
	runControl := t.TempDir()
	cfg := &Config{State: t.TempDir(), Control: filepath.Join(runControl, "control.sock")}
	old := time.Now().Add(-2 * time.Hour)
	stale := filepath.Join(runControl, ".control.sock.handover-1234")
	fresh := filepath.Join(runControl, ".control.sock.handover-1235")
	for _, p := range []string{stale, fresh} {
		if err := os.WriteFile(p, []byte("{}\n"), 0600); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.Chtimes(stale, old, old); err != nil {
		t.Fatal(err)
	}
	sweepAtomicTemps(cfg)
	if _, err := os.Stat(stale); err == nil {
		t.Fatalf("stale handover temporary %s kept (base branch behaviour)", stale)
	}
	if _, err := os.Stat(fresh); err != nil {
		t.Fatalf("fresh handover temporary %s removed (a live writer)", fresh)
	}
}

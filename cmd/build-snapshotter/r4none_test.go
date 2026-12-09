package main

import (
	"os"
	"path/filepath"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// stale ages a file past atomicTempAge, as a killed writer leaves it.
func stale(t *testing.T, path string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte("x"), 0600); err != nil {
		t.Fatal(err)
	}
	old := time.Now().Add(-2 * time.Hour)
	if err := os.Chtimes(path, old, old); err != nil {
		t.Fatal(err)
	}
}

// R4 (slice r4-none): spool killed between CreateTemp and its unlink leaves
// projects/.incoming/<what>-<n>; recoveryPass's sweepIncoming removes it, a
// fresh one (a live spool) stays, and a second pass is a no-op.
func TestSweepIncomingAfterKilledSpool(t *testing.T) {
	cfg := &Config{State: t.TempDir(), Projects: t.TempDir()}
	left := filepath.Join(cfg.Projects, ".incoming", "objects-123456")
	stale(t, left)
	fresh := filepath.Join(cfg.Projects, ".incoming", "modules-654321")
	if err := os.WriteFile(fresh, nil, 0600); err != nil {
		t.Fatal(err)
	}
	for range 2 {
		sweepIncoming(cfg)
		if _, err := os.Stat(left); !os.IsNotExist(err) {
			t.Fatalf("killed spool file %s kept: %v", left, err)
		}
		if _, err := os.Stat(fresh); err != nil {
			t.Fatalf("live spool file %s removed: %v", fresh, err)
		}
	}
}

// R4 (slice r4-none): initBorrowing writes objects/info/alternates with a
// non-atomic os.WriteFile, but every repository it creates lies in an
// `exec -commit` directory (repo.git, modules/<path>.git) under a lease. A
// kill mid-write leaves a free lease; sweepExecDirs (daemon start, every reap
// interval, every exec -commit) removes the whole directory, so the next
// request starts afresh. A held lease keeps its directory; rerun is a no-op.
func TestSweepExecDirsAfterKilledInitBorrowing(t *testing.T) {
	cfg := &Config{State: t.TempDir()}
	dead := filepath.Join(execDir(cfg), "p", "exec-1")
	stale(t, filepath.Join(dead, "repo.git", "objects", "info", "alternates"))
	stale(t, filepath.Join(dead, "modules", "sub.git", "objects", "info", "alternates"))
	stale(t, dead+".lease")
	live := filepath.Join(execDir(cfg), "p", "exec-2")
	stale(t, filepath.Join(live, "repo.git", "objects", "info", "alternates"))
	lease, err := os.OpenFile(live+".lease", os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		t.Fatal(err)
	}
	defer lease.Close()
	if err := unix.Flock(int(lease.Fd()), unix.LOCK_EX); err != nil {
		t.Fatal(err)
	}
	for range 2 {
		sweepExecDirs(cfg)
		for _, p := range []string{dead, dead + ".lease"} {
			if _, err := os.Stat(p); !os.IsNotExist(err) {
				t.Fatalf("killed exec request's %s kept: %v", p, err)
			}
		}
		if _, err := os.Stat(filepath.Join(live, "repo.git")); err != nil {
			t.Fatalf("live exec request's repository removed: %v", err)
		}
	}
}

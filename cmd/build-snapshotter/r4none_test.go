package main

import (
	"os"
	"path/filepath"
	"testing"
	"time"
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

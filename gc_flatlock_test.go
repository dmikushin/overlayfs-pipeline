package main

import (
	"os"
	"path/filepath"
	"testing"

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

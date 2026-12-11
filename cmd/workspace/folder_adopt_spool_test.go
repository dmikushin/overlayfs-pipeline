package main

// spoolFile puts the two tars a client sends by descriptor into the folder's
// store. spool (modules.go) reads them into the projects directory, which is
// not necessarily on the store's filesystem: the rename then refuses with
// EXDEV and the bytes are copied instead. Both paths are measured here on real
// filesystems, the copy path across two of them.

import (
	"bytes"
	"os"
	"path/filepath"
	"slices"
	"testing"

	"golang.org/x/sys/unix"
)

// otherFilesystem returns a directory of a different filesystem than DIR, or
// skips the test when the machine has none.
func otherFilesystem(t *testing.T, dir string) string {
	t.Helper()
	var a, b unix.Stat_t
	if err := unix.Stat(dir, &a); err != nil {
		t.Fatal(err)
	}
	for _, d := range []string{"/dev/shm", "/tmp"} {
		if err := unix.Stat(d, &b); err != nil || a.Dev == b.Dev {
			continue
		}
		probe, err := os.MkdirTemp(d, "spoolfile-")
		if err != nil {
			continue
		}
		t.Cleanup(func() { os.RemoveAll(probe) })
		return probe
	}
	t.Skipf("no second filesystem to spool %s from", dir)
	return ""
}

// sendTo runs spoolFile over a pipe holding data, as relay hands the client's
// descriptor to the service: spool closes the descriptor it is given, so r is
// a descriptor of its own (r.Fd() would leave os.File's finalizer to close a
// number the kernel has reused).
func sendTo(t *testing.T, cfg *Config, path string, data []byte) error {
	t.Helper()
	r, w, err := os.Pipe()
	if err != nil {
		t.Fatal(err)
	}
	defer r.Close()
	fd, err := unix.Dup(int(r.Fd()))
	if err != nil {
		t.Fatal(err)
	}
	go func() { w.Write(data); w.Close() }()
	return spoolFile(cfg, fd, path, "git-state")
}

func mustReadDir(t *testing.T, dir string) []os.DirEntry {
	t.Helper()
	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	return entries
}

func entryNames(entries []os.DirEntry) []string {
	var out []string
	for _, e := range entries {
		out = append(out, e.Name())
	}
	return out
}

// TestSpoolFileCopiesAcrossFilesystems forces the copy arm: spool (modules.go)
// reads into the projects directory, here on another filesystem than the
// folder's store, so its rename of the spool file refuses with EXDEV (measured:
// "invalid cross-device link") and spoolFile copies the bytes instead.
func TestSpoolFileCopiesAcrossFilesystems(t *testing.T) {
	data := bytes.Repeat([]byte("state.tar\x00"), 4096)
	store := t.TempDir()
	cfg := &Config{Projects: otherFilesystem(t, store), RequestTimeoutSeconds: 30}
	dst := filepath.Join(store, "state.tar")
	if err := sendTo(t, cfg, dst, data); err != nil {
		t.Fatalf("spoolFile across filesystems: %v", err)
	}
	if got, err := os.ReadFile(dst); err != nil || !bytes.Equal(got, data) {
		t.Fatalf("destination holds %d bytes, %v; want the %d the client sent", len(got), err, len(data))
	}
	if st, err := os.Stat(dst); err != nil {
		t.Fatal(err)
	} else if st.Mode().Perm() != 0600 {
		t.Fatalf("destination mode %v, want 0600", st.Mode().Perm())
	}
	// The spool copied from is gone; only spool's .incoming remains there.
	if names, want := entryNames(mustReadDir(t, cfg.Projects)), []string{".incoming"}; !slices.Equal(names, want) {
		t.Errorf("the projects directory holds %q, want %q", names, want)
	}
}

// TestSpoolFileOnOneFilesystem: the same filesystem, where the spool file is
// already gone (spool unlinks it at once) and the copy arm runs from start to
// end, leaving the destination and spool's .incoming only.
func TestSpoolFileOnOneFilesystem(t *testing.T) {
	data := []byte("upper.tar")
	dir := t.TempDir()
	cfg := &Config{Projects: dir, RequestTimeoutSeconds: 30}
	dst := filepath.Join(dir, "upper.tar")
	if err := sendTo(t, cfg, dst, data); err != nil {
		t.Fatalf("spoolFile on one filesystem: %v", err)
	}
	if got, err := os.ReadFile(dst); err != nil || !bytes.Equal(got, data) {
		t.Fatalf("destination holds %q, %v; want %q", got, err, data)
	}
	if names, want := entryNames(mustReadDir(t, dir)), []string{".incoming", "upper.tar"}; !slices.Equal(names, want) {
		t.Errorf("the spool left %q in the projects directory, want %q", names, want)
	}
}

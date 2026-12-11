package main

// The differences between the Go jobs and folder_rechain.py that are
// INTENDED, each measured, so a later change that silently removes one is
// visible here:
//
//  1. upperFiles: a symlink to a directory. Python's upper_files walks with
//     os.walk, which puts a symlink-to-directory in `dirs` (measured:
//     dirs=['dirlink','real'], files=['dangling','filelink']), so the link is
//     never listed; Go's filepath.WalkDir reports it as a non-directory entry
//     (DirEntry.IsDir is false for a link), so Go lists it. An ignored
//     symlink-to-directory is therefore work Go keeps and Python loses. Go's
//     behaviour is the one intended: the agent's link is its own escape hatch
//     and dropping it on a rechain would be a silent loss.
//
// restore's report derives `gitlinks` from ls-tree of T on both sides
// (folder_rechain.py:518, folder_restore_go.go planRestore); an earlier port
// took them from the diff and that was fixed, not kept.

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

func TestDivergenceUpperFilesListsASymlinkToADirectory(t *testing.T) {
	d := t.TempDir()
	os.MkdirAll(filepath.Join(d, "real"), 0700)
	os.WriteFile(filepath.Join(d, "real", "x"), []byte("x\n"), 0600)
	os.Symlink("real", filepath.Join(d, "dirlink"))
	os.Symlink("nowhere", filepath.Join(d, "dangling"))
	os.Symlink("real/x", filepath.Join(d, "filelink"))
	got, err := upperFiles(d)
	if err != nil {
		t.Fatal(err)
	}
	// Go's set: all three links and the regular file.
	want := []string{"dangling", "dirlink", "filelink", "real/x"}
	if strings.Join(got, ",") != strings.Join(want, ",") {
		t.Fatalf("upperFiles = %v, want %v (Go lists the symlink-to-directory; Python's os.walk does not)", got, want)
	}
	// Python's set, measured through the same tree: the link to a directory
	// is absent.
	out, err := exec.Command("python3", "-c", `
import os, sys
root = sys.argv[1]
out = []
for r, dirs, files in os.walk(root):
    if ".git" in dirs:
        dirs.remove(".git")
    for fn in files:
        if fn == ".git" or fn.startswith(".wh."):
            continue
        out.append(os.path.relpath(os.path.join(r, fn), root))
print(",".join(sorted(out)))
`, d).Output()
	if err != nil {
		t.Skipf("python3: %v", err)
	}
	py := strings.TrimSpace(string(out))
	if py != "dangling,filelink,real/x" {
		t.Fatalf("python's upper_files = %q, want dangling,filelink,real/x: the divergence changed — re-measure before trusting it", py)
	}
	if strings.Contains(py, "dirlink") {
		t.Fatalf("python now lists the symlink-to-directory: the divergence is gone, drop this test")
	}
}

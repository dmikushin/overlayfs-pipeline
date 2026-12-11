package engine

// The differences between the Go jobs and folder_rechain.py that are
// INTENDED, each measured, so a later change that silently removes one is
// visible here:
//
//  1. upperFiles: a symlink to a directory. Python's upper_files walked with
//     os.walk, which puts a symlink-to-directory in `dirs`, so the link was
//     never listed; Go's filepath.WalkDir reports it as a non-directory entry
//     (DirEntry.IsDir is false for a link), so Go lists it. An ignored
//     symlink-to-directory is therefore work Go keeps and Python lost. Go's
//     behaviour is the one intended: the agent's link is its own escape hatch
//     and dropping it on a rechain would be a silent loss.
//
// The Python answers this test compares against are recorded, not run:
// testdata/divergence/ carries what folder_rechain.py answered at revision
// 9fe5f92 (the last revision that shipped it), measured on the fixture each
// test builds. The script is deleted; the record is the oracle now.
//
// restore's report derives `gitlinks` from ls-tree of T on both sides
// (folder_restore_go.go planRestore); an earlier port took them from the diff
// and that was fixed, not kept.

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// divergenceRecord: one recorded Python answer (testdata/divergence/<name>.json).
type divergenceRecord struct {
	Oracle   string   `json:"oracle"`
	What     string   `json:"what"`
	Measured []string `json:"measured"`
	Fixture  []string `json:"fixture"`
}

func readDivergence(t *testing.T, name string) divergenceRecord {
	t.Helper()
	data, err := os.ReadFile(filepath.Join("testdata", "divergence", name))
	if err != nil {
		t.Fatalf("the recorded Python answer %s: %v", name, err)
	}
	var rec divergenceRecord
	if err := json.Unmarshal(data, &rec); err != nil {
		t.Fatalf("%s: %v", name, err)
	}
	if rec.Oracle == "" || len(rec.Measured) == 0 {
		t.Fatalf("%s: no oracle revision or no measured answer: %+v", name, rec)
	}
	return rec
}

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
		t.Fatalf("upperFiles = %v, want %v (Go lists the symlink-to-directory; Python's os.walk did not)", got, want)
	}
	// Python's set, as folder_rechain.py answered it at the recorded revision on
	// this same fixture: the link to a directory is absent.
	rec := readDivergence(t, "upper_files.json")
	py := strings.Join(rec.Measured, ",")
	if py != "dangling,filelink,real/x" {
		t.Fatalf("the record says python's upper_files = %q (oracle %s), want dangling,filelink,real/x", py, rec.Oracle)
	}
	for _, q := range rec.Measured {
		if q == "dirlink" {
			t.Fatalf("the record has python listing the symlink-to-directory: the divergence is gone, drop this test")
		}
	}
	if len(rec.Fixture) != 4 || len(got) != 4 {
		t.Fatalf("the fixture moved: the record was measured on %v, this test builds %v", rec.Fixture, got)
	}
}

package main

// Review N3 (independent-folder-final/probe/zz_probe_adopt_gitdir_test.go), kept as a test:
// on folder-all4 + slice-folder-adopt both shapes were kept.

import (
	"archive/tar"
	"os"
	"path/filepath"
	"testing"
)

// Probe: extractUpperTar (folder_adopt.go:669) skips only a REGULAR `.git`. A tar holding `sub/.git` as a
// directory with a config, or as a symlink to an outside directory, is extracted into the upper, where
// folder_adopt.py view_tree runs `git add -A` over lowerdir=upper:lowers without folder_safepath.gitfile_mask.
func TestExtractUpperTarDropsEveryGit(t *testing.T) {
	d := t.TempDir()
	tp := filepath.Join(d, "upper.tar")
	f, _ := os.Create(tp)
	tw := tar.NewWriter(f)
	add := func(h *tar.Header, body string) {
		h.Size = int64(len(body))
		if err := tw.WriteHeader(h); err != nil {
			t.Fatal(err)
		}
		tw.Write([]byte(body))
	}
	add(&tar.Header{Name: "sub/", Typeflag: tar.TypeDir, Mode: 0755}, "")
	add(&tar.Header{Name: "sub/.git/", Typeflag: tar.TypeDir, Mode: 0755}, "")
	add(&tar.Header{Name: "sub/.git/config", Typeflag: tar.TypeReg, Mode: 0644}, "[core]\n\tfsmonitor = touch /x\n")
	add(&tar.Header{Name: "sub/.git/HEAD", Typeflag: tar.TypeReg, Mode: 0644}, "ref: refs/heads/main\n")
	add(&tar.Header{Name: "other/", Typeflag: tar.TypeDir, Mode: 0755}, "")
	add(&tar.Header{Name: "other/.git", Typeflag: tar.TypeSymlink, Linkname: "/var/lib/overlayfs-pipeline/some-repo"}, "")
	tw.Close()
	f.Close()
	upper := filepath.Join(d, "upper")
	os.Mkdir(upper, 0700)
	n, err := extractUpperTar(upper, tp)
	t.Logf("extracted=%d err=%v", n, err)
	if st, err := os.Lstat(filepath.Join(upper, "sub/.git/config")); err == nil {
		t.Errorf("KEPT sub/.git/config (%v) in the upper", st.Mode())
	}
	if l, err := os.Readlink(filepath.Join(upper, "other/.git")); err == nil {
		t.Errorf("KEPT other/.git -> %s in the upper", l)
	}
}

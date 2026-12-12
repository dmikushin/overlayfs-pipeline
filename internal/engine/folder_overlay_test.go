package engine

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"syscall"
	"testing"

	"golang.org/x/sys/unix"
)

func writeOverlay(t *testing.T, root, rel, data string, mode os.FileMode) {
	t.Helper()
	p := filepath.Join(root, rel)
	if err := os.MkdirAll(filepath.Dir(p), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p, []byte(data), mode); err != nil {
		t.Fatal(err)
	}
}
func opaqueSentinel(t *testing.T, root, rel string) {
	t.Helper()
	p := filepath.Join(root, rel)
	if err := os.MkdirAll(p, 0755); err != nil {
		t.Fatal(err)
	}
	writeOverlay(t, p, overlayOpaqueSentinel, "", 0600)
}

func TestOverlayCopyUpPreservesLowerDirectoryMode(t *testing.T) {
	for _, mask := range []int{0077, 0022} {
		t.Run(fmt.Sprintf("umask-%#o", mask), func(t *testing.T) {
			old := syscall.Umask(mask)
			defer syscall.Umask(old)
			base := t.TempDir()
			upper, lower := filepath.Join(base, "upper"), filepath.Join(base, "lower")
			if err := os.MkdirAll(upper, 0755); err != nil {
				t.Fatal(err)
			}
			if err := os.MkdirAll(filepath.Join(lower, "d"), 0750); err != nil {
				t.Fatal(err)
			}
			if err := os.Chmod(filepath.Join(lower, "d"), 0750); err != nil {
				t.Fatal(err)
			}
			if err := overlayPut(upper, []string{lower}, "d/new", "file", []byte("x"), 0644, false); err != nil {
				t.Fatal(err)
			}
			st, err := os.Stat(filepath.Join(upper, "d"))
			if err != nil {
				t.Fatal(err)
			}
			if got := st.Mode().Perm(); got != 0750 {
				t.Errorf("copy-up mode=%#o, want lower mode 0750", got)
			}
			if err := os.Chmod(filepath.Join(upper, "d"), 0700); err != nil {
				t.Fatal(err)
			}
			if err := overlayPut(upper, []string{lower}, "d/second", "file", nil, 0644, false); err != nil {
				t.Fatal(err)
			}
			if err := overlayPut(upper, []string{lower}, "new/entry", "file", nil, 0644, false); err != nil {
				t.Fatal(err)
			}
			for name, want := range map[string]os.FileMode{"d": 0700, "new": os.FileMode(0755 &^ mask)} {
				st, err := os.Stat(filepath.Join(upper, name))
				if err != nil {
					t.Fatal(err)
				}
				if got := st.Mode().Perm(); got != want {
					t.Errorf("%s mode=%#o, want %#o", name, got, want)
				}
			}
		})
	}
}
func TestOverlayWhiteoutAndOpaqueHideLower(t *testing.T) {
	base := t.TempDir()
	upper := filepath.Join(base, "upper")
	lower := filepath.Join(base, "lower")
	if err := os.MkdirAll(upper, 0755); err != nil {
		t.Fatal(err)
	}
	writeOverlay(t, lower, "gone", "x", 0644)
	if err := overlayPut(upper, []string{lower}, "gone", "absent", nil, 0, false); err != nil {
		t.Fatal(err)
	}
	if low, err := lowerShown(upper, []string{lower}, "gone"); err != nil || low != "" {
		t.Fatalf("whiteout lower=%q err=%v", low, err)
	}
	writeOverlay(t, lower, "d/old", "x", 0644)
	opaqueSentinel(t, upper, "d")
	if low, err := lowerShown(upper, []string{lower}, "d/old"); err != nil || low != "" {
		t.Fatalf("opaque lower=%q err=%v", low, err)
	}
}
func TestOverlayPutMissingParentAndSymlinkRefusal(t *testing.T) {
	base := t.TempDir()
	upper := filepath.Join(base, "upper")
	if err := os.MkdirAll(upper, 0755); err != nil {
		t.Fatal(err)
	}
	if err := overlayPut(upper, nil, "new/entry", "file", []byte("x"), 0644, false); err != nil {
		t.Fatal(err)
	}
	if data, err := os.ReadFile(filepath.Join(upper, "new/entry")); err != nil || string(data) != "x" {
		t.Fatalf("created=%q err=%v", data, err)
	}
	if err := os.Symlink("/", filepath.Join(upper, "link")); err != nil {
		t.Fatal(err)
	}
	err := overlayPut(upper, nil, "link/x", "file", []byte("x"), 0644, false)
	var refused *refusedPathError
	if !errors.As(err, &refused) {
		t.Fatalf("err=%v, want refusedPathError", err)
	}
}
func TestCheckPutsModelsEarlierLinkReplacement(t *testing.T) {
	upper := t.TempDir()
	if err := os.Symlink("target", filepath.Join(upper, "link")); err != nil {
		t.Fatal(err)
	}
	if err := checkPuts(upper, []overlayPutEntry{{Rel: "link", WasLink: true}, {Rel: "link/x"}}); err != nil {
		t.Fatalf("replacement plan refused: %v", err)
	}
	err := checkPuts(upper, []overlayPutEntry{{Rel: "link/x"}})
	var refused *refusedPathError
	if !errors.As(err, &refused) {
		t.Fatalf("err=%v, want refusal", err)
	}
}
func TestSameAsLowerAndGitfileMask(t *testing.T) {
	base := t.TempDir()
	upper := filepath.Join(base, "upper")
	lower := filepath.Join(base, "lower")
	gitdir := filepath.Join(base, "git")
	scratch := filepath.Join(base, "scratch")
	for _, d := range []string{upper, lower, gitdir, scratch} {
		if err := os.MkdirAll(d, 0755); err != nil {
			t.Fatal(err)
		}
	}
	writeOverlay(t, upper, "sub/.git", "gitdir: evil\n", 0644)
	writeOverlay(t, gitdir, "modules/sub/HEAD", "x\n", 0644)
	mask, err := overlayGitfileMask(upper, gitdir, scratch, nil)
	if err != nil {
		t.Fatal(err)
	}
	got, err := os.ReadFile(filepath.Join(mask, "sub/.git"))
	if err != nil || string(got) != "gitdir: "+filepath.Join(gitdir, "modules/sub")+"\n" {
		t.Fatalf("mask=%q err=%v", got, err)
	}
	writeOverlay(t, upper, "build/x/.git", "evil", 0644)
	mask, err = overlayGitfileMask(upper, gitdir, scratch, []string{"build"})
	if err != nil {
		t.Fatal(err)
	}
	if _, err = os.Lstat(filepath.Join(mask, "build/x/.wh..git")); err != nil {
		t.Fatal(err)
	}
	writeOverlay(t, upper, "f", "same", 0755)
	writeOverlay(t, lower, "f", "same", 0755)
	ok, err := sameAsLower(upper, "f", lower)
	if err != nil || !ok {
		t.Fatalf("equal=%v err=%v", ok, err)
	}
}
func TestNoSymFollowContract(t *testing.T) {
	got := noSymFollow("/view")
	if len(got) != 8 || got[0] != "/usr/bin/unshare" || got[7] != "/view" {
		t.Fatalf("argv=%q", got)
	}
}
func TestOverlayWhiteoutRepresentation(t *testing.T) {
	d := t.TempDir()
	fd, err := unix.Open(d, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer unix.Close(fd)
	if err := makeOverlayWhiteout(fd, "x"); err != nil {
		t.Fatal(err)
	}
	if !overlayWhiteoutAt(fd, "x") {
		t.Fatal("whiteout not visible")
	}
}

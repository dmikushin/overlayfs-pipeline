package engine

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// classifyOnce mounts the fork with OPTS, writes the client's root .git
// naming CHILD (a real repository), removes one file and returns the class
// the classifier gave that file.
//
// The classifier runs in the background: the fork's man page (classify_wait)
// says entries start unclassified, and src/overlay.rs (trash_classifier,
// trash_in_git) marks an entry after one or more git runs. A git directory
// it is given can make it fail (a directory that is not a repository) and
// then it marks nothing, retrying forever; for a path that does not exist it
// decides "nothing is in git" at once. So the poll waits until every trash
// entry carries a class, then reads the first one: it tests the fork's
// decision, not the timing of the write.
func classifyOnce(t *testing.T, fov, opts, child string) string {
	t.Helper()
	base := t.TempDir()
	mnt := filepath.Join(base, "mnt")
	for _, d := range []string{"lower", "upper", "work", "trash", "mnt"} {
		if err := os.MkdirAll(filepath.Join(base, d), 0700); err != nil {
			t.Fatal(err)
		}
	}
	o := "lowerdir=" + filepath.Join(base, "lower") + ",upperdir=" + filepath.Join(base, "upper") +
		",workdir=" + filepath.Join(base, "work") + ",trash=" + filepath.Join(base, "trash") + ",trash_max=1048576" + opts
	// After TempDir, so the unmount cleanup runs before RemoveAll. The
	// defer releases this iteration's mount before the next one starts;
	// Cleanup is the backstop if the iteration does not return.
	testFuseMount(t, fov, o, mnt)
	defer func() {
		if err := releaseFuseUnder(base); err != nil {
			t.Errorf("testOwnFuse %s: %s", base, err)
		}
	}()
	if err := os.WriteFile(filepath.Join(mnt, ".git"), []byte("gitdir: "+child+"\n"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(mnt, "f"), []byte("secret\n"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(filepath.Join(mnt, "f")); err != nil {
		t.Fatal(err)
	}
	trash := filepath.Join(base, "trash")
	deadline := time.Now().Add(15 * time.Second)
	for time.Now().Before(deadline) {
		entries, _ := os.ReadDir(trash)
		first, pending := "", false
		for _, e := range entries {
			buf := make([]byte, 64)
			n, err := unix.Getxattr(filepath.Join(trash, e.Name()), "user.trash.class", buf)
			if err != nil || n <= 0 {
				pending = true
				continue
			}
			if first == "" {
				first = strings.Trim(string(buf[:n]), "\x00")
			}
		}
		if len(entries) > 0 && !pending {
			return first
		}
		time.Sleep(100 * time.Millisecond)
	}
	return ""
}

// TestTrashClassifierClasses pins the fork's measured behaviour when a
// client writes the root .git of a folder (red-team finding CL): the
// classifier follows whatever git directory the client's .git names, so a
// client can choose the directory git runs against (the class it produces
// and the config git reads there). Measured on the pinned fork
// (fuse-overlaysfs-11bd6124f4ee), 20 runs each, after every class was
// written: no git_dir= -> "in-git" 20/20; a nonexistent git_dir= ->
// "precious" 20/20; a git_dir= that is an existing directory without a
// repository -> no class 20/20 (the fork retries a failed classification).
// The client's own hooks never run in any of them: the classifier invokes
// git with core.hooksPath=/dev/null (measured with a HEAD script that would
// create a marker: 0 of 20).
//
// No folder is created with an empty Repo today (folderCreate and the adopt
// path both set it), so folderClassifierOptions never returns the
// ",git_refs=HEAD" form for a folder the service makes now. Ruling R4: the
// git_dir= fix for that form lands with the overlay kind, the first creator
// of Repo=="" folders; this test only pins what the fork does until then.
func TestTrashClassifierClasses(t *testing.T) {
	fov := testFuseOverlayfs(t)
	root := t.TempDir()
	repo := filepath.Join(root, "repo")
	if out, err := exec.Command("git", "init", "-q", repo).CombinedOutput(); err != nil {
		t.Fatalf("git init: %v %s", err, out)
	}
	for _, args := range [][]string{{"config", "user.name", "x"}, {"config", "user.email", "x@x"}} {
		if out, err := exec.Command("git", append([]string{"-C", repo}, args...)...).CombinedOutput(); err != nil {
			t.Fatalf("git %v: %v %s", args, err, out)
		}
	}
	if err := os.WriteFile(filepath.Join(repo, "f"), []byte("secret\n"), 0644); err != nil {
		t.Fatal(err)
	}
	for _, args := range [][]string{{"add", "f"}, {"commit", "-qm", "c"}} {
		if out, err := exec.Command("git", append([]string{"-C", repo}, args...)...).CombinedOutput(); err != nil {
			t.Fatalf("git %v: %v %s", args, err, out)
		}
	}
	empty := filepath.Join(root, "not-a-repo")
	if err := os.MkdirAll(empty, 0700); err != nil {
		t.Fatal(err)
	}
	cases := []struct {
		label, opts, want string
	}{
		{"no-git_dir", "", "in-git"},
		{"nonexistent-git_dir", ",git_dir=" + filepath.Join(root, "no-gitdir"), "precious"},
		{"existing-dir-without-repository", ",git_dir=" + empty, ""},
	}
	for _, c := range cases {
		for i := 0; i < 3; i++ {
			if got := classifyOnce(t, fov, c.opts, filepath.Join(repo, ".git")); got != c.want {
				t.Fatalf("%s run %d: class %q, want %q", c.label, i+1, got, c.want)
			}
		}
	}
}

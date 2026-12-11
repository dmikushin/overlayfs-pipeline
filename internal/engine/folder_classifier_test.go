package engine

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"

	"golang.org/x/sys/unix"
)

// Red-team finding (2026-12-11, ~/scratch/overlay-redteam/gitdir_probe.sh):
// a folder whose record names no repository got ",git_refs=HEAD" and no
// git_dir=, so the fork's trash classifier fell back to the root .git of the
// merged view, which the client writes and which may name any directory
// (gitdir:). The classifier ran git there and marked a removed entry
// user.trash.class="in-git" — evictable, though the client never committed
// it. folderClassifierOptions now passes a service-owned git_dir= that does
// not exist, so every trash entry stays precious.

func TestFolderClassifierOptionsAlwaysNameGitDir(t *testing.T) {
	store := filepath.Join(t.TempDir(), "store")
	noRepo := folderClassifierOptions(&folderRecord{ID: "f", Store: store})
	if !strings.Contains(noRepo, ",git_dir="+filepath.Join(store, "no-gitdir")) {
		t.Fatalf("a folder without a repository got %q: no git_dir= of its own", noRepo)
	}
	if _, err := os.Lstat(filepath.Join(store, "no-gitdir")); !os.IsNotExist(err) {
		t.Fatalf("the git_dir= the options name exists (%v): the classifier could read it", err)
	}
	repo := filepath.Join(filepath.Dir(store), "private", "f.git")
	withRepo := folderClassifierOptions(&folderRecord{ID: "f", Store: store, Repo: repo})
	if !strings.Contains(withRepo, ",git_dir="+filepath.Join(filepath.Dir(filepath.Dir(repo)), "shadows", "f.git")) {
		t.Fatalf("a folder with a repository got %q, want its shadow repository", withRepo)
	}
}

// TestFolderStampIgnoresCwd: folderStamp of a record with no repository must
// not stat cwd-relative paths ("HEAD", "refs", "index"). A cwd that changes
// makes it change if it does.
func TestFolderStampIgnoresCwd(t *testing.T) {
	store := t.TempDir()
	r := &folderRecord{ID: "f", Store: store}
	if err := os.MkdirAll(r.upper(), 0700); err != nil {
		t.Fatal(err)
	}
	before := folderStamp(r)
	cwd, err := os.Getwd()
	if err != nil {
		t.Fatal(err)
	}
	dir := t.TempDir()
	for _, name := range []string{"HEAD", "index", "packed-refs"} {
		if err := os.WriteFile(filepath.Join(dir, name), []byte("x"), 0600); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.MkdirAll(filepath.Join(dir, "refs"), 0700); err != nil {
		t.Fatal(err)
	}
	ahead := unix.Timespec{Sec: before/1e9 + 3600, Nsec: 0}
	if err := unix.UtimesNanoAt(unix.AT_FDCWD, filepath.Join(dir, "HEAD"), []unix.Timespec{ahead, ahead}, 0); err != nil {
		t.Fatal(err)
	}
	if err := os.Chdir(dir); err != nil {
		t.Fatal(err)
	}
	defer os.Chdir(cwd)
	if after := folderStamp(r); after != before {
		t.Fatalf("folderStamp changed from %d to %d when the cwd changed: it read cwd-relative paths", before, after)
	}
}

func TestFolderReapKeepsFolderWithoutRepository(t *testing.T) {
	r := &folderRecord{ID: "f", Store: t.TempDir()}
	why, err := folderReap(nil, nil, r, 1000, 1)
	if err != nil || !strings.HasPrefix(why, "kept:") || !strings.Contains(why, "before S3") {
		t.Fatalf("reap of a folder without a repository: %q %v", why, err)
	}
}

// TestTrashClassifierKeepsClientGitEntryPrecious runs the red-team's probe
// against the fork: the client writes a root .git naming its own directory,
// removes a file through the mount, and the trash entry must be "precious".
// With the old options (",git_refs=HEAD" alone) the classifier marks it
// "in-git", as the probe's gitdir.log shows.
func TestTrashClassifierKeepsClientGitEntryPrecious(t *testing.T) {
	fov := testFuseOverlayfs(t)
	base := t.TempDir()
	clientGit := filepath.Join(base, "clientgit")
	if err := os.MkdirAll(clientGit, 0700); err != nil {
		t.Fatal(err)
	}
	mustRun(t, "git", "-C", clientGit, "init", "-q")
	r := &folderRecord{ID: "f", Store: filepath.Join(base, "store"), OwnerUID: os.Getuid(), OwnerGID: os.Getgid()}
	for _, d := range []string{r.upper(), r.work(), r.trash(), filepath.Join(base, "lower"), filepath.Join(base, "mnt")} {
		if err := os.MkdirAll(d, 0700); err != nil {
			t.Fatal(err)
		}
	}
	opts := strings.Join([]string{
		"lowerdir=" + filepath.Join(base, "lower"), "upperdir=" + r.upper(), "workdir=" + r.work(),
		"trash=" + r.trash(), "trash_max=1048576",
	}, ",") + folderClassifierOptions(r)
	cmd := exec.Command(fov, "-o", opts, filepath.Join(base, "mnt"))
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("%s -o %s: %v: %s", fov, opts, err, out)
	}
	t.Cleanup(func() { _ = exec.Command("fusermount3", "-u", filepath.Join(base, "mnt")).Run() })
	mnt := filepath.Join(base, "mnt")
	if err := os.WriteFile(filepath.Join(mnt, ".git"), []byte("gitdir: "+clientGit+"\n"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(mnt, "f"), []byte("secret\n"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(filepath.Join(mnt, "f")); err != nil {
		t.Fatal(err)
	}
	// The classifier runs in the fork after the removal.
	entries, err := os.ReadDir(r.trash())
	if err != nil || len(entries) == 0 {
		t.Fatalf("trash: %v %v", entries, err)
	}
	dir := filepath.Join(r.trash(), entries[0].Name())
	class, err := unix.Getxattr(dir, "user.trash.class", make([]byte, 64))
	if class <= 0 {
		// Measured: without git_dir= the classifier fails on this mount and
		// marks nothing. Nothing marked is not precious: the entry is judged
		// by no classifier at all, which is the state the fix removes.
		t.Fatalf("trash entry %s: no user.trash.class (%v): the classifier did not judge it", dir, err)
	}
	value := make([]byte, class)
	if _, err := unix.Getxattr(dir, "user.trash.class", value); err != nil {
		t.Fatal(err)
	}
	if got := strings.Trim(string(value), "\x00"); got != "precious" {
		t.Fatalf("trash entry class %q, want precious (a client-written gitdir: must not make its removal evictable)", got)
	}
}

func mustRun(t *testing.T, name string, args ...string) {
	t.Helper()
	if out, err := exec.Command(name, args...).CombinedOutput(); err != nil {
		t.Fatalf("%s %s: %v: %s", name, strings.Join(args, " "), err, out)
	}
}

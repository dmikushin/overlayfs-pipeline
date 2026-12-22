package engine

// O2's behaviours, one test each: the trash classifier of a folder that has no
// repository (the git_dir hole), the stamp of such a folder, what a lost one is
// restored from (O4), and the agent's git-only requests.

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// overlayTestConfig: a config with the state and lock directories folderTickOne
// needs, and no projects.
func overlayTestConfig(t *testing.T) *Config {
	t.Helper()
	d := t.TempDir()
	cfg := &Config{Root: filepath.Join(d, "root"), State: filepath.Join(d, "state"), View: filepath.Join(d, "view"),
		Projects: filepath.Join(d, "projects"), ProjectPaths: []string{d}}
	for _, dir := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects, cfg.folderStateDir(), cfg.lockDir()} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			t.Fatal(err)
		}
	}
	return cfg
}

// TestClassifierOptionsWithoutARepositoryMakeEntriesPrecious: a `.git` the
// client plants in an overlay folder's upper must not make the entries below it
// look tracked, which is what evicts them from the trash (ruling R4). The fork
// decides the class from the git_dir it is given, and its matrix is pinned by
// TestTrashClassifierClasses: without one, every entry is "in-git"; with a
// nonexistent one, "precious". So the options of a folder without a repository
// must name a nonexistent, service-owned git_dir.
func TestClassifierOptionsWithoutARepositoryMakeEntriesPrecious(t *testing.T) {
	fov := testFuseOverlayfs(t)
	r := &folderRecord{ID: "o", Store: filepath.Join(t.TempDir(), "store"), Kind: "overlay", Git: &folderGit{}}
	opts := folderClassifierOptions(r)
	if !strings.Contains(opts, ",git_dir=") {
		t.Fatalf("the options of a folder without a repository name no git_dir (%q): the classifier reads the "+
			"client's upper as git's, and a `.git` it plants there makes its entries evictable", opts)
	}
	dir := strings.SplitN(strings.SplitN(opts, ",git_dir=", 2)[1], ",", 2)[0]
	if _, err := os.Stat(dir); err == nil {
		t.Fatalf("the classifier's git_dir %s exists: a repository there would classify the upper's entries as tracked", dir)
	}
	if !strings.HasPrefix(dir, r.Store) {
		t.Fatalf("the classifier's git_dir %s is not inside the store %s: the client could create a repository there", dir, r.Store)
	}
	// The red-team probe, through the fork: a client's repository with f
	// committed, pointed at by a .git the client writes into the upper.
	repo := filepath.Join(t.TempDir(), "client-repo")
	for _, args := range [][]string{{"init", "-q", repo}, {"-C", repo, "config", "user.name", "x"},
		{"-C", repo, "config", "user.email", "x@x"}} {
		if out, err := exec.Command("git", args...).CombinedOutput(); err != nil {
			t.Fatalf("git %v: %v %s", args, err, out)
		}
	}
	if err := os.WriteFile(filepath.Join(repo, "f"), []byte("secret\n"), 0644); err != nil {
		t.Fatal(err)
	}
	for _, args := range [][]string{{"-C", repo, "add", "f"}, {"-C", repo, "commit", "-qm", "c"}} {
		if out, err := exec.Command("git", args...).CombinedOutput(); err != nil {
			t.Fatalf("git %v: %v %s", args, err, out)
		}
	}
	if got := classifyOnce(t, fov, opts, filepath.Join(repo, ".git")); got != "precious" {
		t.Fatalf("a file removed below a client-planted .git is classed %q, want precious: it would be evicted "+
			"from the trash at trash_max_bytes and lost", got)
	}
}

// TestOverlayFolderStampIsItsUpper: an overlay folder's work is its upper; the
// stamp must read the upper, and nothing of a repository the folder does not
// have.
func TestOverlayFolderStampIsItsUpper(t *testing.T) {
	dir := t.TempDir()
	upper := filepath.Join(dir, "upper")
	if err := os.MkdirAll(upper, 0700); err != nil {
		t.Fatal(err)
	}
	f := filepath.Join(upper, "f")
	if err := os.WriteFile(f, []byte("a\n"), 0600); err != nil {
		t.Fatal(err)
	}
	r := &folderRecord{ID: "o", Store: dir, Kind: "overlay"}
	first := folderStamp(r)
	if first == 0 {
		t.Fatalf("the stamp of a folder with a file in its upper is 0")
	}
	later := time.Now().Add(2 * time.Second)
	if err := os.Chtimes(f, later, later); err != nil {
		t.Fatal(err)
	}
	again := folderStamp(r)
	if again <= first {
		t.Fatalf("the stamp did not move on an upper change: %d then %d", first, again)
	}
}

// TestOverlayFolderWithoutAUsableSnapshotSaysWhy: an overlay folder whose store
// went before its first snapshot, or whose snapshot went too, is marked lost
// with that reason. The tick around it stops units of the service's manager:
// folder_acceptance.py --only overlaydur.
func TestOverlayFolderWithoutAUsableSnapshotSaysWhy(t *testing.T) {
	gone := filepath.Join(t.TempDir(), "7")
	for _, c := range []struct {
		snapshot *overlaySnapshot
		want     string
	}{{nil, "no snapshot"}, {&overlaySnapshot{Dir: gone}, gone}} {
		if dir, why := usableSnapshot(&folderRecord{Snapshot: c.snapshot}); dir != "" || !strings.Contains(why, c.want) {
			t.Errorf("usableSnapshot(%+v) = %q, %q", c.snapshot, dir, why)
		}
	}
	here := &overlaySnapshot{Dir: t.TempDir()}
	if dir, why := usableSnapshot(&folderRecord{Snapshot: here}); dir != here.Dir || why != "" {
		t.Errorf("usableSnapshot of one that is there = %q, %q", dir, why)
	}
}

// TestAgentGitRequestsOfAnOverlayFolderAreRefusedByKind: explain and sync run
// git on the folder's repository; an overlay folder has none, and the refusal
// must say so by kind instead of reaching into a record without a repository.
func TestAgentGitRequestsOfAnOverlayFolderAreRefusedByKind(t *testing.T) {
	cfg := overlayTestConfig(t)
	r := &folderRecord{ID: "o", Project: "p", Kind: "overlay", Store: filepath.Join(cfg.Root, "folders", "o")}
	for _, op := range []string{"sync", "explain"} {
		_, _, err := agentTranslate(cfg, r, "req-1", []string{op}, nil, nil)
		if err == nil {
			t.Fatalf("%s of an overlay folder was accepted", op)
		}
		if !strings.Contains(err.Error(), "overlay") || !strings.Contains(err.Error(), "needs a repository") {
			t.Fatalf("%s of an overlay folder refused with %q, want a refusal by kind naming the repository it lacks", op, err)
		}
	}
}

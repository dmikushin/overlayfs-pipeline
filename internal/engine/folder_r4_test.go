package engine

// R4 guards of the folder code (slice folder-r4): each test reproduces the
// state a SIGKILL inside the function leaves and shows the guard named in
// tests/destructive-inventory.txt ends it. These reproduce the state; the
// real kills are the folder-remove and folder-restore scenarios.

import (
	"bytes"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"testing"
	"time"
)

// deadPid: the pid of a process that has exited.
func deadPid(t *testing.T) int {
	t.Helper()
	c := exec.Command("true")
	if err := c.Run(); err != nil {
		t.Fatal(err)
	}
	return c.Process.Pid
}

func mkfile(t *testing.T, path, body string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(body), 0600); err != nil {
		t.Fatal(err)
	}
}

// treeOf: every path below DIR with its content (directories as "/").
func treeOf(t *testing.T, dir string) map[string]string {
	t.Helper()
	out := map[string]string{}
	_ = filepath.WalkDir(dir, func(p string, d fs.DirEntry, err error) error {
		if err != nil || p == dir {
			return err
		}
		rel, _ := filepath.Rel(dir, p)
		if d.IsDir() {
			out[rel] = "/"
		} else {
			data, _ := os.ReadFile(p)
			out[rel] = string(data)
		}
		return nil
	})
	return out
}

// ensureShadowRepo killed between its init and its rename leaves
// <repo>.tmp-<pid>; the next creator (another pid) removes it. Fails on
// e540750 (the temporary stayed for good).
func TestEnsureShadowRepoSweepsKilledCreator(t *testing.T) {
	r, _ := gitViewFixture(t)
	r.Git.Canonical = filepath.Join(filepath.Dir(r.Git.Repo), "canon.git")
	dead := fmt.Sprintf("%s.tmp-%d", r.shadowRepo(), deadPid(t))
	live := fmt.Sprintf("%s.tmp-%d", r.shadowRepo(), os.Getppid())
	mkfile(t, filepath.Join(dead, "objects", "x"), "half")
	mkfile(t, filepath.Join(live, "objects", "x"), "running")
	if err := ensureShadowRepo(r); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(dead); err == nil {
		t.Errorf("the killed creator's %s stayed", dead)
	}
	if _, err := os.Stat(live); err != nil {
		t.Errorf("a live creator's %s was removed: %v", live, err)
	}
	if !fileExists(filepath.Join(r.shadowRepo(), "HEAD")) {
		t.Errorf("no shadow repository made")
	}
}

// agentTranslate killed while its request view exists: the view stays (its
// deferred removal never ran); the next request's sweep removes views of
// dead pids, never a live request's or another folder's.
func TestSweepRequestViewsAfterKilledRequest(t *testing.T) {
	r, _ := gitViewFixture(t)
	dir := filepath.Dir(r.gitView())
	dead := filepath.Join(dir, fmt.Sprintf("f.request-%d-0123456789ab.git", deadPid(t)))
	old := filepath.Join(dir, "f.request-0123456789ab.git")
	live := filepath.Join(dir, fmt.Sprintf("f.request-%d-0123456789ab.git", os.Getppid()))
	other := filepath.Join(dir, fmt.Sprintf("g.request-%d-0123456789ab.git", deadPid(t)))
	for _, v := range []string{dead, old, live, other} {
		mkfile(t, filepath.Join(v, "HEAD"), "x")
	}
	if err := sweepRequestViews(r, false); err != nil {
		t.Fatal(err)
	}
	for v, want := range map[string]bool{dead: false, old: false, live: true, other: true} {
		if fileExists(v) != want {
			t.Errorf("%s exists=%v, want %v", filepath.Base(v), !want, want)
		}
	}
	if err := sweepRequestViews(r, true); err != nil {
		t.Fatal(err)
	}
	if fileExists(live) || !fileExists(other) {
		t.Errorf("sweep all: live=%v other=%v", fileExists(live), fileExists(other))
	}
}

// deliverClientPack killed mid-way leaves incoming-<request>, a delivery
// pack without its .idx (the .keep goes first, the .idx last) and
// writeAtomic temporaries; the next delivery's sweep, under the objects
// lock, removes exactly those.
func TestSweepDeliveryLeftovers(t *testing.T) {
	repo := filepath.Join(t.TempDir(), "s.git")
	pack := filepath.Join(repo, "objects", "pack")
	mkfile(t, filepath.Join(repo, "incoming-req1", "pack", "incoming.pack"), "PACK")
	mkfile(t, filepath.Join(pack, "pack-a.keep"), deliveryKeep)
	mkfile(t, filepath.Join(pack, "pack-a.pack"), "half")
	for _, ext := range []string{".keep", ".pack", ".idx"} {
		mkfile(t, filepath.Join(pack, "pack-b"+ext), map[bool]string{true: deliveryKeep, false: "whole"}[ext == ".keep"])
	}
	mkfile(t, filepath.Join(pack, "pack-c.keep"), "someone else's keep\n")
	mkfile(t, filepath.Join(repo, "objects", "ab", ".cdef-123456"), "temp")
	mkfile(t, filepath.Join(repo, "objects", "ab", "cdef"), "object")
	if err := sweepDeliveryLeftovers(repo); err != nil {
		t.Fatal(err)
	}
	got := treeOf(t, repo)
	var names []string
	for n, c := range got {
		if c != "/" {
			names = append(names, n)
		}
	}
	sort.Strings(names)
	want := []string{"objects/ab/cdef", "objects/pack/pack-b.idx", "objects/pack/pack-b.keep", "objects/pack/pack-b.pack", "objects/pack/pack-c.keep"}
	if strings.Join(names, " ") != strings.Join(want, " ") {
		t.Errorf("left %v, want %v", names, want)
	}
}

// Git writes the shadow's objects without the objects lock (pack-objects,
// commit-tree, hash-object), through tmp_* temporaries: a sweep running while
// git creates them never removes one, and still removes writeAtomic's own
// leftovers (made with writeAtomic's naming) in the same directories.
func TestSweepSparesGitTemporaries(t *testing.T) {
	repo := filepath.Join(t.TempDir(), "s.git")
	objects := filepath.Join(repo, "objects")
	for _, d := range []string{"ab", "pack"} {
		if err := os.MkdirAll(filepath.Join(objects, d), 0700); err != nil {
			t.Fatal(err)
		}
	}
	engineTemp := func(dir, base string) string {
		f, err := os.CreateTemp(filepath.Join(objects, dir), "."+base+"-") // writeAtomic's naming
		if err != nil {
			t.Fatal(err)
		}
		f.Close()
		return f.Name()
	}
	done := make(chan []string)
	go func() {
		var made []string
		for i := 0; i < 2000; i++ {
			for _, n := range []string{fmt.Sprintf("ab/tmp_obj_%06d", i), fmt.Sprintf("pack/tmp_pack_%06d", i),
				fmt.Sprintf("pack/tmp_idx_%06d", i), fmt.Sprintf("pack/tmp_rev_%06d", i)} {
				p := filepath.Join(objects, n)
				if err := os.WriteFile(p, []byte("git"), 0400); err != nil {
					panic(err)
				}
				made = append(made, p)
			}
		}
		done <- made
	}()
	var made, leftovers []string
	for sweeps := 1; made == nil; sweeps++ {
		leftovers = append(leftovers, engineTemp("ab", "cdef"), engineTemp("pack", "pack-x.idx"))
		if err := sweepDeliveryLeftovers(repo); err != nil {
			t.Fatal(err)
		}
		select {
		case made = <-done:
			t.Logf("%d sweeps while %d git temporaries were written", sweeps, len(made))
		default:
		}
	}
	for _, p := range made {
		if !fileExists(p) {
			t.Errorf("the sweep removed git's temporary %s", p)
		}
	}
	for _, p := range leftovers {
		if fileExists(p) {
			t.Errorf("the sweep left writeAtomic's temporary %s", p)
		}
	}
}

// emptyClientPack never names its file: nothing is left in TMPDIR.
func TestEmptyClientPackLeavesNoName(t *testing.T) {
	tmp := t.TempDir()
	t.Setenv("TMPDIR", tmp)
	f, err := emptyClientPack()
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	entries, _ := os.ReadDir(tmp)
	data := make([]byte, 64)
	n, _ := f.Read(data)
	if len(entries) != 0 || n != 32 || !bytes.HasPrefix(data, []byte("PACK")) {
		t.Errorf("entries=%d bytes=%d %q", len(entries), n, data[:4])
	}
}

// emptyDir killed mid-way leaves part of the workdir; folderMount and
// folderGitMount run it again before every mount, and the rerun empties it.
func TestEmptyDirRerunAfterKill(t *testing.T) {
	dir := t.TempDir()
	for _, p := range []string{"work/1/a/b", "work/2/c", "index.d/x"} {
		mkfile(t, filepath.Join(dir, p), "x")
	}
	if err := os.RemoveAll(filepath.Join(dir, "work", "1", "a")); err != nil { // the part a killed run removed
		t.Fatal(err)
	}
	if err := emptyDir(dir); err != nil {
		t.Fatal(err)
	}
	if left := treeOf(t, dir); len(left) != 0 {
		t.Errorf("left %v", left)
	}
}

// listenAgent killed after its listen (before the folder's channel was
// recorded) leaves the socket file; the next open removes it and listens.
func TestListenAgentRerunAfterKill(t *testing.T) {
	if _, err := exec.LookPath("setfacl"); err != nil {
		t.Skip("setfacl not installed")
	}
	r := &folderRecord{ID: "f", Parent: t.TempDir(), OwnerUID: os.Getuid()}
	ln, err := listenAgent(r)
	if err != nil {
		t.Fatal(err)
	}
	ln.Close() // SetUnlinkOnClose(false): the file stays, as after a kill
	if !fileExists(agentSocketPath(r)) {
		t.Fatal("no socket file left to rerun over")
	}
	ln, err = listenAgent(r)
	if err != nil {
		t.Fatalf("rerun over the stale socket: %v", err)
	}
	ln.Close()
}

// dropDeliveryKeeps killed after removing some keeps: the next shadow job
// runs it again and removes the rest; a keep that is not a delivery's stays.
func TestDropDeliveryKeepsRerun(t *testing.T) {
	repo := filepath.Join(t.TempDir(), "s.git")
	pack := filepath.Join(repo, "objects", "pack")
	mkfile(t, filepath.Join(pack, "pack-b.keep"), deliveryKeep) // pack-a.keep: removed before the kill
	mkfile(t, filepath.Join(pack, "pack-c.keep"), "foreign\n")
	if err := dropDeliveryKeeps(repo); err != nil {
		t.Fatal(err)
	}
	if fileExists(filepath.Join(pack, "pack-b.keep")) || !fileExists(filepath.Join(pack, "pack-c.keep")) {
		t.Errorf("after rerun: %v", treeOf(t, pack))
	}
}

// buildFolderGitViewAt (copyRepoState, copyStateDir) killed mid-copy leaves
// a partial view; every build removes VIEW first, so the rebuild equals a
// fresh build (a request's view of a dead pid is swept instead).
func TestFolderGitViewRebuildAfterKill(t *testing.T) {
	r, _ := gitViewFixture(t)
	view, err := buildFolderGitView(r)
	if err != nil {
		t.Fatal(err)
	}
	fresh := treeOf(t, view)
	// What a kill mid-copy leaves: a truncated file, a missing directory,
	// and a file of an older state of the repository.
	mkfile(t, filepath.Join(view, "index"), "IN")
	_ = os.RemoveAll(filepath.Join(view, "modules"))
	mkfile(t, filepath.Join(view, "refs", "heads", "gone"), "old\n")
	if _, err := buildFolderGitView(r); err != nil {
		t.Fatal(err)
	}
	again := treeOf(t, view)
	if fmt.Sprint(again) != fmt.Sprint(fresh) {
		t.Errorf("rebuild differs from a fresh build:\n%v\n%v", again, fresh)
	}
}

// agentClient killed while writing the client's head file leaves it
// truncated; clientDelivery keeps only the head commits the repository has
// (heldCommits): a truncated id resolves to the commit it was cut from or is
// dropped (the next pack is then larger), never to another commit.
func TestTruncatedClientHeadIsDropped(t *testing.T) {
	dir := t.TempDir()
	git := func(args ...string) *exec.Cmd {
		c := exec.Command("git", append([]string{"-C", dir, "-c", "user.name=t", "-c", "user.email=t@t"}, args...)...)
		return c
	}
	for _, a := range [][]string{{"init", "-q"}, {"commit", "-q", "--allow-empty", "-m", "c"}} {
		if out, err := git(a...).CombinedOutput(); err != nil {
			t.Fatalf("%v: %v %s", a, err, out)
		}
	}
	out, _ := git("rev-parse", "HEAD").Output()
	head := strings.TrimSpace(string(out))
	// A truncated id is a prefix of the id written: it resolves to that same
	// commit (measured: cat-file takes a unique prefix) or to nothing.
	if got := heldCommits(git, []string{head[:17]}); len(got) != 1 || got[0] != head {
		t.Errorf("truncated head resolved to %v, want [%s]", got, head)
	}
	if got := heldCommits(git, []string{"0000000", head[:3]}); len(got) != 0 {
		t.Errorf("unknown or too short ids kept: %v", got)
	}
	if got := heldCommits(git, []string{head}); len(got) != 1 {
		t.Errorf("whole head dropped: %v", got)
	}
}

// writeAtomic killed before its rename in the folders' state directory
// (saveFolder, saveJournal, saveCreateJournal, saveRestoreJournal,
// removeFolder's journal) leaves .<name>-<digits>; sweepAtomicTemps removes
// it. Fails on e540750 (the directory was not swept).
func TestSweepAtomicTempsCoversFolderState(t *testing.T) {
	d := t.TempDir()
	cfg := &Config{State: filepath.Join(d, "state"), Root: filepath.Join(d, "root")}
	temp := filepath.Join(cfg.folderStateDir(), ".f1.json-123456789")
	mkfile(t, temp, "{")
	old := time.Now().Add(-2 * atomicTempAge)
	if err := os.Chtimes(temp, old, old); err != nil {
		t.Fatal(err)
	}
	sweepAtomicTemps(cfg)
	if fileExists(temp) {
		t.Errorf("%s stayed", temp)
	}
}

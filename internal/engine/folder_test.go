package engine

import (
	"encoding/json"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/containerd/containerd/v2/core/mount"
)

// TestFolderListOnlyId: `folder -op ls -id A` lists A alone even when the
// caller owns A and B. The agent channel sends it (folder_agent.go: `folder
// -op ls -id <id>`): without the filter one folder's agent would see every
// folder of its owner.
func TestFolderListOnlyId(t *testing.T) {
	if _, err := exec.LookPath("systemctl"); err != nil {
		t.Skip("systemctl: folderStatus asks the folder's unit state")
	}
	dir := t.TempDir()
	configPath := filepath.Join(dir, "config.json")
	err := initPipeline([]string{"-config", configPath,
		"-root", filepath.Join(dir, "root"), "-socket", filepath.Join(dir, "s", "control.sock"),
		"-state", filepath.Join(dir, "state"), "-view", filepath.Join(dir, "view")})
	if err != nil {
		t.Fatal(err)
	}
	cfg, err := loadConfig(configPath)
	if err != nil {
		t.Fatal(err)
	}
	// The stateless folder read runs whole in the read-only helper
	// (runCommandHelper), which inherits os.Environ: the request's variables
	// are set before it starts.
	t.Setenv(configEnv, configPath)
	owner := 4242
	for _, id := range []string{"a", "b"} {
		r := &folderRecord{ID: id, Project: "p", OwnerUID: owner, Mount: filepath.Join(dir, id), Git: &folderGit{}}
		if err := saveFolder(cfg, r); err != nil {
			t.Fatal(err)
		}
	}
	t.Setenv(peerUIDEnv, strconv.Itoa(owner))
	saved := clientStdout
	clientStdout = &lockedBuffer{}
	defer func() { clientStdout = saved }()
	// runCommandHelper relays its helper's output into clientStdout, exactly
	// what the daemon's request prints.
	for _, op := range [][]string{{"-id", "a"}, {}} {
		clientStdout.mu.Lock()
		clientStdout.buf.Reset()
		clientStdout.mu.Unlock()
		err := runCommandHelper(cfg, "folder", append([]string{"-config", configPath, "-op", "ls", "-json"}, op...))
		if err != nil {
			t.Fatalf("folder -op ls %v: %v", op, err)
		}
		clientStdout.mu.Lock()
		out := clientStdout.buf.String()
		clientStdout.mu.Unlock()
		var view struct {
			Folders []struct {
				ID string `json:"id"`
			} `json:"folders"`
		}
		if err := json.Unmarshal([]byte(out), &view); err != nil {
			t.Fatalf("folder -op ls %v output: %v: %q", op, err, out)
		}
		var got []string
		for _, f := range view.Folders {
			got = append(got, f.ID)
		}
		want := []string{"a", "b"}
		if len(op) > 0 {
			want = []string{"a"}
		}
		if !slices.Equal(got, want) {
			t.Fatalf("folder -op ls %v listed %v, want %v", op, got, want)
		}
	}
}

// TestFolderRequests: the control socket's schema of folder requests.
func TestFolderJobLockNamespace(t *testing.T) {
	cfg := &Config{State: t.TempDir()}
	ids := []string{"x", "job-x", "job-job-x", "a" + strings.Repeat("z", 46), "a-x", "x-a"}
	for _, id := range ids {
		job := folderJobLockPath(cfg, id)
		if strings.HasPrefix(filepath.Base(job), "folder-") {
			t.Fatalf("job lock %q of %q has folder prefix", job, id)
		}
		for _, other := range ids {
			if job == folderLockPath(cfg, other) {
				t.Fatalf("job lock of %q collides with folder lock of %q: %s", id, other, job)
			}
		}
		jobLock, err := lockFolderJobWithin(cfg, id, 0)
		if err != nil {
			t.Fatalf("job lock %q: %v", id, err)
		}
		defer jobLock.Close()
		folderLock, err := lockFolderWithin(cfg, id, 0)
		if err != nil {
			t.Fatalf("folder lock %q: %v", id, err)
		}
		defer folderLock.Close()
	}
}

func TestFolderRequests(t *testing.T) {
	oid := "0123456789abcdef0123456789abcdef01234567"
	for _, req := range [][]string{
		{"folder", "-op", "create", "-project", "p", "-json"},
		{"folder", "-op", "create", "-project", "p", "-id", "w1", "-base", oid, "-objects-fd", "3"},
		{"folder", "-op", "rechain", "-id", "w1", "-base", oid},
		{"folder", "-op", "release", "-id", "w1"},
		{"folder", "-op", "ls"},
	} {
		extra := 0
		if slices.Contains(req, "-objects-fd") {
			extra = 1
		}
		if err := checkRequest(req, extra); err != nil {
			t.Errorf("checkRequest %v refused: %v", req, err)
		}
	}
	for _, req := range [][]string{
		{"folder", "-op", "delete", "-id", "w1"},
		{"folder", "-op", "release", "-id", "../x"},
		{"folder", "-op", "release", "-id", "W1"},
		{"folder", "-op", "create", "-project", "p", "-base", "HEAD"},
		{"folder", "-op", "ls", "-config", "/x"},
		{"folder", "-id", "w1"},
	} {
		if err := checkRequest(req, 0); err == nil {
			t.Errorf("checkRequest %v accepted", req)
		}
	}
	if err := checkRequest([]string{"folder", "-op", "create", "-project", "p", "-base", oid, "-objects-fd", "3"}, 0); err == nil {
		t.Error("checkRequest accepted -objects-fd without a descriptor")
	}
}

// TestMountLowers: the lowers of a view, top first, from either mount form.
func TestMountLowers(t *testing.T) {
	got, err := mountLowers([]mount.Mount{{Type: "overlay", Source: "overlay", Options: []string{"index=off", "lowerdir=/s/3/fs:/s/2/fs:/s/1/fs"}}})
	if err != nil || !slices.Equal(got, []string{"/s/3/fs", "/s/2/fs", "/s/1/fs"}) {
		t.Errorf("overlay view: %v %v", got, err)
	}
	got, err = mountLowers([]mount.Mount{{Type: "bind", Source: "/s/1/fs", Options: []string{"ro", "rbind"}}})
	if err != nil || !slices.Equal(got, []string{"/s/1/fs"}) {
		t.Errorf("bind view: %v %v", got, err)
	}
	if _, err := mountLowers([]mount.Mount{{Type: "overlay", Options: []string{"ro"}}}); err == nil {
		t.Error("a view without lowerdir accepted")
	}
}

// TestFlagPairsSkipsBools: the daemon's ledger reads -project and -id of a
// request whose bool flag comes first (a folder create with -json first was
// booked under no project and no id).
func TestFlagPairsSkipsBools(t *testing.T) {
	got := flagPairs([]string{"folder", "-op", "create", "-json", "-project", "p", "-id", "w1"})
	if got["op"] != "create" || got["project"] != "p" || got["id"] != "w1" || got["json"] != "true" {
		t.Errorf("flagPairs: %v", got)
	}
	got = flagPairs([]string{"folder", "-project", "p", "-json", "--", "-x", "y"})
	if got["project"] != "p" || got["json"] != "true" || got["x"] != "" {
		t.Errorf("flagPairs stops at --: %v", got)
	}
}

// TestMergeLayerDir: a folder repository's modules/ is .git/modules as the
// chain shows it. A landed layer holds only the files the landing changed
// (here sub's index and config, no HEAD); the copy of the top layer alone
// left the submodule without HEAD, so linkSubmodules skipped it.
func TestMergeLayerDir(t *testing.T) {
	d := t.TempDir()
	write := func(p, s string) {
		if err := os.MkdirAll(filepath.Dir(filepath.Join(d, p)), 0700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(d, p), []byte(s), 0600); err != nil {
			t.Fatal(err)
		}
	}
	read := func(p string) string {
		b, err := os.ReadFile(filepath.Join(d, p))
		if err != nil {
			return "<absent>"
		}
		return string(b)
	}
	m := ".git/modules/"
	write("base/"+m+"sub/HEAD", "h0")
	write("base/"+m+"sub/index", "i0")
	write("base/"+m+"sub/config", "c0")
	write("base/"+m+"gone/HEAD", "g")
	write("base/"+m+"old/HEAD", "o")
	write("base/"+m+"old/x", "x")
	write("land/"+m+"sub/index", "i1") // the landed diff
	write("land/"+m+"sub/config", "c1")
	write("land/"+m+".wh.gone", "")
	write("land/"+m+"old/.wh..wh..opq", "") // opaque: base's old/ is hidden
	write("land/"+m+"old/HEAD", "o1")
	if err := mergeLayerDir([]string{filepath.Join(d, "land"), filepath.Join(d, "base")}, ".git/modules", filepath.Join(d, "out")); err != nil {
		t.Fatal(err)
	}
	for p, want := range map[string]string{"out/sub/HEAD": "h0", "out/sub/index": "i1", "out/sub/config": "c1",
		"out/gone/HEAD": "<absent>", "out/old/HEAD": "o1", "out/old/x": "<absent>", "out/.wh.gone": "<absent>"} {
		if got := read(p); got != want {
			t.Errorf("%s = %q, want %q", p, got, want)
		}
	}
	// A layer whose .git is replaced by a file drops the modules below it.
	write("top/.git", "gitdir: elsewhere")
	if err := mergeLayerDir([]string{filepath.Join(d, "top"), filepath.Join(d, "land"), filepath.Join(d, "base")}, ".git/modules", filepath.Join(d, "out2")); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Lstat(filepath.Join(d, "out2")); !os.IsNotExist(err) {
		t.Errorf("modules under a replaced .git kept: %v", err)
	}
}

// TestFolderJobEndsStubbornChild: outside a job unit (a folder-job run by
// hand) the cancelled job's children are its descendants by parent pid; a
// child in a session of its own that ignores SIGTERM is SIGKILLed after
// folderJobGrace, and nothing is left within folderJobCancelBound.
func TestFolderJobEndsStubbornChild(t *testing.T) {
	cfg := &Config{Control: "/run/test-svc/control.sock"}
	child := sessionCommand("/bin/sh", "-c", `trap "" TERM INT; exec sleep 600`)
	if err := child.Start(); err != nil {
		t.Fatal(err)
	}
	done := make(chan struct{})
	go func() { _ = child.Wait(); close(done) }()
	time.Sleep(100 * time.Millisecond) // the trap is set before the signal
	if !slices.Contains(folderJobChildren(cfg, "w1"), child.Process.Pid) {
		t.Fatalf("child %d not among the job's children %v", child.Process.Pid, folderJobChildren(cfg, "w1"))
	}
	start := time.Now()
	left := endFolderJobChildren(cfg, "w1")
	took := time.Since(start)
	<-done
	if left != nil || took < folderJobGrace || took > folderJobCancelBound {
		t.Fatalf("left=%v took=%v: want none left, SIGKILL after the grace %v, within %v", left, took, folderJobGrace, folderJobCancelBound)
	}
}

// TestFolderRecordWithoutGitRefused: a folder record written before the kinds
// held the git fields under Git (no "git" object, "base" at the top) is refused
// by loadFolder, naming the file, and not read as a folder without state
// (ruling R6: no migration). A record with the git part is read.
func TestFolderRecordWithoutGitRefused(t *testing.T) {
	dir := t.TempDir()
	cfg := &Config{State: dir}
	path := folderRecordPath(cfg, "old")
	if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
		t.Fatal(err)
	}
	// The shape a record had before the split: the git fields at the top.
	old := `{"id": "old", "project": "p", "owner_uid": 1000, "base": "0123", "generation": "p.1.git-0123",
 "lowers": [], "view": "folder-old-1", "repo": "/x/folders/old.git", "shadow": null}
`
	if err := os.WriteFile(path, []byte(old), 0600); err != nil {
		t.Fatal(err)
	}
	if _, err := loadFolder(cfg, "old"); err == nil || !strings.Contains(err.Error(), path) || !strings.Contains(err.Error(), "predates") {
		t.Fatalf("loadFolder of a pre-split record: %v, want a refusal naming %s", err, path)
	}
	// The same folder, written by this release, is read.
	if err := saveFolder(cfg, &folderRecord{ID: "old", Project: "p", OwnerUID: 1000, Git: &folderGit{Base: "0123"}}); err != nil {
		t.Fatal(err)
	}
	r, err := loadFolder(cfg, "old")
	if err != nil || r.Git == nil || r.Git.Base != "0123" {
		t.Fatalf("the record this release writes: %+v %v", r, err)
	}
}

// TestFolderKindOf: a record without a kind is a git folder (every folder made
// before the kinds is git's); one naming a kind this release does not know is
// refused, naming itself.
func TestFolderKindOf(t *testing.T) {
	for _, kind := range []string{"", "git"} {
		k, err := folderKindOf(&folderRecord{ID: "f", Kind: kind})
		if err != nil || k.Kind() != "git" {
			t.Fatalf("kind %q: %v %v", kind, k, err)
		}
	}
	if _, err := folderKindOf(&folderRecord{ID: "f", Kind: "overlay"}); err == nil || !strings.Contains(err.Error(), `"overlay"`) {
		t.Fatalf("an unknown kind: %v", err)
	}
	k, p, err := baseKindOf(&Config{Projects: t.TempDir()}, "absent")
	if err == nil || k != nil || p != nil {
		t.Fatalf("baseKindOf of an absent base: %v %v %v", k, p, err)
	}
}

// TestFolderMountOptionsNoRepository pins what the mount options of a folder
// whose record names no repository say TODAY: no git_dir=, git_refs=HEAD, so
// the fork's classifier falls back to the root .git of the merged view (the
// red-team finding CL; ruling R4 moves the fix to the overlay kind). The
// test keeps that state visible rather than pretending the fix is in.
func TestFolderMountOptionsNoRepository(t *testing.T) {
	base := t.TempDir()
	// A whole folder record: the mount makes its store, work, trash, mount
	// point and its parent's directory (folderDirs) before anything else.
	store := filepath.Join(base, "folders", "f")
	if err := os.MkdirAll(filepath.Join(base, "run"), 0700); err != nil {
		t.Fatal(err)
	}
	parent := filepath.Join(base, "run", "f")
	r := &folderRecord{ID: "f", Store: store, Parent: parent, Mount: filepath.Join(parent, "p"), Git: &folderGit{}}
	if testHook("") == "" && testHookPrefix != "" {
		t.Skip("release build: no test hooks")
	}
	for _, dir := range []string{r.upper(), r.work(), r.trash()} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			t.Fatal(err)
		}
	}
	opts := folderMountOptionsWith(r, gitFolder{}.ClassifierOptions(r))
	if !strings.HasSuffix(opts, ",git_refs=HEAD") || strings.Contains(opts, ",git_dir=") {
		t.Fatalf("options %q: want no git_dir= and git_refs=HEAD until the overlay kind fixes the classifier", opts)
	}
}

// TestFolderCreateWritesTheKind: every folder this release creates is a git
// folder, and its record carries the kind and the git part from the start (a
// record without them is refused when read, folder.go:loadFolder).
func TestFolderCreateWritesTheKind(t *testing.T) {
	src, err := os.ReadFile("folder.go")
	if err != nil {
		t.Fatal(err)
	}
	if !regexp.MustCompile(`Kind: gitFolder\{\}\.Kind\(\)[^}]*Git: &folderGit\{\}`).MatchString(string(src)) {
		t.Fatal("folderCreate's record does not set both the kind and the git part")
	}
	b, err := json.Marshal(&folderRecord{ID: "f", Kind: gitFolder{}.Kind(), Git: &folderGit{}})
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(b), `"kind":"git"`) || !strings.Contains(string(b), `"git":{`) {
		t.Fatalf("record %s names no kind or git part", b)
	}
}

package main

import (
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
	"time"

	"github.com/containerd/containerd/v2/core/mount"
)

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

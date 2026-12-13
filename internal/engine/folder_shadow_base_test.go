package engine

// The shadow's pack boundary must be the published tip, as the Python
// launcher passed it (folderPending.Git.Base, takeFolderShadow), and not the
// folder's base: a folder created at an off-line base -- commits the client
// sent, in <store>/sent.git, not in the published line -- must keep a shadow
// that can still be read once the store (and sent.git with it) is gone, or
// its restore reports the folder lost. The regression was
// folderShadowJob passing r.Git.Base; this test drives folderShadowJob itself.

import (
	"bytes"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

func TestFolderShadowBoundaryIsThePublishedTip(t *testing.T) {
	fov := testFuseOverlayfs(t)
	d := t.TempDir()
	testOwnFuse(t, d)
	git := func(gd string, args ...string) string { return restoreGit(t, gd, nil, args...) }
	mk := func(repo string, files map[string][2]string, msg string, parents ...string) string {
		args := []string{"commit-tree", mkTree(t, repo, files), "-m", msg}
		for _, p := range parents {
			args = append(args, "-p", p)
		}
		return git(repo, args...)
	}
	// The published line: canon has ONE commit; the folder's base is a
	// commit the client sent (off-line), which canon never hears about.
	canon := filepath.Join(d, "canon.git")
	git(canon, "init", "-q", "--bare")
	published := mk(canon, map[string][2]string{"a.txt": {"100644", "A\n"}}, "published")
	git(canon, "update-ref", publishedRef, published)
	// sent.git: bare, borrowing canon's objects, holding the off-line base.
	if err := os.MkdirAll(filepath.Join(d, "store"), 0700); err != nil {
		t.Fatal(err)
	}
	sent := filepath.Join(d, "store", "sent.git")
	git(sent, "init", "-q", "--bare")
	os.MkdirAll(filepath.Join(sent, "objects", "info"), 0700)
	if err := os.WriteFile(filepath.Join(sent, "objects", "info", "alternates"), []byte(filepath.Join(canon, "objects")+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	offline := mk(sent, map[string][2]string{"a.txt": {"100644", "A\n"}, "b.txt": {"100644", "B\n"}}, "offline base", published)
	// The folder stands on the off-line base; its repository has it and a
	// working tree above it.
	repo := filepath.Join(d, "p", "folders", "f.git")
	os.MkdirAll(filepath.Dir(repo), 0700)
	git(repo, "init", "-q", "--bare")
	os.MkdirAll(filepath.Join(repo, "objects", "info"), 0700)
	if err := os.WriteFile(filepath.Join(repo, "objects", "info", "alternates"), []byte(filepath.Join(sent, "objects")+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	git(repo, "update-ref", "HEAD", offline)
	git(repo, "read-tree", offline)
	lower := filepath.Join(d, "lower")
	if err := os.MkdirAll(lower, 0700); err != nil {
		t.Fatal(err)
	}
	un := exec.Command("git", "--git-dir="+sent, "archive", offline)
	un.Env = gitEnv()
	tarOut, err := un.Output()
	if err != nil {
		t.Fatalf("archive: %v", err)
	}
	ex := exec.Command("tar", "-x", "-C", lower)
	ex.Stdin = bytes.NewReader(tarOut)
	if err := ex.Run(); err != nil {
		t.Fatalf("untar: %v", err)
	}
	upper := filepath.Join(d, "store", "upper")
	if err := os.MkdirAll(upper, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(upper, "c.txt"), []byte("C\n"), 0600); err != nil {
		t.Fatal(err)
	}
	hooks := filepath.Join(d, "hooks")
	os.MkdirAll(hooks, 0700)
	r := &folderRecord{ID: "f", Project: "p", Store: filepath.Join(d, "store"), BuildDirs: []string{}, Lowers: []string{lower}, MaxUpperBytes: 64 << 20, // takeFolderShadow's pending, exactly as it records it before the job.
		Pending: &folderPending{Op: "shadow", Base: published}, Git: &folderGit{Repo: repo, EmptyHooks: hooks, Canonical: canon, Base: offline, SentObjects: sent}}
	// The job writes its report to stdout; capture it so a "waiting" result
	// cannot pass as a shadow that was taken.
	outR, outW, err := os.Pipe()
	if err != nil {
		t.Fatal(err)
	}
	oldStdout := os.Stdout
	os.Stdout = outW
	jobErr := folderShadowJob(r, fov)
	os.Stdout = oldStdout
	outW.Close()
	var report bytes.Buffer
	_, _ = report.ReadFrom(outR)
	outR.Close()
	if jobErr != nil {
		t.Fatalf("shadow job: %v", jobErr)
	}
	t.Logf("shadow report: %s", strings.TrimSpace(report.String()))
	if strings.Contains(report.String(), `"waiting"`) || strings.Contains(report.String(), `"refused"`) {
		t.Fatalf("the shadow job neither waited nor refused but took no shadow: %s", report.String())
	}
	// The record names the folder's OWN base, never the pack boundary: restore
	// merges onto the record's base, so a published tip there would silently
	// revert the published line's changes (measured in the integrated build:
	// Go restored a.txt=A0 where Python kept A1).
	commit, recBase, _, why := shadowRecordOf(r)
	if why != "" || commit == "" {
		t.Fatalf("no shadow record: %s", why)
	}
	if got := recBase["base"]; got != r.Git.Base {
		t.Fatalf("the record's base is %v, want the folder's own base %s (the published tip %s is the pack boundary, not the record)", got, r.Git.Base, published)
	}
	rec, err := readRestoreShadow(r)
	if err != nil {
		t.Fatalf("the shadow is unreadable before the loss: %v", err)
	}
	// The store is lost: sent.git and the repository's alternates to it go.
	// (The canonical objects and the shadow repository survive; that is what
	// a restore has.)
	if err := os.RemoveAll(sent); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(filepath.Join(repo, "objects", "info", "alternates")); err != nil {
		t.Fatal(err)
	}
	if _, err := readRestoreShadow(r); err != nil {
		t.Fatalf("after the store loss the shadow is unreadable (%v): the pack excluded history only sent.git held, "+
			"because the boundary was the folder's base instead of the published tip (shadow commit %s)", err, rec.Commit)
	}
}

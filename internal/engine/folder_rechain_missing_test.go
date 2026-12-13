package engine

// The shadow's missing-object check excludes the PUBLISHED line: what the
// canonical objects own is not missing (ruling F8). The folder's base is a
// different commit, and when it is NOT an ancestor of the published tip (a
// folder rechained onto another line) excluding the base walks the published
// tip's own objects, finds nothing (they are all present), or -- the case that
// matters -- walks them and reports the ones the check never should have
// looked at.
//
// The two boundaries agree whenever the base is an ancestor of the published
// tip (their exclusions nest), so this fixture puts the base on a side line:
// measured with git rev-list --objects --missing=print, "^base" walks the
// published tip and "^published" does not.

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// TestShadowExcludesThePublishedLineNotTheBase: the published tip is missing
// its own commit object from every store, while the folder's base sits on a
// side line. The tip is the boundary, so the check never looks at it and the
// shadow is taken; a port that passed the base there walks the tip and waits.
func TestShadowExcludesThePublishedLineNotTheBase(t *testing.T) {
	fuse := testFuseOverlayfs(t)
	d := t.TempDir()
	testOwnFuse(t, d)
	git := func(gd string, args ...string) string { return restoreGit(t, gd, nil, args...) }
	canon := filepath.Join(d, "canon.git")
	git(canon, "init", "-q", "--bare")
	mk := func(files map[string][2]string, msg string, parents ...string) string {
		args := []string{"commit-tree", mkTree(t, canon, files), "-m", msg}
		for _, p := range parents {
			args = append(args, "-p", p)
		}
		return git(canon, args...)
	}
	root := mk(map[string][2]string{"a.txt": {"100644", "A\n"}}, "root")
	// The folder's base sits on a side line off the published one.
	base := mk(map[string][2]string{"a.txt": {"100644", "A\n"}, "x.txt": {"100644", "X\n"}}, "base on a side line", root)
	// The published tip descends from the root, not from the base, and adds a
	// file of its own whose blob the check must never look at.
	published := mk(map[string][2]string{"a.txt": {"100644", "A\n"}, "p.txt": {"100644", "P\n"}}, "published", root)
	git(canon, "update-ref", publishedRef, published)
	// The folder: its repository has HEAD at the base with a working tree, the
	// shadow repository and the git view the job builds.
	repo := filepath.Join(d, "p", "folders", "f.git")
	os.MkdirAll(filepath.Dir(repo), 0700)
	git(repo, "init", "-q", "--bare")
	os.MkdirAll(filepath.Join(repo, "objects", "info"), 0700)
	if err := os.WriteFile(filepath.Join(repo, "objects", "info", "alternates"), []byte(filepath.Join(canon, "objects")+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	git(repo, "update-ref", "HEAD", base)
	git(repo, "read-tree", base)
	lower := filepath.Join(d, "lower")
	os.MkdirAll(lower, 0700)
	un := exec.Command("git", "--git-dir="+canon, "archive", base)
	un.Env = gitEnv()
	tarOut, err := un.Output()
	if err != nil {
		t.Fatal(err)
	}
	ex := exec.Command("tar", "-x", "-C", lower)
	ex.Stdin = strings.NewReader(string(tarOut))
	if err := ex.Run(); err != nil {
		t.Fatal(err)
	}
	hooks := filepath.Join(d, "hooks")
	os.MkdirAll(hooks, 0700)
	r := &folderRecord{ID: "f", Project: "p", Store: filepath.Join(d, "store"), BuildDirs: []string{}, Lowers: []string{lower}, MaxUpperBytes: 64 << 20, Git: &folderGit{Repo: repo, EmptyHooks: hooks, Canonical: canon, Base: base}}
	os.MkdirAll(r.upper(), 0700)
	// The published tip's own blob goes from the canonical objects: the check,
	// bounded by the tip, must not look at it.
	blob := strings.TrimSpace(git(canon, "rev-parse", published+":p.txt"))
	_ = os.Remove(filepath.Join(canon, "objects", blob[:2], blob[2:]))
	// A branch names the published tip, so it is one of the TIPS the check
	// walks: only the ^published exclusion keeps it out of the walk.
	os.MkdirAll(filepath.Join(repo, "refs", "heads"), 0700)
	if err := os.WriteFile(filepath.Join(repo, "refs", "heads", "at-tip"), []byte(published+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	var out strings.Builder
	if err := runShadowGo(r, fuse, filepath.Join(canon, "objects"), base, published, &out); err != nil {
		t.Fatalf("shadow: %v", err)
	}
	t.Logf("Go report: %s", out.String())
	if strings.Contains(out.String(), `"waiting"`) {
		t.Fatalf("the shadow waits: %s (the boundary is the published tip %s, whose objects the check must not walk; "+
			"passing the folder's base %s there walks them)", out.String(), published, base)
	}
}

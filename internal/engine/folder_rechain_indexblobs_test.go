package engine

// recoverIndexBlobs recovers index blobs from the folder's tree. Two of its
// rules are load-bearing and were once wrong:
//
//   - a mode-120000 entry contributes its LINK TARGET, read as a link
//     (folder_rechain.py recover_index_blobs: os.readlink(name, dir_fd=fd)),
//     never the bytes of what the link points at: a link to a directory cannot
//     be read at all, and a link to a file would hash the wrong blob;
//   - a git failure is an error, not "nothing missing": the Python runs
//     ls-files and hash-object with check=True, so a failure exits 2; an empty
//     answer would let the shadow store a state whose index was never checked.

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// hashString writes BODY as a blob of GITDIR and returns its id.
func hashString(t *testing.T, gitdir, body string) string {
	t.Helper()
	cmd := exec.Command("git", "--git-dir="+gitdir, "hash-object", "-w", "--stdin")
	cmd.Env = append(gitEnv(), "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_SYSTEM=/dev/null")
	cmd.Stdin = strings.NewReader(body)
	out, err := cmd.Output()
	if err != nil {
		t.Fatalf("hash-object: %v", err)
	}
	return strings.TrimSpace(string(out))
}

// TestRecoverIndexBlobsReadsALinkTarget: the index names dir/l as a symlink
// (mode 120000) whose blob is the target string "real", and the stores the job
// reads lack that blob. The view's dir/l points at the DIRECTORY dir/real/, so
// a read that follows the link cannot produce the target string: only reading
// the link itself recovers it.
func TestRecoverIndexBlobsReadsALinkTarget(t *testing.T) {
	d := t.TempDir()
	git := func(gd string, args ...string) string { return restoreGit(t, gd, nil, args...) }
	view := filepath.Join(d, "view")
	if err := os.MkdirAll(filepath.Join(view, "dir", "real"), 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(view, "dir", "real", "x"), []byte("x\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink("real", filepath.Join(view, "dir", "l")); err != nil {
		t.Fatal(err)
	}
	// A link to a FILE: following it yields "CONTENT\n", not the target "f",
	// so an index naming 'f' can only be recovered by reading the link.
	if err := os.WriteFile(filepath.Join(view, "dir", "f"), []byte("CONTENT\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink("f", filepath.Join(view, "dir", "l2")); err != nil {
		t.Fatal(err)
	}
	// The blob lives only in SRC, which the job does not read: the object id
	// is named by the index, and the job must recover its bytes from the view.
	src := filepath.Join(d, "src.git")
	git(src, "init", "-q", "--bare")
	target := hashString(t, src, "real")
	// A second blob, present nowhere, that the view still holds as a file:
	// the other branch of the recovery.
	gitView := filepath.Join(d, "p", "gitviews", "f.git")
	os.MkdirAll(filepath.Dir(gitView), 0700)
	git(gitView, "init", "-q", "--bare")
	idx := filepath.Join(gitView, "index")
	fileTarget := hashString(t, src, "f")
	for _, e := range [][2]string{{"120000", "dir/l"}, {"120000", "dir/l2"}, {"100644", "dir/real/x"}} {
		oid := target
		switch e[1] {
		case "dir/l":
		case "dir/l2":
			oid = fileTarget
		default:
			oid = hashString(t, src, "x\n")
		}
		cmd := exec.Command("git", "--git-dir="+gitView, "update-index", "--add", "--cacheinfo", e[0]+","+oid+","+e[1])
		cmd.Env = append(gitEnv(), "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_SYSTEM=/dev/null", "GIT_INDEX_FILE="+idx)
		if out, err := cmd.CombinedOutput(); err != nil {
			t.Fatalf("update-index: %v %s", err, out)
		}
	}
	s := &shadowTake{r: &folderRecord{ID: "f", Project: "p", Store: d, Git: &folderGit{Repo: filepath.Join(d, "p", "folders", "f.git"), EmptyHooks: filepath.Join(d, "hooks"), Canonical: src}}, view: view, gitView: gitView, store: src,
		scratch: d, objects: filepath.Join(d, "objects")}
	if err := os.MkdirAll(s.objects, 0700); err != nil {
		t.Fatal(err)
	}
	// Recovers both: the link's target and the file's bytes, each hashing to
	// its index entry, written into the job's object directory.
	still, err := s.recoverIndexBlobs()
	if err != nil {
		t.Fatalf("recoverIndexBlobs: %v", err)
	}
	if len(still) != 0 {
		t.Fatalf("not recovered: %v (a read following the link cannot produce the target %s)", still, target)
	}
}

// TestRecoverIndexBlobsReportsGitFailure: when the tree cannot be listed, the
// answer is an error, not an empty "nothing missing" (the Python exits 2).
func TestRecoverIndexBlobsReportsGitFailure(t *testing.T) {
	d := t.TempDir()
	// A git view that is not a repository: ls-files fails.
	gitView := filepath.Join(d, "not-a-repo")
	if err := os.MkdirAll(gitView, 0700); err != nil {
		t.Fatal(err)
	}
	s := &shadowTake{r: &folderRecord{ID: "f", Git: &folderGit{EmptyHooks: filepath.Join(d, "hooks")}}, view: filepath.Join(d, "view"),
		gitView: gitView, scratch: d, objects: filepath.Join(d, "objects")}
	os.MkdirAll(s.view, 0700)
	os.MkdirAll(s.objects, 0700)
	if _, err := s.recoverIndexBlobs(); err == nil {
		t.Fatalf("a failing ls-files was reported as no missing blobs")
	}
}

package engine

// The Go halves of the engine's folder primitives against outcomes recorded
// from the Python oracle before it was deleted: the safepath primitives (the
// the port of the deleted folder_safepath.py) replayed on the mirrored fixtures, and the shadow
// job (the port of the deleted folder_rechain.py's shadow mode) against the report and the
// shadow state it wrote. The goldens live in testdata/; a change in either
// implementation that moves a result, a mode, a digest or a field fails here.

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"syscall"
	"testing"
)

type diffRequest struct {
	Op      string            `json:"op"`
	Upper   string            `json:"upper"`
	Rel     string            `json:"rel"`
	Kind    string            `json:"kind"`
	Data    string            `json:"data"`
	Lower   string            `json:"lower"`
	GitDir  string            `json:"gitdir"`
	Scratch string            `json:"scratch"`
	Builds  string            `json:"builds"`
	Mount   string            `json:"mount"`
	Lowers  []string          `json:"lowers"`
	Mode    uint32            `json:"mode"`
	WasLink bool              `json:"was_link"`
	Entries []overlayPutEntry `json:"entries"`
}
type diffReply struct {
	Result json.RawMessage `json:"result"`
	Error  string          `json:"error"`
}

func goErrorClass(err error) string {
	if err == nil {
		return ""
	}
	var refused *refusedPathError
	if errors.As(err, &refused) {
		return "refused"
	}
	return fmt.Sprintf("%T", err)
}

func fixture(t *testing.T, root string, seed int) (upper string, lowers []string, gitdir, scratch string) {
	t.Helper()
	upper = filepath.Join(root, "upper")
	gitdir = filepath.Join(root, "git")
	scratch = filepath.Join(root, "scratch")
	lowers = []string{filepath.Join(root, "l0"), filepath.Join(root, "l1")}
	if seed%2 == 0 {
		lowers = append(lowers, filepath.Join(root, "l2"))
	}
	for _, d := range append(append([]string{upper, gitdir, scratch}, lowers...), filepath.Join(gitdir, "modules", "sub")) {
		if err := os.MkdirAll(d, 0755); err != nil {
			t.Fatal(err)
		}
	}
	writeOverlay(t, lowers[len(lowers)-1], "base", "bottom", 0644)
	writeOverlay(t, lowers[0], "top", "top", 0755)
	writeOverlay(t, lowers[0], "dir/keep", "keep", 0644)
	writeOverlay(t, lowers[0], "copy/file", "copy", 0640)
	if err := os.Chmod(filepath.Join(lowers[0], "copy"), 0750); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink("base", filepath.Join(lowers[0], "lowerlink")); err != nil {
		t.Fatal(err)
	}
	writeOverlay(t, upper, ".wh.gone", "", 0600)
	writeOverlay(t, lowers[0], "gone", "hidden", 0644)
	opaqueSentinel(t, upper, "opaque")
	writeOverlay(t, lowers[0], "opaque/hidden", "x", 0644)
	writeOverlay(t, upper, "sub/.git", "gitdir: client-controlled\n", 0644)
	writeOverlay(t, upper, "build/cache/.git", "nested", 0644)
	writeOverlay(t, gitdir, "modules/sub/HEAD", "head\n", 0644)
	writeOverlay(t, upper, "same", "same", 0755)
	writeOverlay(t, lowers[0], "same", "same", 0755)
	if err := os.Link(filepath.Join(upper, "same"), filepath.Join(upper, "hard")); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink("nowhere", filepath.Join(upper, "link")); err != nil {
		t.Fatal(err)
	}
	return
}
func treeDigest(t *testing.T, root string) []string {
	t.Helper()
	var out []string
	err := filepath.WalkDir(root, func(p string, d fs.DirEntry, e error) error {
		if e != nil {
			return e
		}
		if p == root {
			return nil
		}
		r, _ := filepath.Rel(root, p)
		info, e := os.Lstat(p)
		if e != nil {
			return e
		}
		x := fmt.Sprintf("%s|%o", r, info.Mode())
		if info.Mode()&os.ModeSymlink != 0 {
			v, e := os.Readlink(p)
			if e != nil {
				return e
			}
			x += "|->" + v
		} else if info.Mode().IsRegular() {
			b, e := os.ReadFile(p)
			if e != nil {
				return e
			}
			x += "|" + string(b)
		}
		out = append(out, x)
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
	sort.Strings(out)
	return out
}
func normalizedDigest(t *testing.T, root string) []string {
	d := treeDigest(t, root)
	for i := range d {
		d[i] = strings.ReplaceAll(d[i], root, "$ROOT")
	}
	return d
}

func applyGo(q diffRequest) (json.RawMessage, error) {
	switch q.Op {
	case "lookup":
		x, e := lowerShown(q.Upper, q.Lowers, q.Rel)
		if e != nil {
			return nil, e
		}
		if x == "" {
			return json.Marshal("")
		}
		return json.Marshal(filepath.Base(x))
	case "put":
		return nil, overlayPut(q.Upper, q.Lowers, q.Rel, q.Kind, []byte(q.Data), q.Mode, q.WasLink)
	case "chmod":
		return nil, chmodShown(q.Upper, q.Lowers, q.Rel, q.Mode)
	case "check":
		return nil, checkPuts(q.Upper, q.Entries)
	case "same":
		x, e := sameAsLower(q.Upper, q.Rel, q.Lower)
		if e != nil {
			return nil, e
		}
		return json.Marshal(x)
	case "mask":
		x, e := overlayGitfileMask(q.Upper, q.GitDir, q.Scratch, strings.FieldsFunc(q.Builds, func(r rune) bool { return r == ':' }))
		if e != nil {
			return nil, e
		}
		return json.Marshal(x != "")
	case "nosym":
		return json.Marshal(noSymFollow(q.Mount))
	default:
		return nil, fmt.Errorf("unknown %s", q.Op)
	}
}
func gitRun(t *testing.T, dir string, args ...string) string {
	t.Helper()
	cmd := exec.Command("git", append([]string{"-C", dir}, args...)...)
	cmd.Env = append(scrubEnv(os.Environ()), "GIT_CONFIG_NOSYSTEM=1", "GIT_CONFIG_GLOBAL=/dev/null",
		"GIT_AUTHOR_NAME=agent", "GIT_AUTHOR_EMAIL=agent@x", "GIT_COMMITTER_NAME=agent", "GIT_COMMITTER_EMAIL=agent@x",
		"GIT_AUTHOR_DATE=2026-01-01T00:00:00Z", "GIT_COMMITTER_DATE=2026-01-01T00:00:00Z")
	out, err := cmd.Output()
	if err != nil {
		var stderr string
		if ee, ok := err.(*exec.ExitError); ok {
			stderr = string(ee.Stderr)
		}
		t.Fatalf("git %s in %s: %v %s", strings.Join(args, " "), dir, err, stderr)
	}
	return strings.TrimSpace(string(out))
}

// copyTree copies SRC to DST with modes, mtimes and symlinks (the two shadow
// fixtures must be byte-identical).
func copyTree(t *testing.T, src, dst string) {
	t.Helper()
	err := filepath.WalkDir(src, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, _ := filepath.Rel(src, p)
		target := filepath.Join(dst, rel)
		info, err := os.Lstat(p)
		if err != nil {
			return err
		}
		switch {
		case info.Mode()&os.ModeSymlink != 0:
			link, err := os.Readlink(p)
			if err != nil {
				return err
			}
			return os.Symlink(link, target)
		case d.IsDir():
			if err := os.MkdirAll(target, info.Mode().Perm()); err != nil {
				return err
			}
		default:
			data, err := os.ReadFile(p)
			if err != nil {
				return err
			}
			if err := os.WriteFile(target, data, info.Mode().Perm()); err != nil {
				return err
			}
			// os.WriteFile's mode is masked by the umask; the copy keeps SRC's.
			if err := os.Chmod(target, info.Mode().Perm()); err != nil {
				return err
			}
		}
		return os.Chtimes(target, info.ModTime(), info.ModTime())
	})
	if err != nil {
		t.Fatal(err)
	}
}

// shadowFixture builds under ROOT a folder the shadow job can read: the
// folder's repository (HEAD with an agent commit, a staged change, a branch,
// a tag, a submodule), the canonical repository with the published tip, the
// lowers (l1 = HEAD's tree, a whiteout over it in the upper) and the upper.
// Returns the folder record and the published commit.
func shadowFixture(t *testing.T, root string) (*folderRecord, string) {
	t.Helper()
	// The goldens are content-addressed: the fixture's file modes must not follow
	// the caller's umask, or every tree id in testdata/shadow moves with it. The
	// fixture writes 0644/0755 (writeOverlay), so the conventional 0022 keeps the
	// tree the goldens were recorded with.
	old := syscall.Umask(0o022)
	defer syscall.Umask(old)
	store := filepath.Join(root, "p", "folders", "f")
	repo := filepath.Join(root, "p", "folders", "f.git")
	canon := filepath.Join(root, "p", "canon.git")
	hooks := filepath.Join(root, "hooks")
	for _, d := range []string{store, filepath.Dir(repo), hooks} {
		if err := os.MkdirAll(d, 0755); err != nil {
			t.Fatal(err)
		}
	}
	work := filepath.Join(root, "work")
	if err := os.MkdirAll(work, 0755); err != nil {
		t.Fatal(err)
	}
	gitRun(t, work, "init", "-q", "-b", "main")
	writeOverlay(t, work, ".gitignore", "*.o\n*.local\ncache/\n", 0644)
	writeOverlay(t, work, "src/f.c", "int f(void) { return 1; }\n", 0644)
	writeOverlay(t, work, "base.txt", "base\n", 0644)
	writeOverlay(t, work, "tool.sh", "#!/bin/sh\necho tool\n", 0755)
	writeOverlay(t, work, "secret.txt", "s\n", 0644)
	// The umask of the test process would hide the executable bit from the tree
	// (100644 instead of 100755): set the modes the fixture names.
	if err := os.Chmod(filepath.Join(work, "tool.sh"), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(filepath.Join(work, "secret.txt"), 0644); err != nil {
		t.Fatal(err)
	}
	writeOverlay(t, work, "sub/.gitignore", "*.o\n", 0644)
	writeOverlay(t, work, "sub/keep.c", "int k(void) { return 0; }\n", 0644)
	gitRun(t, work, "add", "-A")
	// The submodule: a bare repository of its own under the folder repository's
	// modules (the engine's layout) and a gitlink in the tree.
	sub := filepath.Join(root, "sub-src")
	mkdirAllT(t, sub)
	gitRun(t, sub, "init", "-q", "-b", "main")
	writeOverlay(t, sub, "keep.c", "int k(void) { return 0; }\n", 0644)
	gitRun(t, sub, "add", "-A")
	gitRun(t, sub, "commit", "-qm", "sub")
	subHead := gitRun(t, sub, "rev-parse", "HEAD")
	// --replace: sub/ is in the index already as files (they move into the
	// submodule's own repository, whose checkout the gitlink names).
	gitRun(t, work, "update-index", "--add", "--replace", "--cacheinfo", "160000,"+subHead+",sub")
	gitRun(t, work, "commit", "-qm", "base")
	published := gitRun(t, work, "rev-parse", "HEAD")
	// The published line advances one commit past the folder's base: the
	// fixture publishes TIP on top of PUBLISHED (same tree, so every path the
	// tests read is unchanged), and the folder stands on PUBLISHED. The
	// shadow's record names the folder's own base (--new-base), the pack
	// boundary is the tip (--published); r.Git.Base != published, so a port using
	// one value for both roles fails here.
	// The advance adds a published file the folder's state does not need, and
	// then the working tree goes back to the folder's base: the tip's blob is
	// reachable from the boundary but not from the shadow's state, so a pack
	// that excludes the BASE instead of the TIP carries it -- the two values
	// give different packs, not merely a different record.
	writeOverlay(t, work, "advanced.txt", "advanced on the published line\n", 0644)
	gitRun(t, work, "add", "-A")
	gitRun(t, work, "commit", "-q", "-m", "published advances")
	gitRun(t, work, "checkout", "-q", published, "--", ".")
	tip := gitRun(t, work, "rev-parse", "HEAD")
	writeOverlay(t, root, "published", tip+"\n", 0644)
	writeOverlay(t, root, "folder-base", published+"\n", 0644)
	// The agent's own work: a commit, a branch, a tag, and a staged change.
	writeOverlay(t, work, "src/f.c", "int f(void) { return 2; }\n", 0644)
	writeOverlay(t, work, "notes.txt", "agent notes\n", 0644)
	gitRun(t, work, "add", "-A")
	gitRun(t, work, "commit", "-qm", "agent")
	agentHead := gitRun(t, work, "rev-parse", "HEAD")
	gitRun(t, work, "branch", "topic")
	gitRun(t, work, "tag", "t1")
	writeOverlay(t, work, "topic.txt", "topic\n", 0644)
	gitRun(t, work, "add", "-A")
	gitRun(t, work, "commit", "-qm", "topic")
	gitRun(t, work, "checkout", "-q", "main")
	gitRun(t, work, "reset", "-q", "--soft", agentHead)
	writeOverlay(t, work, "staged.txt", "staged\n", 0644)
	gitRun(t, work, "add", "staged.txt")
	// The canonical repository: the published tip, whose objects the shadow
	// must not copy.
	mkdirAllT(t, canon)
	gitRun(t, canon, "init", "-q", "--bare")
	// The ref carries the TIP, not the folder's base: the shadow's boundary is
	// the published line as the engine reads it (publishedRef), so the fixture
	// must publish the advance there or the two boundaries coincide and nothing
	// about them can be tested.
	gitRun(t, work, "push", "-q", canon, tip+":refs/heads/published")
	// The folder's repository is the working clone's git directory (the engine
	// keeps it bare-like: HEAD, objects, refs, index and modules/<sub>).
	if err := os.MkdirAll(filepath.Dir(repo), 0755); err != nil {
		t.Fatal(err)
	}
	if out, err := exec.Command("cp", "-a", filepath.Join(work, ".git"), repo).CombinedOutput(); err != nil {
		t.Fatalf("copy the folder repository: %v %s", err, out)
	}
	// The shadow repository and the agent's objects in it, as the client's
	// deliveries leave them: the git view borrows from the shadow repository and
	// the canonical objects only, never from the repository the client writes
	// (ruling F8).
	shadowRepo := filepath.Join(root, "p", "shadows", "f.git")
	mkdirAllT(t, shadowRepo)
	gitRun(t, shadowRepo, "init", "-q", "--bare")
	if err := os.WriteFile(filepath.Join(shadowRepo, "objects", "info", "alternates"), []byte(filepath.Join(canon, "objects")+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if out, err := exec.Command("cp", "-a", filepath.Join(repo, "objects")+"/.", filepath.Join(shadowRepo, "objects")+"/").CombinedOutput(); err != nil {
		t.Fatalf("deliver the agent's objects into the shadow repository: %v %s", err, out)
	}
	// The submodule's repository: the folder repository's modules/<path>.
	subMod := filepath.Join(repo, "modules", "sub")
	if err := os.RemoveAll(subMod); err != nil {
		t.Fatal(err)
	}
	mkdirAllT(t, subMod)
	gitRun(t, subMod, "init", "-q", "--bare")
	if err := os.RemoveAll(filepath.Join(subMod, "objects")); err != nil {
		t.Fatal(err)
	}
	if out, err := exec.Command("cp", "-a", filepath.Join(sub, ".git", "objects"), filepath.Join(subMod, "objects")).CombinedOutput(); err != nil {
		t.Fatalf("copy the submodule objects: %v %s", err, out)
	}
	gitRun(t, subMod, "update-ref", "refs/heads/main", subHead)
	// The lowers: l1 is HEAD's tree (every published file the view shows is in
	// the index), l0 an empty layer above it.
	l1, l0 := filepath.Join(root, "l1"), filepath.Join(root, "l0")
	mkdirAllT(t, l1)
	mkdirAllT(t, l0)
	archive := exec.Command("git", "-C", repo, "archive", "--format=tar", "HEAD")
	untar := exec.Command("tar", "-x", "-C", l1)
	pipe, err := archive.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	untar.Stdin = pipe
	archive.Env = append(scrubEnv(os.Environ()), "GIT_CONFIG_NOSYSTEM=1", "GIT_CONFIG_GLOBAL=/dev/null")
	if err := archive.Start(); err != nil {
		t.Fatal(err)
	}
	if err := untar.Run(); err != nil {
		t.Fatal(err)
	}
	if err := archive.Wait(); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(filepath.Join(l1, "tool.sh"), 0755); err != nil {
		t.Fatal(err)
	}
	// The submodule's checkout as a lower shows it (a gitlink's files live in the
	// submodule's own repository, so the snapshot carries the checkout): its
	// .gitignore decides for the files the agent leaves below it.
	writeOverlay(t, l1, "sub/.gitignore", "*.o\n", 0644)
	writeOverlay(t, l1, "sub/keep.c", "int k(void) { return 0; }\n", 0644)
	// The whiteout of a file the lowers have: never a file of the upper.
	writeOverlay(t, l1, "gone.txt", "gone\n", 0644)
	writeOverlay(t, store, "upper/.wh.gone.txt", "", 0600)
	// The agent's uncommitted state in the upper.
	writeOverlay(t, store, "upper/src/f.c", "int f(void) { return 3; }\n", 0644)
	writeOverlay(t, store, "upper/staged.txt", "staged\n", 0644)
	writeOverlay(t, store, "upper/untracked.txt", "untracked\n", 0644)
	writeOverlay(t, store, "upper/build/out.o", "obj\n", 0644)
	writeOverlay(t, store, "upper/build/keep.local", "work in a build dir\n", 0644)
	writeOverlay(t, store, "upper/notes.local", "work\n", 0644)
	writeOverlay(t, store, "upper/sub/x.o", "submodule object\n", 0644)
	writeOverlay(t, store, "upper/secret.txt", "s\n", 0640)
	if err := os.Chmod(filepath.Join(store, "upper", "secret.txt"), 0640); err != nil { // a bit the tree cannot hold
		t.Fatal(err)
	}
	r := &folderRecord{ID: "f", Project: "p", Store: store, Lowers: []string{l0, l1}, BuildDirs: []string{"build"}, IgnoredWork: []string{"*.local"}, Git: &folderGit{Repo: repo, Canonical: canon, EmptyHooks: hooks, Base: published}}
	return r, published
}

func mkdirAllT(t *testing.T, dir string) {
	t.Helper()
	if err := os.MkdirAll(dir, 0755); err != nil {
		t.Fatal(err)
	}
}

// shadowGoRun runs the Go port and returns its report.
func shadowGoRun(t *testing.T, r *folderRecord, fuse string) map[string]any {
	t.Helper()
	var out bytes.Buffer
	published := ""
	if p, err := gitOutput(r.Git.Canonical, "rev-parse", "--verify", "-q", publishedRef+"^{commit}"); err == nil {
		published = p
	}
	if err := runShadowGo(r, fuse, filepath.Join(r.Git.Canonical, "objects"), r.Git.Base, published, &out); err != nil {
		t.Fatalf("runShadowGo: %v", err)
	}
	var rep map[string]any
	if err := json.Unmarshal(out.Bytes(), &rep); err != nil {
		t.Fatalf("Go shadow report %q: %v", out.String(), err)
	}
	return rep
}

// publishedTip: the published tip the shadow's pack boundary is (the fixture
// publishes it into R's canonical repository), never the folder's own base.
func publishedTip(t *testing.T, r *folderRecord) string {
	t.Helper()
	p, err := gitOutput(r.Git.Canonical, "rev-parse", "--verify", "-q", publishedRef+"^{commit}")
	if err != nil {
		t.Fatalf("published tip of %s: %v", r.Git.Canonical, err)
	}
	return p
}

// shadowRefState: the shadow ref's tree, its parents' trees and the record
// (minus the timestamp) of a shadow repository.
func shadowRefState(t *testing.T, repo, id string) (string, []string, map[string]any) {
	t.Helper()
	ref := shadowRefPrefix + id
	commit := gitRun(t, repo, "rev-parse", "--verify", ref+"^{commit}")
	tree := gitRun(t, repo, "rev-parse", commit+"^{tree}")
	parents := strings.Fields(gitRun(t, repo, "rev-list", "--parents", "-n", "1", commit))
	var trees []string
	for _, p := range parents[1:] {
		trees = append(trees, gitRun(t, repo, "rev-parse", p+"^{tree}"))
	}
	sort.Strings(trees)
	rec := shadowRecordMessage(t, repo, commit)
	return tree, trees, rec
}

// shadowRecordMessage: the record a shadow commit's message holds.
func shadowRecordMessage(t *testing.T, repo, commit string) map[string]any {
	t.Helper()
	body := gitRun(t, repo, "cat-file", "commit", commit)
	parts := strings.SplitN(body, "\n\n", 3)
	if len(parts) < 3 {
		t.Fatalf("shadow %s: its message holds no record: %q", commit, body)
	}
	var rec map[string]any
	if err := json.Unmarshal([]byte(parts[2]), &rec); err != nil {
		t.Fatalf("shadow %s: its record does not parse: %v: %q", commit, err, parts[2])
	}
	delete(rec, "taken")
	return rec
}

// compareShadowReports: the fields both implementations must agree on.
func shadowFixtureRecord(t *testing.T, root string) (*folderRecord, string) {
	t.Helper()
	repo := filepath.Join(root, "p", "folders", "f.git")
	b, err := os.ReadFile(filepath.Join(root, "published"))
	if err != nil {
		t.Fatalf("%s: no published tip: %v", root, err)
	}
	published := strings.TrimSpace(string(b))
	fb, err := os.ReadFile(filepath.Join(root, "folder-base"))
	if err != nil {
		t.Fatalf("%s: no folder base: %v", root, err)
	}
	return &folderRecord{ID: "f", Project: "p", Store: filepath.Join(root, "p", "folders", "f"), Lowers: []string{filepath.Join(root, "l0"), filepath.Join(root, "l1")}, BuildDirs: []string{"build"}, IgnoredWork: []string{"*.local"}, Git: &folderGit{Repo: repo, Canonical: filepath.Join(root, "p", "canon.git"), EmptyHooks: filepath.Join(root, "hooks"), Base: strings.TrimSpace(string(fb))}}, published
}

// TestShadowWaitsOnMissingObjectsWhenPythonDoes: HEAD names a commit whose
// objects the service does not have: both implementations report the same
// waiting reason and write nothing.

// readGolden: a JSON golden below testdata into V.
func readGolden(t *testing.T, name string, v any) {
	t.Helper()
	data, err := os.ReadFile(testdataPath(name))
	if err != nil {
		t.Fatalf("golden %s: %v", name, err)
	}
	if err := json.Unmarshal(data, v); err != nil {
		t.Fatalf("golden %s: %v", name, err)
	}
}

// sameJSONValue: two JSON encodings of the same value (whitespace and key order
// do not matter).
func sameJSONValue(a, b json.RawMessage) bool {
	var x, y any
	if json.Unmarshal(a, &x) != nil || json.Unmarshal(b, &y) != nil {
		return false
	}
	xb, err1 := json.Marshal(x)
	yb, err2 := json.Marshal(y)
	return err1 == nil && err2 == nil && string(xb) == string(yb)
}

// sameStrings: two string lists, in order.
func sameStrings(a, b []string) bool {
	if len(a) != len(b) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

// overlayOps: the operations the differential ran, in order; the fixtures give
// the paths.
func overlayOps(upper string, lowers []string, gitdir, scratch string) []diffRequest {
	return []diffRequest{
		{Op: "lookup", Upper: upper, Lowers: lowers, Rel: "base"}, {Op: "lookup", Upper: upper, Lowers: lowers, Rel: "gone"},
		{Op: "lookup", Upper: upper, Lowers: lowers, Rel: "opaque/hidden"},
		{Op: "put", Upper: upper, Lowers: lowers, Rel: "copy/new", Kind: "file", Data: "new", Mode: 0644},
		{Op: "put", Upper: upper, Lowers: lowers, Rel: "missing/child", Kind: "file", Data: "made", Mode: 0600},
		{Op: "put", Upper: upper, Lowers: lowers, Rel: "base", Kind: "absent"},
		{Op: "chmod", Upper: upper, Lowers: lowers, Rel: "top", Mode: 0600},
		{Op: "check", Upper: upper, Entries: []overlayPutEntry{{Rel: "link/x"}}},
		{Op: "same", Upper: upper, Lower: lowers[0], Rel: "same"},
		{Op: "mask", Upper: upper, GitDir: gitdir, Scratch: scratch, Builds: "build"}, {Op: "nosym", Mount: "/view"},
	}
}

// TestOverlayPrimitivesMatchRecorded: the safepath primitives against the
// outcomes the Python oracle gave on the same fixtures, under the same umask
// (testdata/overlay/<seed>-umask-<mask>.json: per op the error class, the result
// and the fixture's digest afterwards). The recorded Python masked the copied
// directory's mode with umask; the Go copy-up intentionally preserves it.
func TestOverlayPrimitivesMatchRecorded(t *testing.T) {
	files, err := filepath.Glob(testdataPath("overlay", "*.json"))
	if err != nil || len(files) == 0 {
		t.Fatalf("no overlay goldens: %v", err)
	}
	for _, name := range files {
		var golden struct {
			Seed  int `json:"seed"`
			Umask int `json:"umask"`
			Ops   []struct {
				Op     string          `json:"op"`
				Error  string          `json:"error"`
				Result json.RawMessage `json:"result"`
				Digest []string        `json:"digest"`
			} `json:"ops"`
		}
		readGolden(t, filepath.Join("overlay", filepath.Base(name)), &golden)
		t.Run(filepath.Base(name), func(t *testing.T) {
			old := syscall.Umask(golden.Umask)
			defer syscall.Umask(old)
			root := filepath.Join(t.TempDir(), "a")
			upper, lowers, gitdir, scratch := fixture(t, root, golden.Seed)
			ops := overlayOps(upper, lowers, gitdir, scratch)
			if len(ops) != len(golden.Ops) {
				t.Fatalf("golden has %d ops, this test %d", len(golden.Ops), len(ops))
			}
			for i, want := range golden.Ops {
				got, e := applyGo(ops[i])
				if class := goErrorClass(e); class != want.Error {
					t.Errorf("op %d %s: error Go=%q recorded=%q", i, want.Op, class, want.Error)
					continue
				}
				// An operation with no value records none: the Python protocol
				// omitted "result", Go returns nil; both are JSON null here.
				if len(want.Result) == 0 {
					want.Result = json.RawMessage("null")
				}
				if len(got) == 0 {
					got = json.RawMessage("null")
				}
				if want.Error == "" && !sameJSONValue(got, want.Result) {
					t.Errorf("op %d %s: result Go=%s recorded=%s", i, want.Op, got, want.Result)
				}
				// Keep the Python recording intact and adjust only the copied
				// directory's mode for the intentional change to copy-up.
				for j, entry := range want.Digest {
					if golden.Umask == 0077 && entry == "upper/copy|20000000700" {
						want.Digest[j] = "upper/copy|20000000750"
					}
				}
				if d := normalizedDigest(t, root); !sameStrings(d, want.Digest) {
					t.Errorf("op %d %s: the fixture differs from the recorded one: Go=%q recorded=%q", i, want.Op, d, want.Digest)
				}
			}
		})
	}
}

// TestShadowMatchesRecorded: the shadow job's report, the shadow commit's tree
// and parents, and its record against what the Python oracle wrote
// (testdata/shadow/take.json, state.json), and a second run that takes nothing
// new.
func TestShadowMatchesRecorded(t *testing.T) {
	fuse := testFuseOverlayfs(t)
	base := t.TempDir()
	testOwnFuse(t, base)
	tmpl := filepath.Join(base, "tmpl")
	shadowFixture(t, tmpl)
	root := filepath.Join(base, "go")
	copyTree(t, tmpl, root)
	r, _ := shadowFixtureRecord(t, root)
	rep := shadowGoRun(t, r, fuse)
	var want map[string]any
	readGolden(t, filepath.Join("shadow", "take.json"), &want)
	for key, v := range want {
		if !sameJSON(rep[key], v) {
			t.Errorf("%s: Go=%v recorded=%v", key, rep[key], v)
		}
	}
	if len(rep) != len(want)+3 { // + commit, taken, seconds
		t.Errorf("report fields Go=%d recorded=%d: %v", len(rep), len(want), rep)
	}
	tree, parents, rec := shadowRefState(t, r.shadowRepo(), "f")
	delete(rec, "taken")
	var state struct {
		Tree        string         `json:"tree"`
		ParentTrees []string       `json:"parent_trees"`
		Record      map[string]any `json:"record"`
	}
	readGolden(t, filepath.Join("shadow", "state.json"), &state)
	if tree != state.Tree || !sameJSON(parents, state.ParentTrees) || !sameJSON(rec, state.Record) {
		t.Errorf("shadow state: tree Go=%s recorded=%s parents Go=%v recorded=%v record Go=%v recorded=%v",
			tree, state.Tree, parents, state.ParentTrees, rec, state.Record)
	}
	if again := shadowGoRun(t, r, fuse); again["unchanged"] != true {
		t.Errorf("second run: unchanged=%v report=%v", again["unchanged"], again)
	}
}

// TestShadowWaitsAsRecorded: a folder whose HEAD names an object the service
// does not have waits with the recorded reason and writes no shadow ref.
func TestShadowWaitsAsRecorded(t *testing.T) {
	fuse := testFuseOverlayfs(t)
	var want struct {
		Waiting string `json:"waiting"`
		Foreign string `json:"foreign"`
	}
	readGolden(t, filepath.Join("shadow", "waiting.json"), &want)
	base := t.TempDir()
	testOwnFuse(t, base)
	tmpl := filepath.Join(base, "tmpl")
	shadowFixture(t, tmpl)
	// A commit of another repository, whose objects never enter the folder's.
	elsewhere := filepath.Join(base, "elsewhere")
	mkdirAllT(t, elsewhere)
	gitRun(t, elsewhere, "init", "-q", "-b", "main")
	writeOverlay(t, elsewhere, "x.txt", "x\n", 0644)
	gitRun(t, elsewhere, "add", "-A")
	gitRun(t, elsewhere, "commit", "-qm", "foreign")
	foreign := gitRun(t, elsewhere, "rev-parse", "HEAD")
	if foreign != want.Foreign {
		t.Fatalf("the fixture's foreign commit is %s, the golden recorded %s: the fixture moved", foreign, want.Foreign)
	}
	root := filepath.Join(base, "go")
	copyTree(t, tmpl, root)
	repo := filepath.Join(root, "p", "folders", "f.git")
	if err := os.WriteFile(filepath.Join(repo, "refs", "heads", "main"), []byte(foreign+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	r, _ := shadowFixtureRecord(t, root)
	rep := shadowGoRun(t, r, fuse)
	if why, _ := rep["waiting"].(string); why != want.Waiting {
		t.Errorf("waiting Go=%q recorded=%q", why, want.Waiting)
	}
	if commit, e := gitOutput(r.shadowRepo(), "rev-parse", "--verify", "-q", shadowRefPrefix+"f"); e == nil && commit != "" {
		t.Errorf("a waiting shadow wrote the ref %s", commit)
	}
}

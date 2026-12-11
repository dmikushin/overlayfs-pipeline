package main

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

// pyOverlay is deliberately a subprocess protocol: Python remains the oracle
// and is never linked into the Go test process.  Every request is one JSON line.
const pyOverlay = `
import json, os, sys
import folder_safepath as s

def errclass(e):
    if e is None: return None
    return 'refused' if isinstance(e, s.Refused) else type(e).__name__
def run(q):
    try:
        op=q['op']; u=q['upper']; ls=q.get('lowers',[])
        if op=='lookup':
            x=s.lower_shown(u,ls,q['rel']); return {'result': os.path.basename(x) if x else ''}
        if op=='put':
            s.put(u,ls,q['rel'],q['kind'],q.get('data','').encode(),q.get('mode',420),q.get('was_link',False)); return {}
        if op=='chmod': s.chmod_shown(u,ls,q['rel'],q['mode']); return {}
        if op=='check': s.check_puts(u,[(x['Rel'],x['WasLink']) for x in q['entries']]); return {}
        if op=='same': return {'result':s.same_as_lower(u,q['rel'],q['lower'])}
        if op=='mask': return {'result':bool(s.gitfile_mask(u,q['gitdir'],q['scratch'],q.get('builds','')))}
        if op=='nosym': return {'result':s.nosymfollow(q['mount'])}
        raise ValueError(op)
    except Exception as e: return {'error':errclass(e)}
for l in sys.stdin:
    print(json.dumps(run(json.loads(l))))
`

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

func runPythonOverlay(t *testing.T, q diffRequest) diffReply {
	t.Helper()
	b, err := json.Marshal(q)
	if err != nil {
		t.Fatal(err)
	}
	cmd := exec.Command("python3", "-c", pyOverlay)
	// The oracle is this tree's folder_safepath.py, found from cwd.
	cmd.Dir = repoRoot(t)
	cmd.Stdin = bytes.NewReader(append(b, '\n'))
	out, err := cmd.Output()
	if err != nil {
		t.Fatalf("python protocol: %v", err)
	}
	var r diffReply
	if err := json.Unmarshal(out, &r); err != nil {
		t.Fatalf("python reply %q: %v", out, err)
	}
	return r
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
func translate(q diffRequest, aRoot, bRoot string) diffRequest {
	j, _ := json.Marshal(q)
	s := strings.ReplaceAll(string(j), aRoot, bRoot)
	var r diffRequest
	_ = json.Unmarshal([]byte(s), &r)
	return r
}

// repoRoot is the checked-out tree the test runs in: python3 imports
// folder_safepath.py from it.
func repoRoot(t *testing.T) string {
	t.Helper()
	root, err := filepath.Abs(filepath.Join("..", ".."))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(root, "folder_safepath.py")); err != nil {
		t.Skipf("python oracle: %v", err)
	}
	if _, err := exec.LookPath("python3"); err != nil {
		t.Skip("python oracle: python3 not found")
	}
	return root
}

func TestOverlayPythonDifferential(t *testing.T) {
	repoRoot(t)
	seeds := []int{17, 41, 99}
	umasks := []int{0077, 0022}
	calls := 0
	for _, seed := range seeds {
		for _, mask := range umasks {
			t.Run(fmt.Sprintf("seed-%d-umask-%#o", seed, mask), func(t *testing.T) {
				old := syscall.Umask(mask)
				defer syscall.Umask(old)
				a := filepath.Join(t.TempDir(), "a")
				b := filepath.Join(filepath.Dir(a), "b")
				au, al, ag, as := fixture(t, a, seed)
				_, _, _, _ = fixture(t, b, seed)
				ops := []diffRequest{
					{Op: "lookup", Upper: au, Lowers: al, Rel: "base"}, {Op: "lookup", Upper: au, Lowers: al, Rel: "gone"}, {Op: "lookup", Upper: au, Lowers: al, Rel: "opaque/hidden"},
					{Op: "put", Upper: au, Lowers: al, Rel: "copy/new", Kind: "file", Data: "new", Mode: 0644}, {Op: "put", Upper: au, Lowers: al, Rel: "missing/child", Kind: "file", Data: "made", Mode: 0600}, {Op: "put", Upper: au, Lowers: al, Rel: "base", Kind: "absent"},
					{Op: "chmod", Upper: au, Lowers: al, Rel: "top", Mode: 0600}, {Op: "check", Upper: au, Entries: []overlayPutEntry{{Rel: "link/x"}}}, {Op: "same", Upper: au, Lower: al[0], Rel: "same"},
					{Op: "mask", Upper: au, GitDir: ag, Scratch: as, Builds: "build"}, {Op: "nosym", Mount: "/view"},
				}
				for n, q := range ops {
					g, e := applyGo(q)
					py := runPythonOverlay(t, translate(q, a, b))
					gc := goErrorClass(e)
					if gc != py.Error {
						t.Fatalf("seed=%d op=%d %s error Go=%q Python=%q", seed, n, q.Op, gc, py.Error)
					}
					if gc != "" {
						continue
					}
					if q.Op == "nosym" {
						var ga, pa []string
						if json.Unmarshal(g, &ga) != nil || json.Unmarshal(py.Result, &pa) != nil || strings.Join(ga, "\x00") != strings.Join(pa, "\x00") {
							t.Fatalf("seed=%d op=%d %s argv Go=%s Python=%s", seed, n, q.Op, g, py.Result)
						}
					} else if !bytes.Equal(g, py.Result) {
						t.Fatalf("seed=%d op=%d %s result Go=%s Python=%s", seed, n, q.Op, g, py.Result)
					}
					calls++
					ad := normalizedDigest(t, a)
					bd := normalizedDigest(t, b)
					if strings.Join(ad, "\n") != strings.Join(bd, "\n") {
						limit := len(ad)
						if len(bd) < limit {
							limit = len(bd)
						}
						for i := 0; i < limit; i++ {
							if ad[i] != bd[i] {
								t.Fatalf("seed=%d op=%d %s tree mismatch at=%d Go=%q Python=%q", seed, n, q.Op, i, ad[i], bd[i])
							}
						}
						t.Fatalf("seed=%d op=%d %s tree length Go=%d Python=%d", seed, n, q.Op, len(ad), len(bd))
					}
				}
			})
		}
	}
	if calls != len(seeds)*len(umasks)*10 {
		t.Fatalf("calls=%d", calls)
	}
}

// ------------------------------------------------------- shadow differential
//
// The shadow job is run twice on identical fixtures: once by the Go port
// (runShadowGo) and once by the Python oracle (folder_rechain.py --mode
// shadow). The reports must agree field by field (the commits cannot: the
// record carries a timestamp and the Go record is compact JSON), the shadow
// trees must be the same tree, and each side must read the other's shadow
// record (folder_rechain.shadow_record vs shadowRecordOf).

// gitRun runs git in DIR with the engine's neutral author and no global config
// and returns its trimmed stdout.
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
	// boundary is the tip (--published); r.Base != published, so a port using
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
	r := &folderRecord{ID: "f", Project: "p", Repo: repo, Store: store, Canonical: canon, EmptyHooks: hooks,
		Lowers: []string{l0, l1}, Base: published, BuildDirs: []string{"build"}, IgnoredWork: []string{"*.local"}}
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
	if p, err := gitOutput(r.Canonical, "rev-parse", "--verify", "-q", publishedRef+"^{commit}"); err == nil {
		published = p
	}
	if err := runShadowGo(r, fuse, filepath.Join(r.Canonical, "objects"), r.Base, published, &out); err != nil {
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
	p, err := gitOutput(r.Canonical, "rev-parse", "--verify", "-q", publishedRef+"^{commit}")
	if err != nil {
		t.Fatalf("published tip of %s: %v", r.Canonical, err)
	}
	return p
}

// shadowPythonRun runs folder_rechain.py --mode shadow (the oracle) on R's
// fixture and returns its report.
func shadowPythonRun(t *testing.T, r *folderRecord, fuse string) map[string]any {
	t.Helper()
	view, err := buildFolderGitView(r) // the engine builds it before the script runs
	if err != nil {
		t.Fatal(err)
	}
	args := []string{"folder_rechain.py", "--mode", "shadow", "--upper", r.upper(), "--work", r.work(),
		"--old-lowers", strings.Join(r.Lowers, ":"), "--new-lowers", strings.Join(r.Lowers, ":"),
		"--store", filepath.Join(r.Canonical, "objects"), "--new-base", r.Base, "--published", publishedTip(t, r),
		"--scratch", r.scratch() + "-shadow", "--plan", r.planDir(), "--fov", fuse,
		"--git-dir", view, "--hooks-dir", r.EmptyHooks, "--build-dirs", strings.Join(r.BuildDirs, ":"),
		"--ignored-work", strings.Join(r.IgnoredWork, ":"), "--shadow-repo", r.shadowRepo(),
		"--shadow-ref", shadowRefPrefix + r.ID, "--folder", r.ID}
	cmd := exec.Command("python3", args...)
	cmd.Dir = repoRoot(t)
	cmd.Env = append(scrubEnv(os.Environ()), "GIT_CONFIG_NOSYSTEM=1", "GIT_CONFIG_GLOBAL=/dev/null")
	out, err := cmd.Output()
	if err != nil {
		var stderr string
		if ee, ok := err.(*exec.ExitError); ok {
			stderr = string(ee.Stderr)
		}
		t.Fatalf("python shadow: %v %s", err, stderr)
	}
	var rep map[string]any
	if err := json.Unmarshal(out, &rep); err != nil {
		t.Fatalf("python shadow report %q: %v", out, err)
	}
	return rep
}

// shadowState: the shadow ref's tree, its parents' trees and the record
// (minus the timestamp) of a shadow repository.
func shadowState(t *testing.T, repo, id string) (string, []string, map[string]any) {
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
func compareShadowReports(t *testing.T, gr, pr map[string]any) {
	t.Helper()
	for _, key := range []string{"mode", "head", "head_tree", "index_tree", "w_tree", "clean",
		"ignored_work", "ignored_work_not_stored", "ignored_build", "modes", "unchanged"} {
		if !sameJSON(gr[key], pr[key]) {
			t.Errorf("%s: Go=%v Python=%v", key, gr[key], pr[key])
		}
	}
	if _, ok := gr["waiting"]; ok != func() bool { _, k := pr["waiting"]; return k }() || !sameJSON(gr["waiting"], pr["waiting"]) {
		t.Errorf("waiting: Go=%v Python=%v", gr["waiting"], pr["waiting"])
	}
}

// shadowPythonRead: folder_rechain.shadow_record on a shadow repository (the
// oracle's reader of the record the Go port wrote).
func shadowPythonRead(t *testing.T, repo, id string) (string, map[string]any) {
	t.Helper()
	const read = `
import json, sys, types
import folder_rechain as fr
o = types.SimpleNamespace(shadow_repo=sys.argv[1], shadow_ref=sys.argv[2])
safe = ["git", "-c", "core.hooksPath=/dev/null", "-c", "core.fsmonitor=false", "-c", "safe.directory=*"]
commit, rec = fr.shadow_record(o, {"GIT_CONFIG_NOSYSTEM": "1"}, safe)
print(json.dumps({"commit": commit, "record": rec if isinstance(rec, dict) else None}))
`
	out := exec.Command("python3", "-c", read, repo, shadowRefPrefix+id)
	out.Dir = repoRoot(t)
	stdout, err := out.Output()
	if err != nil {
		var stderr string
		if ee, ok := err.(*exec.ExitError); ok {
			stderr = string(ee.Stderr)
		}
		t.Fatalf("python shadow_record: %v %s", err, stderr)
	}
	var got struct {
		Commit string         `json:"commit"`
		Record map[string]any `json:"record"`
	}
	if err := json.Unmarshal(stdout, &got); err != nil {
		t.Fatalf("python shadow_record reply %q: %v", stdout, err)
	}
	return got.Commit, got.Record
}

// TestShadowGoMatchesPython: the Go shadow port against folder_rechain.py's
// --mode shadow on two identical fixtures.
func TestShadowGoMatchesPython(t *testing.T) {
	fuse := testFuseOverlayfs(t)
	repoRoot(t)
	base := t.TempDir()
	tmpl := filepath.Join(base, "tmpl")
	shadowFixture(t, tmpl)
	goRoot, pyRoot := filepath.Join(base, "go"), filepath.Join(base, "py")
	copyTree(t, tmpl, goRoot)
	copyTree(t, tmpl, pyRoot)
	gr, published := shadowFixtureRecord(t, goRoot)
	pr, _ := shadowFixtureRecord(t, pyRoot)
	// The folder's base is NOT the published tip: that is what makes the two
	// values distinguishable (the record names the base, the pack boundary is
	// the tip). The two fixtures must agree on the tip.
	if gr.Base != pr.Base || gr.Base == published {
		t.Fatalf("fixtures: Go base=%s Python base=%s published=%s (the base must differ from the tip)", gr.Base, pr.Base, published)
	}
	goRep := shadowGoRun(t, gr, fuse)
	pyRep := shadowPythonRun(t, pr, fuse)
	t.Logf("Go report: %v", goRep)
	compareShadowReports(t, goRep, pyRep)
	if goRep["waiting"] != nil {
		t.Skipf("the fixture waits (%v): the fixture is wrong", goRep["waiting"])
	}
	// The working tree's shadow is the same tree on both sides, with the same
	// parents' trees and the same record (the commit's bytes differ: the
	// record's timestamp and the JSON spacing).
	goTree, goParents, goRec := shadowState(t, gr.shadowRepo(), "f")
	pyTree, pyParents, pyRec := shadowState(t, pr.shadowRepo(), "f")
	if goTree != pyTree || goRep["w_tree"] != goTree {
		t.Errorf("shadow tree: Go=%s Python=%s report Go=%v", goTree, pyTree, goRep["w_tree"])
	}
	if !sameJSON(goParents, pyParents) {
		t.Errorf("shadow parents' trees: Go=%v Python=%v", goParents, pyParents)
	}
	if !sameJSON(goRec, pyRec) {
		t.Errorf("shadow record: Go=%v Python=%v", goRec, pyRec)
	}
	// The record's "base" is the folder's own base, not the pack boundary: a
	// port that puts the published tip here makes restore merge onto the tip
	// and silently revert the published line's changes.
	if goRec["base"] != gr.Base || pyRec["base"] != pr.Base {
		t.Errorf("record base: Go=%v (r.Base %s) Python=%v (r.Base %s)", goRec["base"], gr.Base, pyRec["base"], pr.Base)
	}
	if gr.Base == published {
		t.Errorf("the fixture no longer exercises r.Base != published: both are %s", published)
	}
	// Each implementation reads the other's shadow.
	if commit, rec := shadowPythonRead(t, gr.shadowRepo(), "f"); commit == "" || rec == nil ||
		!sameJSON(rec["head"], goRep["head"]) || !sameJSON(rec["w_tree"], goRep["w_tree"]) || !sameJSON(rec["refs"], goRec["refs"]) {
		t.Errorf("python reads the Go shadow: commit=%q record=%v", commit, rec)
	}
	if commit, rec, wTree, why := shadowRecordOf(pr); commit == "" || why != "" ||
		!sameJSON(rec["head"], pyRep["head"]) || !sameJSON(rec["head"], goRep["head"]) || wTree != pyRep["w_tree"] {
		t.Errorf("Go reads the python shadow: commit=%q tree=%s record=%v why=%s", commit, wTree, rec, why)
	}
	// A second run of either side takes nothing new: the record matches.
	for name, rep := range map[string]map[string]any{"Go": shadowGoRun(t, gr, fuse), "Python": shadowPythonRun(t, pr, fuse)} {
		if rep["unchanged"] != true {
			t.Errorf("%s second run: unchanged=%v report=%v", name, rep["unchanged"], rep)
		}
	}
}

// shadowFixtureRecord: the record of the fixture at ROOT (the fixture built by
// shadowFixture or copied from one) and its published tip.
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
	return &folderRecord{ID: "f", Project: "p", Repo: repo, Store: filepath.Join(root, "p", "folders", "f"),
		Canonical: filepath.Join(root, "p", "canon.git"), EmptyHooks: filepath.Join(root, "hooks"),
		Lowers: []string{filepath.Join(root, "l0"), filepath.Join(root, "l1")}, Base: strings.TrimSpace(string(fb)),
		BuildDirs: []string{"build"}, IgnoredWork: []string{"*.local"}}, published
}

// TestShadowWaitsOnMissingObjectsWhenPythonDoes: HEAD names a commit whose
// objects the service does not have: both implementations report the same
// waiting reason and write nothing.
func TestShadowWaitsOnMissingObjectsWhenPythonDoes(t *testing.T) {
	fuse := testFuseOverlayfs(t)
	repoRoot(t)
	base := t.TempDir()
	tmpl := filepath.Join(base, "tmpl")
	shadowFixture(t, tmpl)
	// A commit of another repository, whose objects never enter the folder's:
	// HEAD names it, so the folder has to wait for a delivery (ruling F8).
	elsewhere := filepath.Join(base, "elsewhere")
	mkdirAllT(t, elsewhere)
	gitRun(t, elsewhere, "init", "-q", "-b", "main")
	writeOverlay(t, elsewhere, "x.txt", "x\n", 0644)
	gitRun(t, elsewhere, "add", "-A")
	gitRun(t, elsewhere, "commit", "-qm", "foreign")
	foreign := gitRun(t, elsewhere, "rev-parse", "HEAD")
	// In both fixtures: main names the foreign commit (no objects for it).
	for _, name := range []string{"go", "py"} {
		root := filepath.Join(base, name)
		copyTree(t, tmpl, root)
		repo := filepath.Join(root, "p", "folders", "f.git")
		if err := os.WriteFile(filepath.Join(repo, "refs", "heads", "main"), []byte(foreign+"\n"), 0600); err != nil {
			t.Fatal(err)
		}
	}
	gr, _ := shadowFixtureRecord(t, filepath.Join(base, "go"))
	pr, _ := shadowFixtureRecord(t, filepath.Join(base, "py"))
	goRep := shadowGoRun(t, gr, fuse)
	pyRep := shadowPythonRun(t, pr, fuse)
	t.Logf("Go report: %v", goRep)
	compareShadowReports(t, goRep, pyRep)
	why, _ := goRep["waiting"].(string)
	if why == "" || !strings.Contains(why, foreign) {
		t.Fatalf("Go waiting=%v, want the missing %s named", goRep["waiting"], foreign)
	}
	if _, err := os.Stat(gr.shadowRepo()); err == nil {
		if commit, e := gitOutput(gr.shadowRepo(), "rev-parse", "--verify", "-q", shadowRefPrefix+"f"); e == nil && commit != "" {
			t.Errorf("a waiting shadow wrote the ref %s", commit)
		}
	}
}

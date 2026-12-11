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

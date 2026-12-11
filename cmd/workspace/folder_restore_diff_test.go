package main

// Differential harness for `folder_rechain.py --mode restore`, which a Go port
// (rechainRunner, "restore") must reproduce byte for byte: for each seeded
// fixture it runs the Python script the folder job runs and records what the
// script answered (exit code, stderr's last line with the harness's paths made
// relative, the JSON report without its object ids and duration) and what it
// left on disk (the upper's tree, whether a plan was written). Each fixture's
// want is the measured outcome: the test fails when the script's behaviour
// moves, and the same recorder then serves a Go port, which runs instead of the
// script here and is compared against the same outcome.
//
// The script mounts with the fork's fuse-overlayfs: testFuseOverlayfs finds it
// (FOLDER_TEST_FUSE names it; set empty, it is the marker that the host has
// none and the test skips; unset, a host without one fails the test, so the
// harness cannot pass by skipping).

import (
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

	"golang.org/x/sys/unix"
)

type restoreOutcome struct {
	Exit   int            `json:"exit"`
	Stderr string         `json:"stderr,omitempty"`
	Report map[string]any `json:"report,omitempty"`
	Upper  []string       `json:"upper"`
	Plan   bool           `json:"plan"`
}

// restoreFixture: a folder's inputs as the restore job receives them, plus
// the outcome the test expects (want).
type restoreFixture struct {
	// The canonical repository's commits: BASE (the new base, also the
	// shadow's base) and LOWER (the lower snapshot's, "" = BASE), then the
	// upper's entries and the shadow's state.
	base, lower    map[string][2]string // path -> {mode, content}; 120000: content is the link target
	upper          []upperEntry
	shadow         shadowSeed
	breakShadowRef string // overwrite the shadow ref with this ("" = the record's commit)
	noShadowRepo   bool   // the folder has no shadow repository at all
	rerun          bool   // run the script twice (the second run resumes the plan)
	modesNil       bool   // the record names no "modes" (a record not written by take_shadow)
	want           restoreOutcome
}

// upperEntry is one entry the fixture writes into the raw upper before the run.
type upperEntry struct {
	path   string
	mode   string // 100644, 100755, 120000 (a link to target)
	target string
	dir    bool
}

// shadowSeed: what take_shadow would have recorded for this folder.
type shadowSeed struct {
	// The working tree W the shadow commit's tree is, and the index's tree I.
	w, index map[string][2]string
	// The exact permission bits a tree cannot hold, path -> "0600".
	modes map[string]string
	head  string // "" = base
	taken string
}

// testFuseOverlayfs: the fork's fuse-overlayfs a differential test mounts with.
// FOLDER_TEST_FUSE names it; FOLDER_TEST_FUSE="" (set, empty) is the explicit
// marker that the host has none, and the test skips. Unset, the binary is
// looked for in the places this estate builds it, and a host with none fails
// the test: a differential harness that skips whenever it cannot find its
// oracle's mount passes without proving anything (measured: it skipped on
// every run of `go test ./cmd/workspace` before this).
func testFuseOverlayfs(t *testing.T) string {
	t.Helper()
	if fov, explicit := os.LookupEnv("FOLDER_TEST_FUSE"); explicit {
		if fov == "" {
			t.Skip("FOLDER_TEST_FUSE is set empty: this host has no fuse-overlayfs")
		}
		if _, err := os.Stat(fov); err != nil {
			t.Fatalf("FOLDER_TEST_FUSE=%s: %v", fov, err)
		}
		return fov
	}
	home, _ := os.UserHomeDir()
	candidates := []string{
		filepath.Join(home, "scratch", "overlayfs-pipeline", "fuse-build", "fuse-overlayfs"),
		"/usr/local/bin/fuse-overlayfs", "/usr/bin/fuse-overlayfs",
	}
	for _, p := range candidates {
		if resolved, err := filepath.EvalSymlinks(p); err == nil {
			return resolved
		}
	}
	if p, err := exec.LookPath("fuse-overlayfs"); err == nil {
		return p
	}
	t.Fatalf("no fuse-overlayfs found for the differential test (it mounts with the fork): tried %v; "+
		"set FOLDER_TEST_FUSE to the binary, or FOLDER_TEST_FUSE= to declare that this host has none", candidates)
	return ""
}

func TestFolderRestoreDifferential(t *testing.T) {
	fov := testFuseOverlayfs(t)
	script, err := filepath.Abs("../../folder_rechain.py")
	if err != nil || !fileExists(script) {
		t.Fatalf("folder_rechain.py: %v", err)
	}
	for _, name := range sortedKeys(restoreFixtures()) {
		t.Run(name, func(t *testing.T) {
			got := runRestoreFixture(t, fov, script, restoreFixtures()[name])
			want := restoreFixtures()[name].want
			if want.Exit == 0 && got.Exit == 0 {
				// canonicalJSON drops the ids and the duration; every other
				// field compares exactly.
				if g, w := canonicalJSON(got.Report), canonicalJSON(want.Report); g != w {
					t.Errorf("report differs:\n got %s\nwant %s", g, w)
				}
				if strings.Join(got.Upper, "\n") != strings.Join(want.Upper, "\n") {
					t.Errorf("upper differs:\n got %q\nwant %q", got.Upper, want.Upper)
				}
				if got.Plan != want.Plan {
					t.Errorf("plan written = %v, want %v", got.Plan, want.Plan)
				}
			}
			if got.Exit != want.Exit || got.Stderr != want.Stderr {
				t.Errorf("exit/stderr: got %d %q, want %d %q", got.Exit, got.Stderr, want.Exit, want.Stderr)
			}
		})
	}
}

func sortedKeys(m map[string]restoreFixture) []string {
	out := make([]string, 0, len(m))
	for k := range m {
		out = append(out, k)
	}
	sort.Strings(out)
	return out
}

// canonicalJSON re-marshals with sorted keys, leaving out the fields whose
// value is an object id or a duration: no two runs (or two implementations)
// share them, and a report lacking one of them is what a port must not do.
func canonicalJSON(v map[string]any) string {
	ids := map[string]bool{"seconds": true, "base": true, "head_before": true, "head": true, "I": true, "I_tree": true,
		"W": true, "W_tree": true, "M_tree": true, "T_tree": true, "index_tree": true, "shadow": true}
	small := map[string]any{}
	for k, x := range v {
		if !ids[k] {
			small[k] = x
		}
	}
	b, _ := json.Marshal(small)
	return string(b)
}

// runRestoreFixture seeds the fixture in a fresh directory, runs the script
// the way runRechainScript does for a restore, and records the outcome.
func runRestoreFixture(t *testing.T, fov, script string, f restoreFixture) restoreOutcome {
	t.Helper()
	d := t.TempDir()
	git := func(gd string, args ...string) string { return restoreGit(t, gd, nil, args...) }
	canon := filepath.Join(d, "canon.git")
	git(canon, "init", "-q", "--bare")
	// A commit of FILES in CANON (its tree in an index of its own, so the
	// repository keeps HEAD for the base).
	commitOf := func(files map[string][2]string, msg string) string {
		return restoreGit(t, canon, nil, "commit-tree", mkTree(t, canon, files), "-m", msg)
	}
	base := commitOf(f.base, "base")
	lowerFiles := f.lower
	if len(lowerFiles) == 0 {
		lowerFiles = f.base
	}
	lowerCommit := base
	if f.lower != nil {
		lowerCommit = commitOf(lowerFiles, "lower")
	}
	// The lower as a checkout (a snapshot's tree extracted).
	lower := filepath.Join(d, "lower")
	if err := os.MkdirAll(lower, 0700); err != nil {
		t.Fatal(err)
	}
	tar := exec.Command("git", "--git-dir="+canon, "archive", lowerCommit)
	tarOut, err := tar.Output()
	if err != nil {
		t.Fatalf("archive: %v", err)
	}
	untar := exec.Command("tar", "-x", "-C", lower)
	untar.Stdin = strings.NewReader(string(tarOut))
	if out, err := untar.CombinedOutput(); err != nil {
		t.Fatalf("untar: %v %s", err, out)
	}
	// The upper the run starts from: the store's, emptied (folderRestoreJob
	// creates the three directories, then the script adopts the old upper).
	upper := filepath.Join(d, "upper")
	if err := os.MkdirAll(upper, 0700); err != nil {
		t.Fatal(err)
	}
	for _, e := range f.upper {
		p := filepath.Join(upper, e.path)
		if e.dir {
			if err := os.MkdirAll(p, 0700); err != nil {
				t.Fatal(err)
			}
			continue
		}
		if err := os.MkdirAll(filepath.Dir(p), 0700); err != nil {
			t.Fatal(err)
		}
		if e.mode == "120000" {
			if err := os.Symlink(e.target, p); err != nil {
				t.Fatal(err)
			}
			continue
		}
		perm := os.FileMode(0644)
		if e.mode == "100755" {
			perm = 0755
		}
		if err := os.WriteFile(p, []byte(e.target), perm); err != nil {
			t.Fatal(err)
		}
	}
	// The shadow repository: the record's commit under the shadow ref.
	shadow := filepath.Join(d, "shadow.git")
	if !f.noShadowRepo {
		git(shadow, "init", "-q", "--bare")
		os.MkdirAll(filepath.Join(shadow, "objects", "info"), 0700)
		if err := os.WriteFile(filepath.Join(shadow, "objects", "info", "alternates"), []byte(filepath.Join(canon, "objects")+"\n"), 0600); err != nil {
			t.Fatal(err)
		}
	}
	head := f.shadow.head
	if head == "" {
		head = base
	}
	// The record's trees, as take_shadow writes them: the index's (here HEAD's)
	// and the working tree's; the commit's parents are HEAD and a commit of
	// the index's tree, and its message holds the record.
	if !f.noShadowRepo {
		itree := git(canon, "rev-parse", base+"^{tree}")
		ic := restoreGit(t, shadow, nil, "commit-tree", itree, "-p", head, "-m", "folder shadow: index")
		wtree := mkTree(t, shadow, f.shadow.w)
		rec := map[string]any{"folder": "f", "base": base, "head": head, "index_tree": itree,
			"refs": map[string]string{}, "modes": f.shadow.modes, "taken": f.shadow.taken}
		if f.modesNil {
			delete(rec, "modes")
		}
		body, _ := json.Marshal(rec)
		commit := restoreGit(t, shadow, nil, "commit-tree", wtree, "-p", head, "-p", ic, "-m", "folder shadow: f\n\n"+string(body))
		if f.breakShadowRef == "absent" {
			// No shadow ref at all: the folder lost its store before a shadow
			// was ever taken.
			_ = commit
		} else {
			ref := f.breakShadowRef
			if ref == "" {
				ref = commit
			}
			restoreGit(t, shadow, nil, "update-ref", "refs/overlayfs-pipeline/shadow/f", ref)
		}
	}
	repo := filepath.Join(d, "f.git")
	git(repo, "init", "-q", "--bare")
	hooks := filepath.Join(d, "hooks")
	os.MkdirAll(hooks, 0700)
	work := filepath.Join(d, "work")
	os.MkdirAll(work, 0700)
	plan := filepath.Join(d, "plan")
	scriptArgs := []string{"--mode", "restore",
		"--upper", upper, "--work", work, "--old-lowers", lower, "--new-lowers", lower,
		"--store", filepath.Join(canon, "objects"), "--new-base", base,
		"--scratch", filepath.Join(d, "scratch"), "--plan", plan, "--fov", fov,
		"--git-dir", repo, "--hooks-dir", hooks,
		"--shadow-repo", shadow, "--shadow-ref", "refs/overlayfs-pipeline/shadow/f",
		"--old-base", base, "--extra-objects", filepath.Join(shadow, "objects")}
	run := func() (int, string, string) {
		cmd := exec.Command("/usr/bin/python3", append([]string{script}, scriptArgs...)...)
		cmd.Env = gitEnv()
		var stdout, stderr strings.Builder
		cmd.Stdout, cmd.Stderr = &stdout, &stderr
		err := cmd.Run()
		var exit *exec.ExitError
		switch {
		case err == nil:
			return 0, stdout.String(), stderr.String()
		case errors.As(err, &exit):
			return exit.ExitCode(), stdout.String(), stderr.String()
		}
		t.Fatalf("run folder_rechain.py: %v", err)
		return -1, "", ""
	}
	if f.rerun {
		// The first run's exit is not what this fixture measures: the second
		// run reads the plan the first wrote.
		if code, _, errText := run(); code != 0 {
			t.Fatalf("first run: exit %d: %s", code, errText)
		}
	}
	var out restoreOutcome
	var stdout, stderr string
	out.Exit, stdout, stderr = run()
	// The last stderr line: a traceback's frames name this harness's paths
	// and line numbers, and only its exception is the behaviour.
	errText := strings.TrimSpace(stderr)
	if i := strings.LastIndex(errText, "\n"); i >= 0 {
		errText = errText[i+1:]
	}
	out.Stderr = strings.ReplaceAll(errText, d, "<d>")
	if out.Exit == 0 {
		if uerr := json.Unmarshal([]byte(stdout), &out.Report); uerr != nil {
			t.Fatalf("report: %v %s", uerr, stdout)
		}
	}
	out.Upper, err = upperSnapshot(upper)
	if err != nil {
		t.Fatal(err)
	}
	_, planErr := os.Stat(filepath.Join(plan, "plan.json"))
	out.Plan = planErr == nil
	return out
}

// mkTree writes FILES as a tree in the repository GITDIR (an index of its
// own, GITDIR's objects and its alternates) and returns its id: the shadow's
// record names trees, as take_shadow writes them.
func mkTree(t *testing.T, gitdir string, files map[string][2]string) string {
	t.Helper()
	env := append(gitEnv(), "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_SYSTEM=/dev/null")
	idx := filepath.Join(t.TempDir(), "idx")
	keys := make([]string, 0, len(files))
	for k := range files {
		keys = append(keys, k)
	}
	sort.Strings(keys)
	for _, p := range keys {
		cmd := exec.Command("git", "--git-dir="+gitdir, "hash-object", "-w", "--stdin")
		cmd.Stdin = strings.NewReader(files[p][1])
		cmd.Env = env
		blob, err := cmd.Output()
		if err != nil {
			t.Fatalf("hash-object %s: %v", p, err)
		}
		cmd = exec.Command("git", "--git-dir="+gitdir, "update-index", "--add",
			"--cacheinfo", files[p][0], strings.TrimSpace(string(blob)), p)
		cmd.Env = append(env, "GIT_INDEX_FILE="+idx)
		if out, err := cmd.CombinedOutput(); err != nil {
			t.Fatalf("update-index %s: %v %s", p, err, out)
		}
	}
	cmd := exec.Command("git", "--git-dir="+gitdir, "write-tree")
	cmd.Env = append(env, "GIT_INDEX_FILE="+idx)
	tree, err := cmd.Output()
	if err != nil {
		t.Fatalf("write-tree: %v", err)
	}
	return strings.TrimSpace(string(tree))
}

// gitEnv: the test process's environment without its GIT_* variables. These
// tests set GIT_OBJECT_DIRECTORY, GIT_DIR and GIT_ALTERNATE_OBJECT_DIRECTORIES
// for their own git runs; a fixture that inherited them would write its trees
// into someone else's object store, and the script (which builds its own
// environment from dict(os.environ, ...)) would read them from there.
func gitEnv() []string {
	var out []string
	for _, kv := range os.Environ() {
		if k, _, _ := strings.Cut(kv, "="); !strings.HasPrefix(strings.ToUpper(k), "GIT_") {
			out = append(out, kv)
		}
	}
	return out
}

// restoreGit runs git with the engine's identity on GITDIR, reading
// OBJECTSDIRS (objects directories) as alternates when given.
func restoreGit(t *testing.T, gitdir string, objectsDirs []string, args ...string) string {
	t.Helper()
	cmd := exec.Command("git", append([]string{"--git-dir=" + gitdir}, args...)...)
	cmd.Env = append(gitEnv(), "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_SYSTEM=/dev/null",
		"GIT_AUTHOR_NAME=a", "GIT_AUTHOR_EMAIL=a@b", "GIT_COMMITTER_NAME=a", "GIT_COMMITTER_EMAIL=a@b")
	var errs strings.Builder
	cmd.Stderr = &errs
	if len(objectsDirs) > 0 {
		cmd.Env = append(cmd.Env, "GIT_ALTERNATE_OBJECT_DIRECTORIES="+strings.Join(objectsDirs, ":"))
	}
	out, err := cmd.Output()
	if err != nil {
		t.Fatalf("git %v in %s: %v: %s", args, gitdir, err, strings.TrimSpace(errs.String()))
	}
	return strings.TrimSpace(string(out))
}

// upperSnapshot: every file, link and directory of UPPER, relative, sorted,
// as "path mode content" (a link: its target; a directory: "d").
func upperSnapshot(upper string) ([]string, error) {
	out := []string{}
	err := filepath.WalkDir(upper, func(p string, d fs.DirEntry, err error) error {
		if err != nil || p == upper {
			return err
		}
		rel, _ := filepath.Rel(upper, p)
		info, err := os.Lstat(p)
		if err != nil {
			return err
		}
		switch {
		case info.IsDir():
			out = append(out, rel+" d")
		case info.Mode()&os.ModeSymlink != 0:
			target, _ := os.Readlink(p)
			out = append(out, rel+" l "+target)
		case info.Mode()&os.ModeCharDevice != 0:
			st := info.Sys().(*syscall.Stat_t)
			out = append(out, fmt.Sprintf("%s w %d:%d %v", rel, unix.Major(st.Rdev), unix.Minor(st.Rdev), info.Mode().Perm()))
		default:
			data, err := os.ReadFile(p)
			if err != nil {
				return err
			}
			out = append(out, rel+" "+info.Mode().Perm().String()+" "+string(data))
		}
		return nil
	})
	sort.Strings(out)
	return out, err
}

// restoreFixtures: the seeded folders, each with the outcome measured against
// folder_rechain.py at 10cff7e (the commit the Go port must match).
func restoreFixtures() map[string]restoreFixture {
	b := map[string][2]string{"a.txt": {"100644", "A\n"}, "bin/r.sh": {"100755", "echo\n"}, "sub/s.txt": {"100644", "S\n"}, "node": {"120000", "a.txt"}}
	// The agent's working tree: a.txt edited, s.txt edited, u.txt untracked.
	both := map[string][2]string{"a.txt": {"100644", "A2\n"}, "bin/r.sh": {"100755", "echo\n"}, "sub/s.txt": {"100644", "S2\n"}, "node": {"120000", "a.txt"}, "u.txt": {"100644", "U\n"}}
	return map[string]restoreFixture{
		// The working tree's shadow restored over an empty upper: its files
		// written, HEAD the shadow's, the odd permission bit applied.
		"edited-index-odd-mode": {
			base: b,
			shadow: shadowSeed{w: both, index: b, modes: map[string]string{"a.txt": "0600"},
				taken: "2026-01-01T00:00:00Z"},
			want: restoreOutcome{Exit: 0, Plan: true,
				Report: restoreReport(map[string]any{"a.txt": "0600"}, []string{"a.txt", "sub/s.txt", "u.txt"}, []string{"a.txt", "sub/s.txt", "u.txt"}),
				Upper:  []string{"a.txt -rw------- A2\n", "sub d", "sub/s.txt -rw-r--r-- S2\n", "u.txt -rw-r--r-- U\n"}},
		},
		// The shadow's working tree equal to the base: nothing written or
		// touched, the plan still made (and the state recorded).
		"clean-working-tree": {
			base:   b,
			shadow: shadowSeed{w: b, index: b, modes: map[string]string{}, taken: "2026-01-01T00:00:00Z"},
			want: restoreOutcome{Exit: 0, Plan: true,
				Report: restoreReport(map[string]any{}, []string{}, []string{}), Upper: []string{}},
		},
		"no-shadow-repository": {
			base: b, noShadowRepo: true,
			shadow: shadowSeed{w: b, index: b, taken: "2026-01-01T00:00:00Z"},
			want:   restoreOutcome{Exit: 3, Stderr: "folder_rechain: no shadow repository <d>/shadow.git"},
		},
		// A path the base has and the shadow's tree lacks: deleted, a 0/0
		// whiteout written for it (the lower still has the file), and listed
		// in deleted. A path equal to the lower's (sub/s.txt) is untouched.
		"deleted-from-shadow": {
			base:  b,
			upper: []upperEntry{{path: "keep", mode: "100644", target: "K"}},
			shadow: shadowSeed{w: map[string][2]string{"bin/r.sh": {"100755", "echo\n"}, "sub/s.txt": {"100644", "S\n"}, "node": {"120000", "a.txt"}},
				index: b, modes: map[string]string{}, taken: "2026-01-01T00:00:00Z"},
			want: restoreOutcome{Exit: 0, Plan: true,
				Report: func() map[string]any {
					r := restoreReport(map[string]any{}, []string{}, []string{"keep"})
					r["deleted"] = []string{"a.txt"}
					return r
				}(),
				Upper: []string{"a.txt w 0:0 -rw-------", "keep -rw------- K"}},
		},
		// A second run reads the plan the first wrote and resumes it: every
		// step of the report repeats, resumed = true.
		"resumed-plan": {
			base: b, rerun: true,
			shadow: shadowSeed{w: both, index: b, modes: map[string]string{"a.txt": "0600"}, taken: "2026-01-01T00:00:00Z"},
			want: restoreOutcome{Exit: 0, Plan: true,
				Report: func() map[string]any {
					r := restoreReport(map[string]any{"a.txt": "0600"}, []string{"a.txt", "sub/s.txt", "u.txt"}, []string{"a.txt", "sub/s.txt", "u.txt"})
					r["resumed"] = true
					return r
				}(),
				Upper: []string{"a.txt -rw------- A2\n", "sub d", "sub/s.txt -rw-r--r-- S2\n", "u.txt -rw-r--r-- U\n"}},
		},
		// The folder lost its store before a shadow was taken: no shadow ref,
		// read_shadow's reason, exit 3, no plan (nothing to resume, and
		// folderRestoreJob creates the upper's directories before the run).
		// A record without "modes" (not one take_shadow wrote) passes
		// read_shadow and dies in apply after the plan exists.
		"record-without-modes": {
			base: b, modesNil: true,
			shadow: shadowSeed{w: b, index: b, taken: "2026-01-01T00:00:00Z"},
			want:   restoreOutcome{Exit: 1, Stderr: "KeyError: 'modes'"},
		},
		"shadow-ref-missing": {
			base: b, breakShadowRef: "absent",
			shadow: shadowSeed{w: b, index: b, taken: "2026-01-01T00:00:00Z"},
			want: restoreOutcome{Exit: 3,
				Stderr: "folder_rechain: no shadow ref refs/overlayfs-pipeline/shadow/f in <d>/shadow.git"},
		},
		// A symlink in the upper on the way to a path the plan writes: refused
		// before anything is written, no plan.
		"upper-symlink-on-the-way": {
			base:  b,
			upper: []upperEntry{{path: "sub", mode: "120000", target: "../outside"}},
			shadow: shadowSeed{w: map[string][2]string{"a.txt": {"100644", "A\n"}, "bin/r.sh": {"100755", "echo\n"},
				"sub/x.txt": {"100644", "X\n"}, "node": {"120000", "a.txt"}}, index: b, taken: "2026-01-01T00:00:00Z"},
			want: restoreOutcome{Exit: 2, Upper: []string{"sub l ../outside"},
				Stderr: "folder_rechain: refused <d>/upper/sub: a symlink; a service-side write never follows a link the client placed (ruling F1)"},
		},
	}
}

// restoreReport: the report of a restore that succeeded, from the values the
// fixture fixes (modes) and what it wrote and touched; the object ids and the
// duration are the fields canonicalJSON drops.
func restoreReport(modes map[string]any, written, touched []string) map[string]any {
	return map[string]any{
		"mode": "restore", "head_conflicts": []any{}, "conflicts": []any{}, "gitlinks": []any{},
		"resumed": false, "written": written, "deleted": []any{}, "skipped_gitlinks": []any{},
		"deleted_build_outputs": []any{}, "deleted_build_bytes": 0,
		"dropped_same_as_new_lower": []any{}, "touched": touched, "modes": modes,
		"shadow_taken": "2026-01-01T00:00:00Z",
	}
}

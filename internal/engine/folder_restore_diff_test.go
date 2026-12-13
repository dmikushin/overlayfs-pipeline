package engine

// The restore harness: the Go port (runRestoreGo, folder_restore_go.go) against
// the outcomes the deleted Python script gave on eight seeded fixtures
// before it was deleted (C3's record, swarm/C3-restore.md): exit code, stderr's
// last line with the harness's paths made relative, the JSON report without its
// object ids and duration, the upper's tree and whether a plan was written. Those
// outcomes are the fixtures' want, checked in with this file.
//
// One divergence from the Python is stated per fixture (goDiverges):
// record-without-modes. The Python died in apply with KeyError after writing the
// plan; the port refuses the record before planning (exit 3), which is what
// C3-restore.md asked for.
//
// The job mounts with the fork's fuse-overlayfs: testFuseOverlayfs names the
// binary built from the submodule commit, or the path in FOLDER_TEST_FUSE.
// Nothing else is accepted.

import (
	"encoding/json"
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
	oldBase        string // the store-loss record's old_base ("" = the new base)
	// advance: files of a commit published ON TOP of base, which becomes the
	// restore's new base. The folder's state and its shadow stay at base, and
	// the store-loss record's old_base is base, so OldBase != Base.
	advance map[string][2]string
	// agent: files of a commit the agent made on top of base, which becomes the
	// shadow's HEAD (the record's head).
	agent map[string][2]string
	// recordBase: the shadow record's "base" ("" = base). With advance set and
	// recordBase = the advance, the record names the NEW base while the
	// store-loss record's old_base names the folder's old one -- the two values
	// the restore takes apart (folder_rechain.py's --new-base and --old-base).
	recordBase string
	want       restoreOutcome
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

// testFuseOverlayfs is the fork binary a differential test mounts with.
// FOLDER_TEST_FUSE, when set to a path, names it. Otherwise the only
// accepted file is fuse-build/fuse-overlayfs-<12 hex of third_party/fuse-overlayfs>.
// The unversioned fuse-build/fuse-overlayfs link, /usr/bin/fuse-overlayfs and
// LookPath are not candidates: that link followed the last host build
// (c0b20fd020a1, not the submodule), TestTrashClassifierClasses failed on it,
// and the daemons it left behind were that binary (measured 2026-12-13, 48
// mounts). A missing pin fails the test; it does not skip and it does not
// substitute another binary.
func testFuseOverlayfs(t *testing.T) string {
	t.Helper()
	if fov, explicit := os.LookupEnv("FOLDER_TEST_FUSE"); explicit {
		if fov == "" {
			t.Fatalf("FOLDER_TEST_FUSE is set empty: an empty value is not a fuse binary and is not a skip; unset it to use the pinned fork, or set it to that binary")
		}
		if st, err := os.Lstat(fov); err != nil || st.Mode()&os.ModeSymlink != 0 || !st.Mode().IsRegular() {
			t.Fatalf("FOLDER_TEST_FUSE=%s: want a regular file, not a link to another build (%v)", fov, err)
		}
		return fov
	}
	home, err := os.UserHomeDir()
	if err != nil {
		t.Fatalf("testFuseOverlayfs: home directory: %v; the pinned fuse binary cannot be named", err)
	}
	out, err := exec.Command("git", "-C", "../..", "ls-tree", "HEAD", "third_party/fuse-overlayfs").CombinedOutput()
	if err != nil {
		t.Fatalf("testFuseOverlayfs: git ls-tree HEAD third_party/fuse-overlayfs: %v: %s", err, strings.TrimSpace(string(out)))
	}
	f := strings.Fields(string(out))
	if len(f) < 3 || len(f[2]) < 12 {
		t.Fatalf("testFuseOverlayfs: git ls-tree HEAD third_party/fuse-overlayfs printed %q, which does not name a commit", strings.TrimSpace(string(out)))
	}
	commit := f[2]
	pin := filepath.Join(home, "scratch", "overlayfs-pipeline", "fuse-build", "fuse-overlayfs-"+commit[:12])
	st, err := os.Lstat(pin)
	if err != nil || st.Mode()&os.ModeSymlink != 0 || !st.Mode().IsRegular() {
		t.Fatalf("testFuseOverlayfs: pinned fuse binary %s is absent or not a regular file (%v); build commit %s (third_party/fuse-overlayfs) and install that binary at that path. No other fuse-overlayfs is accepted", pin, err, commit)
	}
	return pin
}

// goDiverges: the fixtures whose Go outcome is expected to differ from the
// Python's, and why. record-without-modes: the Python dies in apply with
// KeyError after writing the plan; the port refuses the record before
// planning, which C3-restore.md asked for ("a Go port should treat a record
// without a modes map as unreadable (exit 3) rather than reproduce a crash").
var goDiverges = map[string]string{
	"record-without-modes": "the port refuses a record without modes (exit 3, no plan); the Python crashes in apply (exit 1, plan written)",
}

func TestFolderRestoreDifferential(t *testing.T) {
	fov := testFuseOverlayfs(t)
	for _, name := range sortedKeys(restoreFixtures()) {
		t.Run(name, func(t *testing.T) {
			f := restoreFixtures()[name]
			goOut := runRestoreGoFixture(t, fov, f)
			// The recorded outcome, measured from the Python script while it was
			// the only implementation (testdata does not hold it: the fixtures
			// carry it as want).
			if why, diverges := goDiverges[name]; diverges {
				if goOut.Exit != 3 || goOut.Plan || !strings.HasPrefix(goOut.Stderr, "folder_rechain: ") {
					t.Errorf("the port must refuse the record (exit 3, a reason, no plan): exit=%d plan=%v stderr=%q", goOut.Exit, goOut.Plan, goOut.Stderr)
				}
				t.Logf("expected divergence: %s", why)
				return
			}
			// The Go port against the measured outcome.
			compareOutcome(t, "go", goOut, f.want)
		})
	}
}

// compareOutcome reports every way GOT differs from WANT.
func compareOutcome(t *testing.T, who string, got, want restoreOutcome) {
	t.Helper()
	if got.Exit != want.Exit || got.Stderr != want.Stderr {
		t.Errorf("%s: exit/stderr: got %d %q, want %d %q", who, got.Exit, got.Stderr, want.Exit, want.Stderr)
		return
	}
	if want.Exit != 0 {
		return
	}
	// canonicalJSON drops the ids and the duration; every other field
	// compares exactly.
	// M_tree has its own check below (only where the fixture names one), so it
	// is left out of the field-by-field comparison.
	stripM := func(m map[string]any) map[string]any {
		out := map[string]any{}
		for k, v := range m {
			if k != "M_tree" {
				out[k] = v
			}
		}
		return out
	}
	if g, w := canonicalJSON(stripM(got.Report)), canonicalJSON(stripM(want.Report)); g != w {
		t.Errorf("%s: report differs:\n got %s\nwant %s", who, g, w)
	}
	// M_tree: the merge's result tree, compared only where the fixture names
	// the expected one (it is run-specific whenever the merge conflicts, and
	// every fixture would otherwise need a recorded id). It is the field that
	// shows WHICH BASE a merge ran from.
	if wantM, ok := want.Report["M_tree"]; ok {
		if got.Report["M_tree"] != wantM {
			t.Errorf("%s: M_tree: got %v, want %v (the merge ran from the wrong base)", who, got.Report["M_tree"], wantM)
		}
	}
	if strings.Join(got.Upper, "\n") != strings.Join(want.Upper, "\n") {
		t.Errorf("%s: upper differs:\n got %q\nwant %q", who, got.Upper, want.Upper)
	}
	if got.Plan != want.Plan {
		t.Errorf("%s: plan written = %v, want %v", who, got.Plan, want.Plan)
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
		"W": true, "W_tree": true, "T_tree": true, "index_tree": true, "shadow": true}
	small := map[string]any{}
	for k, x := range v {
		if !ids[k] {
			small[k] = x
		}
	}
	b, _ := json.Marshal(small)
	return string(b)
}

// restoreSeed is a fixture's fresh state: the paths the Python argv and the
// Go record both name.
type restoreSeed struct {
	d, canon, lower, upper, shadow, repo, hooks, plan, base, oldBase string
	config                                                           *Config
	record                                                           *folderRecord
}

// seedRestoreFixture seeds the fixture in a fresh directory, the way
// folderRestoreJob leaves it before the job runs.
func seedRestoreFixture(t *testing.T, f restoreFixture) restoreSeed {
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
	// The published advance: the shadow is taken at base (below), the restore's
	// new base is the advance, and the store-loss record's old_base is base.
	newBase := base
	if f.advance != nil {
		files := map[string][2]string{}
		for k, v := range f.base {
			files[k] = v
		}
		for k, v := range f.advance {
			files[k] = v
		}
		newBase = restoreGit(t, canon, nil, "commit-tree", mkTree(t, canon, files), "-p", base, "-m", "published advance")
	}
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
		// The mode is the fixture's, not the process umask's: main.go sets a
		// umask for the service's own start, and the outcome must not depend
		// on who runs the test.
		if err := os.Chmod(p, perm); err != nil {
			t.Fatal(err)
		}
	}
	// The shadow repository: the record's commit under the shadow ref. It is
	// built where record.shadowRepo() reads it (the script gets the path as
	// --shadow-repo), so both implementations read one repository.
	shadow := filepath.Join(d, "p", "shadows", "f.git")
	if !f.noShadowRepo {
		if err := os.MkdirAll(filepath.Dir(shadow), 0700); err != nil {
			t.Fatal(err)
		}
		git(shadow, "init", "-q", "--bare")
		os.MkdirAll(filepath.Join(shadow, "objects", "info"), 0700)
		if err := os.WriteFile(filepath.Join(shadow, "objects", "info", "alternates"), []byte(filepath.Join(canon, "objects")+"\n"), 0600); err != nil {
			t.Fatal(err)
		}
	}
	head := f.shadow.head
	if f.agent != nil {
		files := map[string][2]string{}
		for k, v := range f.base {
			files[k] = v
		}
		for k, v := range f.agent {
			files[k] = v
		}
		head = restoreGit(t, canon, nil, "commit-tree", mkTree(t, canon, files), "-p", base, "-m", "agent")
	}
	if head == "" {
		head = base
	}
	// The record's trees, as take_shadow writes them: the index's (here HEAD's)
	// and the working tree's; the commit's parents are HEAD and a commit of
	// the index's tree, and its message holds the record.
	if !f.noShadowRepo {
		itree := git(canon, "rev-parse", base+"^{tree}")
		if f.agent != nil {
			itree = git(canon, "rev-parse", head+"^{tree}")
		}
		ic := restoreGit(t, shadow, nil, "commit-tree", itree, "-p", head, "-m", "folder shadow: index")
		wtree := mkTree(t, shadow, f.shadow.w)
		recBase := base
		if f.recordBase != "" {
			recBase = newBase
		}
		rec := map[string]any{"folder": "f", "base": recBase, "head": head, "index_tree": itree,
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
	repo := filepath.Join(d, "p", "folders", "f.git")
	if err := os.MkdirAll(filepath.Dir(repo), 0700); err != nil {
		t.Fatal(err)
	}
	git(repo, "init", "-q", "--bare")
	hooks := filepath.Join(d, "hooks")
	os.MkdirAll(hooks, 0700)
	work := filepath.Join(d, "work")
	os.MkdirAll(work, 0700)
	plan := filepath.Join(d, "plan")
	// The record derives shadowRepo and gitView from Repo (folder_shadow.go,
	// folder_gitview.go), and the upper is <store>/upper as in production, so
	// that the script (given these paths) and the port (which derives them)
	// run on one layout.
	record := &folderRecord{ID: "f", Project: "p", Store: filepath.Join(d, "store"), BuildDirs: []string{}, Lowers: []string{lower}, Git: &folderGit{Repo: repo, EmptyHooks: hooks, Canonical: canon}}
	// The fixture built the repository at its production path and the upper
	// at <d>/upper; the record's upper is <store>/upper, with the work and
	// trash directories folderRestoreJob creates.
	if err := os.MkdirAll(record.Store, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.Rename(upper, record.upper()); err != nil {
		t.Fatal(err)
	}
	for _, dir := range []string{record.work(), record.trash()} {
		if err := os.Mkdir(dir, 0700); err != nil {
			t.Fatal(err)
		}
	}
	ob := f.oldBase
	if ob == "" {
		ob = base
	}
	return restoreSeed{d: d, canon: canon, lower: lower, upper: record.upper(), shadow: shadow, repo: record.Git.Repo,
		hooks: hooks, plan: plan, base: newBase, oldBase: ob, record: record}
}

func runRestoreGoFixture(t *testing.T, fov string, f restoreFixture) restoreOutcome {
	t.Helper()
	seed := seedRestoreFixture(t, f)
	seed.record.Pending = &folderPending{Op: "restore", Base: seed.base, OldBase: seed.oldBase}
	run := func() (int, string, string) {
		var stdout, stderr strings.Builder
		if err := runRestoreGoWith(seed.record, fov, seed.record.Pending.OldBase, &stdout, &stderr); err != nil {
			return exitCode(err), stdout.String(), stderr.String()
		}
		return 0, stdout.String(), stderr.String()
	}
	if f.rerun {
		if code, _, errText := run(); code != 0 {
			t.Fatalf("first run: exit %d: %s", code, errText)
		}
	}
	code, stdout, stderr := run()
	return recordOutcome(t, seed, code, stdout, stderr, seed.record.planDir())
}

// recordOutcome turns one run's (exit, stdout, stderr) into the compared
// outcome: the last stderr line with the fixture's directory made relative,
// the report, the upper's tree and whether a plan exists.
func recordOutcome(t *testing.T, seed restoreSeed, code int, stdout, stderr string, plan string) restoreOutcome {
	t.Helper()
	out := restoreOutcome{Exit: code}
	errText := strings.TrimSpace(stderr)
	if i := strings.LastIndex(errText, "\n"); i >= 0 {
		errText = errText[i+1:]
	}
	out.Stderr = strings.ReplaceAll(errText, seed.d, "<d>")
	if out.Exit == 0 {
		if uerr := json.Unmarshal([]byte(stdout), &out.Report); uerr != nil {
			t.Fatalf("report: %v %s", uerr, stdout)
		}
	}
	var err error
	out.Upper, err = upperSnapshot(seed.upper)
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
// the deleted Python script (the wants are the record).
func restoreFixtures() map[string]restoreFixture {
	b := map[string][2]string{"a.txt": {"100644", "A\n"}, "bin/r.sh": {"100755", "echo\n"}, "sub/s.txt": {"100644", "S\n"}, "node": {"120000", "a.txt"}}
	// The agent's working tree: a.txt edited, s.txt edited, u.txt untracked.
	both := map[string][2]string{"a.txt": {"100644", "A2\n"}, "bin/r.sh": {"100755", "echo\n"}, "sub/s.txt": {"100644", "S2\n"}, "node": {"120000", "a.txt"}, "u.txt": {"100644", "U\n"}}
	return map[string]restoreFixture{
		// The working tree's shadow restored over an empty upper: its files
		// written, HEAD the shadow's, the odd permission bit applied.
		// mE: the published line moved past the folder's old base; the agent
		// committed n.txt and the advance added p.txt. Merging the agent's HEAD
		// with the advance FROM the folder's own base keeps BOTH (and is
		// conflict-free, so M is deterministic); merging from the advance
		// itself keeps only p.txt and drops the agent's commit. M_tree is
		// compared, so the wrong base shows even though the upper can agree
		// (measured with git merge-tree: the two bases give two trees here).
		"old-base-below-published": {
			base:    b,
			advance: map[string][2]string{"p.txt": {"100644", "P\n"}},
			agent:   map[string][2]string{"n.txt": {"100644", "N-agent\n"}},
			// The record names the NEW base, the store-loss record the old one:
			// the two inputs the restore must keep apart.
			recordBase: "advance",
			shadow: shadowSeed{w: map[string][2]string{"a.txt": {"100644", "A\n"}, "bin/r.sh": {"100755", "echo\n"},
				"sub/s.txt": {"100644", "S\n"}, "node": {"120000", "a.txt"}, "n.txt": {"100644", "N-agent\n"}},
				index: b, modes: map[string]string{}, taken: "2026-01-01T00:00:00Z"},
			want: restoreOutcome{Exit: 0, Plan: true,
				Report: func() map[string]any {
					r := restoreReport(map[string]any{}, []string{"n.txt"}, []string{"n.txt"})
					// The merge of HEAD with the advance FROM the folder's own
					// base: both n.txt (the agent's) and p.txt survive. From
					// the advance M would hold p.txt alone -- a different tree.
					r["M_tree"] = "fbc660d36c3395c9a3fbf01e638ecd69476a4e29"
					return r
				}(),
				Upper: []string{"n.txt -rw-r--r-- N-agent\n"}},
		},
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
			want:   restoreOutcome{Exit: 3, Stderr: "folder_rechain: no shadow repository <d>/p/shadows/f.git"},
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
				Upper: []string{"a.txt w 0:0 -rw-------", "keep -rw-r--r-- K"}},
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
		// A record without "modes" (not one take_shadow wrote) passes the
		// Python's read_shadow and dies in apply after the plan exists; the
		// port refuses it (goDiverges).
		"record-without-modes": {
			base: b, modesNil: true,
			shadow: shadowSeed{w: b, index: b, taken: "2026-01-01T00:00:00Z"},
			want:   restoreOutcome{Exit: 1, Stderr: "KeyError: 'modes'"},
		},
		"shadow-ref-missing": {
			base: b, breakShadowRef: "absent",
			shadow: shadowSeed{w: b, index: b, taken: "2026-01-01T00:00:00Z"},
			want: restoreOutcome{Exit: 3,
				Stderr: "folder_rechain: no shadow ref refs/overlayfs-pipeline/shadow/f in <d>/p/shadows/f.git"},
		},
		// A symlink in the upper on the way to a path the plan writes: refused
		// before anything is written, no plan.
		"upper-symlink-on-the-way": {
			base:  b,
			upper: []upperEntry{{path: "sub", mode: "120000", target: "../outside"}},
			shadow: shadowSeed{w: map[string][2]string{"a.txt": {"100644", "A\n"}, "bin/r.sh": {"100755", "echo\n"},
				"sub/x.txt": {"100644", "X\n"}, "node": {"120000", "a.txt"}}, index: b, modes: map[string]string{},
				taken: "2026-01-01T00:00:00Z"},
			want: restoreOutcome{Exit: 2, Upper: []string{"sub l ../outside"},
				Stderr: "folder_rechain: refused <d>/store/upper/sub: a symlink; a service-side write never follows a link the client placed (ruling F1)"},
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

package engine

// Go implementation of the deleted folder_rechain.py's rechain, materialize and shadow
// modes. restore intentionally remains in Python while its importer does.

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strings"
	"time"

	"golang.org/x/sys/unix"
)

type rechainEntry struct {
	Path    string `json:"path"`
	OldMode string `json:"old_mode"`
	Mode    string `json:"mode"`
	Blob    string `json:"blob"`
	Status  string `json:"status"`
}
type rechainPlan struct {
	Mode       string         `json:"mode"`
	HeadBefore string         `json:"head_before"`
	Base       string         `json:"base"`
	Head       string         `json:"head"`
	TTree      string         `json:"T_tree"`
	IndexTree  string         `json:"index_tree"`
	Entries    []rechainEntry `json:"entries"`
	Gitlinks   []string       `json:"gitlinks,omitempty"`
	Conflicts  []string       `json:"conflicts,omitempty"`
}

type rechainWaiting struct{ reason string }

func (e *rechainWaiting) Error() string { return e.reason }

type rechainRunner struct {
	r                *folderRecord
	fov, mode, store string
	old, next        []string
	base             string
}

func (x *rechainRunner) scratch() string { return x.r.scratch() }
func (x *rechainRunner) planDir() string { return x.r.planDir() }
func (x *rechainRunner) gitEnv(obj, work string) []string {
	alternates := append([]string{filepath.Join(x.r.gitView(), "objects"), x.store}, x.r.alternates()...)
	e := folderGitEnv(x.r.gitView(), alternates...)
	if obj != "" {
		e = append(e, "GIT_OBJECT_DIRECTORY="+obj)
	}
	if work != "" {
		e = append(e, "GIT_WORK_TREE="+work)
	}
	return e
}
func (x *rechainRunner) git(work, obj string, args ...string) ([]byte, error) {
	cmd := serviceGit(x.r, x.r.gitView(), args...)
	cmd.Env = x.gitEnv(obj, work)
	if work != "" {
		p := noSymFollow(work)
		cmd = sessionCommand(p[0], append(p[1:], append([]string{"git", "-c", "core.hooksPath=" + x.r.Git.EmptyHooks, "-c", "core.fsmonitor=false", "-c", "safe.directory=*", "-c", "protocol.allow=never"}, args...)...)...)
		cmd.Env = x.gitEnv(obj, work)
	}
	var errb bytes.Buffer
	cmd.Stderr = &errb
	out, err := cmd.Output()
	if err != nil {
		return nil, fmt.Errorf("folder %s: git %s: %w: %s", x.r.ID, strings.Join(args, " "), err, strings.TrimSpace(errb.String()))
	}
	return out, nil
}

// startFolderFuse brings the mount up and returns once it is mounted.
// The default daemonizes (the parent exits, the daemon is reparented), so the
// caller does not have the daemon PID. Tests replace this with a foreground
// start that records that PID and unmounts it before t.TempDir's cleanup:
// a single fusermount3 -u while a child still has the mount as cwd returns
// EBUSY, the error was discarded, and the daemon outlived the test (measured
// 2026-12-13: 48 mounts still up ~50 minutes later).
var startFolderFuse = startFolderFuseDaemon

func startFolderFuseDaemon(bin, opts, target string) error {
	cmd := sessionCommand(bin, "-o", opts, target)
	cmd.Env = scrubEnv(os.Environ())
	out, err := cmd.CombinedOutput()
	if err != nil {
		return fmt.Errorf("%w: %s", err, strings.TrimSpace(string(out)))
	}
	return nil
}

func (x *rechainRunner) mount(target, lower string, writable bool) error {
	opts := "lowerdir=" + lower
	if writable {
		opts += ",upperdir=" + x.r.upper() + ",workdir=" + x.r.work()
	}
	if err := startFolderFuse(x.fov, opts, target); err != nil {
		return fmt.Errorf("folder %s: mount %s: %w", x.r.ID, target, err)
	}
	return nil
}
func unmountQuietly(path string) { _ = sessionCommand("fusermount3", "-u", "-z", path).Run() }
func (x *rechainRunner) masked(lowers []string) (string, error) {
	m, err := overlayGitfileMask(x.r.upper(), x.r.gitView(), x.scratch(), x.r.BuildDirs)
	if err != nil {
		return "", err
	}
	all := append([]string{x.r.upper()}, lowers...)
	if m != "" {
		all = append([]string{m}, all...)
	}
	return strings.Join(all, ":"), nil
}
func gitLine(out []byte) string { return strings.TrimSpace(string(out)) }
func (x *rechainRunner) merge(obj, base, ours, theirs string) (string, []string, error) {
	cmd := serviceGit(x.r, x.r.gitView(), "merge-tree", "--write-tree", "--name-only", "--merge-base="+base, ours, theirs)
	cmd.Env = x.gitEnv(obj, "")
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	out, err := cmd.Output()
	if err != nil {
		if exit, ok := err.(*exec.ExitError); !ok || exit.ExitCode() != 1 {
			return "", nil, fmt.Errorf("folder %s: git merge-tree: %w: %s", x.r.ID, err, strings.TrimSpace(stderr.String()))
		}
	}
	lines := strings.Split(string(out), "\n")
	if len(lines) == 0 || lines[0] == "" {
		return "", nil, fmt.Errorf("folder %s: merge-tree printed no tree", x.r.ID)
	}
	var conflicts []string
	for _, line := range lines[1:] {
		if line == "" {
			break
		}
		conflicts = append(conflicts, line)
	}
	if err != nil && len(conflicts) == 0 {
		for _, line := range strings.Split(stderr.String(), "\n") {
			if _, path, found := strings.Cut(line, " in "); found && strings.HasPrefix(line, "CONFLICT ") {
				conflicts = append(conflicts, path)
			}
		}
		if len(conflicts) == 0 {
			listing, listErr := x.git("", obj, "ls-tree", "-r", "-z", lines[0])
			if listErr != nil {
				return "", nil, listErr
			}
			for _, entry := range bytes.Split(listing, []byte{0}) {
				if meta, path, found := bytes.Cut(entry, []byte{'\t'}); found && bytes.HasPrefix(meta, []byte("100")) {
					fields := bytes.Fields(meta)
					if len(fields) >= 3 {
						if blob, blobErr := x.git("", obj, "cat-file", "blob", string(fields[2])); blobErr == nil && bytes.Contains(blob, []byte("<<<<<<< ")) {
							conflicts = append(conflicts, string(path))
						}
					}
				}
			}
		}
		if len(conflicts) == 0 {
			return "", nil, fmt.Errorf("folder %s: merge-tree conflict output has no paths: stdout=%q stderr=%q", x.r.ID, string(out), stderr.String())
		}
	}
	slices.Sort(conflicts)
	return strings.TrimSpace(lines[0]), slices.Compact(conflicts), nil
}
func parseDiff(raw []byte) ([]rechainEntry, error) {
	p := bytes.Split(raw, []byte{0})
	var out []rechainEntry
	for i := 0; i+1 < len(p); i += 2 {
		if len(p[i]) == 0 {
			continue
		}
		f := strings.Fields(strings.TrimPrefix(string(p[i]), ":"))
		if len(f) != 5 {
			return nil, fmt.Errorf("diff-tree record %q", p[i])
		}
		out = append(out, rechainEntry{Path: string(p[i+1]), OldMode: f[0], Mode: f[1], Blob: f[3], Status: f[4]})
	}
	return out, nil
}
func (x *rechainRunner) indexTrees(work, obj string) (string, string, error) {
	idx := filepath.Join(x.scratch(), "index")
	if b, e := os.ReadFile(filepath.Join(x.r.gitView(), "index")); e == nil {
		if e = os.WriteFile(idx, b, 0600); e != nil {
			return "", "", e
		}
	}
	env := x.gitEnv(obj, work)
	env = append(env, "GIT_INDEX_FILE="+idx)
	run := func(a ...string) ([]byte, error) {
		c := serviceGit(x.r, x.r.gitView(), a...)
		c.Env = env
		c.Dir = "/"
		return c.Output()
	}
	if _, e := os.Stat(filepath.Join(x.r.gitView(), "index")); errors.Is(e, os.ErrNotExist) {
		if _, e = run("read-tree", "HEAD"); e != nil {
			return "", "", e
		}
	}
	i, e := run("write-tree")
	if e != nil {
		return "", "", e
	}
	if _, e = run("add", "-A"); e != nil {
		return "", "", e
	}
	w, e := run("write-tree")
	return gitLine(i), gitLine(w), e
}
func (x *rechainRunner) plan() (*rechainPlan, error) {
	if err := os.RemoveAll(x.planDir() + ".tmp"); err != nil {
		return nil, err
	}
	if err := os.MkdirAll(filepath.Join(x.planDir()+".tmp", "objects", "info"), 0700); err != nil {
		return nil, err
	}
	view := filepath.Join(x.scratch(), "view")
	if err := os.MkdirAll(view, 0700); err != nil {
		return nil, err
	}
	lower, err := x.masked(x.old)
	if err != nil {
		return nil, err
	}
	if err = x.mount(view, lower, false); err != nil {
		return nil, err
	}
	defer unmountQuietly(view)
	obj := filepath.Join(x.planDir()+".tmp", "objects")
	head, e := x.git(view, obj, "rev-parse", "--verify", "HEAD^{commit}")
	if e != nil {
		if x.mode == "rechain" {
			return nil, &rechainWaiting{reason: "objects of HEAD or the index: not in the service's repositories (the shadow repository, the canonical objects); the engine does not read the client's object store, so the folder waits for its next request, whose pack delivers them (ruling F8)"}
		}
		return nil, e
	}
	h := gitLine(head)
	ht, e := x.git(view, obj, "rev-parse", "HEAD^{tree}")
	if e != nil {
		return nil, e
	}
	p := &rechainPlan{Mode: x.mode, HeadBefore: h, Base: x.base}
	var shown, target string
	if x.mode == "rechain" {
		it, wt, e := x.indexTrees(view, obj)
		if e != nil {
			return nil, e
		}
		i, e := x.git("", obj, "commit-tree", it, "-p", h, "-m", "folder rechain: index")
		if e != nil {
			return nil, e
		}
		w, e := x.git("", obj, "commit-tree", wt, "-p", h, "-m", "folder rechain: working tree")
		if e != nil {
			return nil, e
		}
		mt, hc, e := x.merge(obj, x.r.Pending.OldBase, h, x.base)
		if e != nil {
			return nil, e
		}
		m, e := x.git("", obj, "commit-tree", mt, "-p", h, "-p", x.base, "-m", "folder rechain onto "+x.base)
		if e != nil {
			return nil, e
		}
		tt, c, e := x.merge(obj, gitLine(ht), gitLine(m), gitLine(w))
		if e != nil {
			return nil, e
		}
		ip, _, e := x.merge(obj, gitLine(ht), gitLine(m), gitLine(i))
		if e != nil {
			return nil, e
		}
		p.Head, p.TTree, p.IndexTree = gitLine(m), tt, ip
		p.Conflicts = append(c, hc...)
		slices.Sort(p.Conflicts)
		p.Conflicts = slices.Compact(p.Conflicts)
		shown = wt
		target = tt
	} else {
		tree, e := x.git("", obj, "rev-parse", x.base+"^{tree}")
		if e != nil {
			return nil, e
		}
		p.Head, p.TTree, p.IndexTree = x.base, gitLine(tree), gitLine(tree)
		shown = gitLine(ht)
		target = p.TTree
	}
	d, e := x.git(view, obj, "diff-tree", "-r", "-z", "--no-renames", shown, target)
	if e != nil {
		return nil, e
	}
	p.Entries, e = parseDiff(d)
	if e != nil {
		return nil, e
	}
	for _, q := range p.Entries {
		if strings.Contains(q.OldMode, "160000") || strings.Contains(q.Mode, "160000") {
			p.Gitlinks = append(p.Gitlinks, q.Path)
		}
	}
	puts := make([]overlayPutEntry, 0, len(p.Entries))
	for _, q := range p.Entries {
		if !strings.Contains(q.OldMode, "160000") && !strings.Contains(q.Mode, "160000") {
			puts = append(puts, overlayPutEntry{Rel: q.Path, WasLink: strings.Contains(q.OldMode, "120000") || strings.Contains(q.Mode, "120000")})
		}
	}
	if e = checkPuts(x.r.upper(), puts); e != nil {
		return nil, e
	}
	b, e := json.Marshal(p)
	if e != nil {
		return nil, e
	}
	if e = os.WriteFile(filepath.Join(x.planDir()+".tmp", "plan.json"), b, 0600); e != nil {
		return nil, e
	}
	if e = os.Rename(x.planDir()+".tmp", x.planDir()); e != nil {
		return nil, e
	}
	return p, nil
}
func upperFiles(upper string) ([]string, error) {
	var out []string
	err := filepath.WalkDir(upper, func(path string, d fs.DirEntry, e error) error {
		if e != nil {
			return e
		}
		if path == upper {
			return nil
		}
		rel, _ := filepath.Rel(upper, path)
		if d.IsDir() && d.Name() == ".git" {
			return filepath.SkipDir
		}
		if d.IsDir() || d.Name() == ".git" || strings.HasPrefix(d.Name(), ".wh.") {
			return nil
		}
		st, e := lstatNoFollow(upper, rel)
		if e != nil {
			return e
		}
		if overlayWhiteout(st) {
			return nil
		}
		out = append(out, rel)
		return nil
	})
	slices.Sort(out)
	return out, err
}
func (x *rechainRunner) ignored(paths []string, mnt string) ([]string, error) {
	if len(paths) == 0 {
		return nil, nil
	}
	in := strings.Join(paths, "\x00") + "\x00"
	c := serviceGit(x.r, x.r.gitView(), "check-ignore", "--stdin", "-z")
	c.Env = x.gitEnv("", mnt)
	c.Stdin = strings.NewReader(in)
	out, e := c.Output()
	if e != nil {
		if ee, ok := e.(*exec.ExitError); ok && ee.ExitCode() == 1 {
			return nil, nil
		}
		return nil, e
	}
	return slices.Compact(strings.Split(string(out), "\x00")), nil
}
func buildOutputs(ignored, dirs, work []string) []string {
	var out []string
	for _, q := range ignored {
		if !underBuildDir(q, dirs) {
			continue
		}
		keep := false
		for _, g := range work {
			// globCase, not filepath.Match: the Python matches ignored-work
			// globs with fnmatchcase (folder_rechain.py:325), where '*' crosses
			// '/'; filepath.Match would let a rechain delete build/keep.local
			// that the shadow keeps as work under the glob '*.local'.
			keep = keep || globCase(g, q)
		}
		if !keep {
			out = append(out, q)
		}
	}
	slices.Sort(out)
	return out
}
func (x *rechainRunner) apply(p *rechainPlan) (map[string]any, error) {
	if err := emptyDir(x.r.work()); err != nil {
		return nil, err
	}
	obj := filepath.Join(x.planDir(), "objects")
	var written, deleted, skipped []string
	for n, e := range p.Entries {
		if strings.Contains(e.OldMode, "160000") || strings.Contains(e.Mode, "160000") {
			skipped = append(skipped, e.Path)
			continue
		}
		link := strings.Contains(e.OldMode, "120000") || strings.Contains(e.Mode, "120000")
		var err error
		if e.Status == "D" {
			err = overlayPut(x.r.upper(), x.next, e.Path, "absent", nil, 0, link)
			deleted = append(deleted, e.Path)
		} else {
			b, ee := x.git("", obj, "cat-file", "blob", e.Blob)
			if ee != nil {
				return nil, ee
			}
			kind := "file"
			mode := uint32(0644)
			if e.Mode == "120000" {
				kind = "symlink"
			} else if e.Mode == "100755" {
				mode = 0755
			}
			err = overlayPut(x.r.upper(), x.next, e.Path, kind, b, mode, link)
			written = append(written, e.Path)
		}
		if err != nil {
			return nil, err
		}
		if n == len(p.Entries)/2 {
			killPoint("folder-applying")
		}
	}
	mnt := filepath.Join(x.scratch(), "mnt")
	if err := os.MkdirAll(mnt, 0700); err != nil {
		return nil, err
	}
	if err := x.mount(mnt, strings.Join(x.next, ":"), true); err != nil {
		return nil, err
	}
	ignored, err := x.ignored(mustUpperFiles(x.r.upper()), mnt)
	unmountQuietly(mnt)
	if err != nil {
		return nil, err
	}
	if err := copyObjects(obj, filepath.Join(x.r.gitView(), "objects")); err != nil {
		return nil, err
	}
	if _, err := x.git("", "", "update-ref", "--no-deref", "-m", "folder "+x.mode+" onto "+x.base, "HEAD", p.Head); err != nil {
		return nil, err
	}
	if _, err := x.git("", "", "read-tree", p.IndexTree); err != nil {
		return nil, err
	}
	killPoint("folder-written")
	var db, ds, touched []string
	var bytesN uint64
	if x.mode == "rechain" {
		for _, q := range buildOutputs(ignored, x.r.BuildDirs, x.r.IgnoredWork) {
			if st, e := lstatNoFollow(x.r.upper(), q); e == nil {
				bytesN += uint64(st.Size)
			}
			if e := removeNoFollow(x.r.upper(), q); e != nil {
				return nil, e
			}
			db = append(db, q)
		}
		files, e := upperFiles(x.r.upper())
		if e != nil {
			return nil, e
		}
		for _, q := range files {
			low, e := lowerShown(x.r.upper(), x.next, q)
			if e != nil {
				return nil, e
			}
			if low != "" {
				same, e := sameAsLower(x.r.upper(), q, low)
				if e != nil {
					return nil, e
				}
				if same {
					if e = removeNoFollow(x.r.upper(), q); e != nil {
						return nil, e
					}
					ds = append(ds, q)
				}
			}
		}
	}
	skip := map[string]bool{}
	for _, q := range ignored {
		skip[q] = true
	}
	files, e := upperFiles(x.r.upper())
	if e != nil {
		return nil, e
	}
	now := time.Now()
	for _, q := range files {
		if !skip[q] {
			fd, n, e := openParentNoFollow(x.r.upper(), q, 0)
			if e != nil {
				return nil, e
			}
			ts := []unix.Timespec{unix.NsecToTimespec(now.UnixNano()), unix.NsecToTimespec(now.UnixNano())}
			e = unix.UtimesNanoAt(fd, n, ts, unix.AT_SYMLINK_NOFOLLOW)
			unix.Close(fd)
			if e != nil {
				return nil, e
			}
			touched = append(touched, q)
		}
	}
	killPoint("folder-applied")
	return rechainReport(written, deleted, skipped, db, ds, touched, bytesN), nil
}

// rechainList: a list of the rechain report is [] when empty, never null. The contract is the
// Python report's, which this job replaced (its report initialised all six as []): every consumer reads the report's lists, and a null where a list is promised made
// folder_acceptance's keep_no_build_dirs_loses_nothing compare a project's
// deleted_build_outputs with [] and fail on a no-build_dirs project.
func rechainList(s []string) []string {
	if s == nil {
		return []string{}
	}
	return s
}

// rechainReport is the rechain job's report (folderJob unmarshals it, `folder rechain --json`
// prints it under "rechain").
func rechainReport(written, deleted, skipped, deletedBuild, droppedSame, touched []string, bytes uint64) map[string]any {
	return map[string]any{
		"written":                   rechainList(written),
		"deleted":                   rechainList(deleted),
		"skipped_gitlinks":          rechainList(skipped),
		"deleted_build_outputs":     rechainList(deletedBuild),
		"deleted_build_bytes":       bytes,
		"dropped_same_as_new_lower": rechainList(droppedSame),
		"touched":                   rechainList(touched),
	}
}

func mustUpperFiles(root string) []string { q, _ := upperFiles(root); return q }
func runRechainGo(r *folderRecord, fov, mode, store string, old, next []string, base string, out io.Writer) error {
	x := &rechainRunner{r: r, fov: fov, mode: mode, store: store, old: old, next: next, base: base}
	unmountQuietly(filepath.Join(x.scratch(), "view"))
	unmountQuietly(filepath.Join(x.scratch(), "mnt"))
	if err := os.RemoveAll(x.scratch()); err != nil {
		return err
	}
	if err := os.MkdirAll(x.scratch(), 0700); err != nil {
		return err
	}
	if _, err := buildFolderGitView(r); err != nil {
		return err
	}
	var p rechainPlan
	resumed := fileExists(filepath.Join(x.planDir(), "plan.json"))
	if resumed {
		b, e := os.ReadFile(filepath.Join(x.planDir(), "plan.json"))
		if e != nil {
			return e
		}
		if e = json.Unmarshal(b, &p); e != nil {
			return e
		}
	} else {
		q, e := x.plan()
		if e != nil {
			var waiting *rechainWaiting
			if errors.As(e, &waiting) {
				return json.NewEncoder(out).Encode(map[string]any{"mode": mode, "waiting": waiting.reason})
			}
			return e
		}
		p = *q
	}
	killPoint("folder-planned")
	rep, e := x.apply(&p)
	if e != nil {
		return e
	}
	rep["mode"], rep["head"], rep["base"], rep["resumed"] = mode, p.Head, p.Base, resumed
	rep["conflicts"] = p.Conflicts
	if e = json.NewEncoder(out).Encode(rep); e != nil {
		return e
	}
	if e = keepPlanObjects(r); e != nil {
		return e
	}
	return syncBackFolderGitView(r, r.gitView())
}

// --------------------------------------------------------------- shadow
//
// The shadow job, the port of the deleted folder_rechain.py's take_shadow: the folder's state as git objects in its
// private shadow repository, under refs/overlayfs-pipeline/shadow/<id>. A
// commit whose tree is the working tree W (tracked and untracked files, plus
// the ignored files that count as work, A5), whose parents are HEAD, a commit
// of the index and the tips of the folder's branches and tags, and whose
// message records HEAD, the index's tree, the refs, the permission bits a tree
// cannot hold, and the time. Read through a private read-only view
// (lowerdir = upper:lowers, the .git mask above it); the folder's own mount is
// not touched. Also reports what the reaper needs: clean (index and working
// tree equal HEAD) and the ignored files of the upper that count as work.

// shadowReport is the shadow job's report: folderShadowJob unmarshals it,
// adds the git state and the bytes, and folder ls/status show it.
type shadowReport struct {
	Mode                 string            `json:"mode"`
	Head                 string            `json:"head"`
	HeadTree             string            `json:"head_tree"`
	IndexTree            string            `json:"index_tree"`
	WTree                string            `json:"w_tree"`
	Clean                bool              `json:"clean"`
	IgnoredWork          []string          `json:"ignored_work"`
	IgnoredWorkNotStored []string          `json:"ignored_work_not_stored"`
	IgnoredBuild         int               `json:"ignored_build"`
	Modes                map[string]string `json:"modes"`
	Commit               string            `json:"commit,omitempty"`
	Unchanged            bool              `json:"unchanged"`
	Taken                string            `json:"taken,omitempty"`
	Waiting              string            `json:"waiting,omitempty"`
	Seconds              float64           `json:"seconds"`
}

// shadowTake is one run of the shadow job: the folder, the view it reads and
// the object stores git borrows from.
type shadowTake struct {
	r     *folderRecord
	fov   string
	store string
	// base and published are Python's --new-base and --published: the
	// record's "base" is the folder's own base (what restore merges onto),
	// while the pack and the missing-object check leave out the PUBLISHED
	// line. One value for both silently reverts the published line's changes
	// on restore (measured: Go restored a.txt=A0 where Python kept A1).
	base, published string
	scratch         string
	view            string
	objects         string
	gitView, shadow string
	extra           []string
}

// env: the shadow job's git environment. The view's objects are the folder's
// own (objects of the shadow repository and of what the client delivered);
// everything the job writes goes to SCRATCH/objects, never into the folder's
// repositories.
func (s *shadowTake) env(index string) []string {
	alts := append([]string{filepath.Join(s.gitView, "objects"), filepath.Join(s.shadow, "objects"), s.store}, s.extra...)
	e := append(scrubEnv(os.Environ()), "GIT_DIR="+s.gitView, "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_SYSTEM=/dev/null",
		"GIT_CONFIG_NOSYSTEM=1", "GIT_OPTIONAL_LOCKS=0",
		"GIT_AUTHOR_NAME=overlayfs-pipeline", "GIT_AUTHOR_EMAIL=overlayfs-pipeline@localhost",
		"GIT_COMMITTER_NAME=overlayfs-pipeline", "GIT_COMMITTER_EMAIL=overlayfs-pipeline@localhost",
		"GIT_ALTERNATE_OBJECT_DIRECTORIES="+strings.Join(alts, ":"),
		"GIT_NO_LAZY_FETCH=1", "GIT_NO_REPLACE_OBJECTS=1",
		"GIT_WORK_TREE="+s.view, "GIT_OBJECT_DIRECTORY="+s.objects)
	if index != "" {
		e = append(e, "GIT_INDEX_FILE="+index)
	}
	return e
}

// git: one engine-side git run with the shadow environment. WORK names the
// directory git walks (the view): the call goes through noSymFollow, so no
// link the client placed is followed on the way (ruling F1/F3).
func (s *shadowTake) git(in []byte, work, index string, args ...string) (string, error) {
	var cmd *exec.Cmd
	if work == "" {
		cmd = serviceGit(s.r, s.gitView, args...)
	} else {
		p := noSymFollow(work)
		cmd = sessionCommand(p[0], append(p[1:], append([]string{"git", "-c", "core.hooksPath=" + s.r.Git.EmptyHooks, "-c", "core.fsmonitor=false",
			"-c", "safe.directory=*", "-c", "protocol.allow=never"}, args...)...)...)
	}
	cmd.Env = s.env(index)
	cmd.Dir = "/"
	cmd.Stdin = bytes.NewReader(in)
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	out, err := cmd.Output()
	if err != nil {
		return "", fmt.Errorf("folder %s: git %s: %w: %s", s.r.ID, strings.Join(args, " "), err, strings.TrimSpace(stderr.String()))
	}
	return strings.TrimSpace(string(out)), nil
}

func (s *shadowTake) out(work, index string, args ...string) (string, error) {
	return s.git(nil, work, index, args...)
}

// viewRef: the object id the ref NAME (HEAD, refs/...) of the git view names,
// read from its files (loose, then packed-refs), "" when it does not resolve.
// No git runs: git skips a ref whose object is missing, which would hide a ref
// the folder has to wait for.
func viewRef(gitDir, name string) string {
	for range 5 {
		b, err := os.ReadFile(filepath.Join(gitDir, name))
		if err != nil {
			break
		}
		v := strings.TrimSpace(string(b))
		if ref, ok := strings.CutPrefix(v, "ref: "); ok {
			name = ref
			continue
		}
		if oidPattern.MatchString(v) {
			return v
		}
		return ""
	}
	packed, err := os.ReadFile(filepath.Join(gitDir, "packed-refs"))
	if err != nil {
		return ""
	}
	for _, l := range strings.Split(string(packed), "\n") {
		if oid, ref, found := strings.Cut(strings.TrimSpace(l), " "); found && ref == name && oidPattern.MatchString(oid) {
			return oid
		}
	}
	return ""
}

// viewRefs: {refname: oid} of the view's refs below PREFIXES, loose files and
// packed-refs.
func viewRefs(gitDir string, prefixes ...string) map[string]string {
	refs := map[string]string{}
	if packed, err := os.ReadFile(filepath.Join(gitDir, "packed-refs")); err == nil {
		for _, l := range strings.Split(string(packed), "\n") {
			oid, ref, found := strings.Cut(strings.TrimSpace(l), " ")
			if !found || !oidPattern.MatchString(oid) {
				continue
			}
			for _, p := range prefixes {
				if strings.HasPrefix(ref, p+"/") {
					refs[ref] = oid
				}
			}
		}
	}
	for _, p := range prefixes {
		root := filepath.Join(gitDir, p)
		_ = filepath.WalkDir(root, func(path string, d fs.DirEntry, err error) error {
			if err != nil || d.IsDir() {
				return nil
			}
			rel, e := filepath.Rel(gitDir, path)
			if e != nil {
				return nil
			}
			if oid := viewRef(gitDir, rel); oid != "" {
				refs[rel] = oid
			}
			return nil
		})
	}
	return refs
}

// recoverIndexBlobs (ruling F8): the
// index's blobs the service does not have, recovered from the folder's tree
// where the file the view shows still hashes to the index's blob; written into
// the job's object directory. Returns the paths still missing.
//
// The tree is read the way folder_safepath does, never through a link: a
// mode-120000 entry contributes its LINK TARGET (readlink of the link itself),
// as the Python's os.readlink(name, dir_fd=...) does, and every other entry its
// regular file's bytes. A git failure is an error, not an empty answer: the
// Python runs ls-files and hash-object with check=True (exit 2), and reporting
// "nothing missing" would store a shadow whose index was never checked.
func (s *shadowTake) recoverIndexBlobs() ([]string, error) {
	listed, err := s.out(s.view, "", "ls-files", "-s", "-z")
	if err != nil {
		return nil, err
	}
	type entry struct{ mode, path string }
	need := map[string]entry{}
	var oids []string
	for _, l := range strings.Split(listed, "\x00") {
		meta, path, found := strings.Cut(l, "\t")
		if !found {
			continue
		}
		f := strings.Fields(meta)
		if len(f) < 2 || f[0] == "160000" {
			continue
		}
		if _, seen := need[f[1]]; !seen {
			need[f[1]] = entry{f[0], path}
			oids = append(oids, f[1])
		}
	}
	if len(oids) == 0 {
		return nil, nil
	}
	check, err := s.git([]byte(strings.Join(oids, "\n")+"\n"), "", "", "cat-file", "--batch-check")
	if err != nil {
		return nil, err
	}
	var still []string
	for _, l := range strings.Split(check, "\n") {
		if !strings.HasSuffix(l, " missing") {
			continue
		}
		oid := strings.Fields(l)[0]
		ent, ok := need[oid]
		if !ok {
			continue
		}
		// folder_safepath.read_file / the symlink branch of recover_index_blobs:
		// absent or another kind of entry contributes nothing.
		var data []byte
		if ent.mode == "120000" {
			st, e := lstatNoFollow(s.view, ent.path)
			if e == nil && st.Mode&unix.S_IFMT == unix.S_IFLNK {
				target, te := readlinkNoFollow(s.view, ent.path)
				if te != nil {
					return nil, te
				}
				data = []byte(target)
			}
		} else {
			st, e := lstatNoFollow(s.view, ent.path)
			if errors.Is(e, os.ErrNotExist) {
				still = append(still, ent.path)
				continue
			}
			if e != nil {
				return nil, e
			}
			if st.Mode&unix.S_IFMT != unix.S_IFREG {
				still = append(still, ent.path)
				continue
			}
			d, re := readFileNoFollow(s.view, ent.path)
			if re != nil {
				return nil, re
			}
			data = d
		}
		if data != nil {
			got, e := s.git(data, "", "", "hash-object", "-w", "--no-filters", "--stdin")
			if e != nil {
				return nil, e
			}
			if got == oid {
				continue
			}
		}
		still = append(still, ent.path)
	}
	return still, nil
}

// shadowIgnored: the upper's files git ignores in VIEW, decided per repository
// (a path inside a submodule follows the submodule's own rules;
// the ignored files are decided per repository).
func (s *shadowTake) shadowIgnored(gitlinks []string) ([]string, error) {
	files, err := upperFiles(s.r.upper())
	if err != nil {
		return nil, err
	}
	groups := map[string][]string{}
	for _, q := range files {
		owner := ""
		for _, gl := range gitlinks {
			if strings.HasPrefix(q, gl+"/") && len(gl) > len(owner) {
				owner = gl
			}
		}
		groups[owner] = append(groups[owner], q)
	}
	var ignored []string
	for owner, paths := range groups {
		in := append([]string{}, paths...)
		dir := s.gitView
		if owner != "" {
			dir = filepath.Join(s.gitView, "modules", owner)
			if st, e := os.Stat(dir); e != nil || !st.IsDir() {
				continue
			}
			in = nil
			for _, q := range paths {
				in = append(in, strings.TrimPrefix(q, owner+"/"))
			}
		}
		p := noSymFollow(s.view)
		cmd := sessionCommand(p[0], append(p[1:], append([]string{"git", "-c", "core.hooksPath=" + s.r.Git.EmptyHooks, "-c", "core.fsmonitor=false",
			"-c", "safe.directory=*", "-c", "protocol.allow=never"}, "check-ignore", "--stdin", "-z")...)...)
		if owner == "" {
			// The folder's own repository: the job's environment (the view's
			// objects borrow from the shadow repository and the canonical ones).
			cmd.Env = s.env("")
		} else {
			// A submodule's repository is the git view's modules/<path>; its
			// rules decide for the files below it.
			cmd.Env = append(folderGitEnv(dir), "GIT_WORK_TREE="+filepath.Join(s.view, owner))
		}
		cmd.Dir = "/"
		cmd.Stdin = strings.NewReader(strings.Join(in, "\x00") + "\x00")
		var stderr bytes.Buffer
		cmd.Stderr = &stderr
		out, err := cmd.Output()
		if err != nil {
			if exit, ok := err.(*exec.ExitError); !ok || exit.ExitCode() != 1 {
				return nil, fmt.Errorf("folder %s: check-ignore in %q: %w: %s", s.r.ID, owner, err, strings.TrimSpace(stderr.String()))
			}
		}
		for _, q := range strings.Split(string(out), "\x00") {
			if q == "" {
				continue
			}
			if owner != "" {
				q = owner + "/" + q
			}
			ignored = append(ignored, q)
		}
	}
	slices.Sort(ignored)
	return slices.Compact(ignored), nil
}

// globCase: the ignored-work match the report was measured with ('*'
// matches any run of characters including '/', '?' one character, [set] and
// [!set] a class. filepath.Match would differ on '*': it stops at '/'.
func globCase(pattern, name string) bool {
	pi, ni := 0, 0
	starP, starN := -1, -1
	for ni < len(name) {
		switch {
		case pi < len(pattern) && pattern[pi] == '*':
			starP, starN = pi, ni
			pi++
		case pi < len(pattern) && pattern[pi] == '?':
			pi++
			ni++
		case pi < len(pattern) && pattern[pi] == '[':
			cls, next, negate := "", pi+1, false
			// fnmatchcase negates on '!' only: '^' is an ordinary member of the
			// class (measured: fnmatchcase('abc', '[^a]bc') is True, and
			// '[a^]bc' matches '^bc').
			if next < len(pattern) && pattern[next] == '!' {
				negate, next = true, next+1
			}
			if next < len(pattern) && pattern[next] == ']' {
				cls, next = "]", next+1
			}
			for next < len(pattern) && pattern[next] != ']' {
				cls += string(pattern[next])
				next++
			}
			if next >= len(pattern) { // no closing bracket: a literal '['
				if name[ni] != '[' {
					return false
				}
				pi++
				ni++
				continue
			}
			hit, ok := matchClass(cls, name[ni])
			if !ok || hit == negate {
				return false
			}
			pi, ni = next+1, ni+1
		case pi < len(pattern) && pattern[pi] == name[ni]:
			pi++
			ni++
		case starP >= 0:
			starN++
			pi, ni = starP+1, starN
		default:
			return false
		}
	}
	for pi < len(pattern) && pattern[pi] == '*' {
		pi++
	}
	return pi == len(pattern)
}

// matchClass: whether C is in the set CLS (a-z ranges and single characters).
func matchClass(cls string, c byte) (hit, ok bool) {
	ok = true
	for i := 0; i < len(cls); i++ {
		if i+2 < len(cls) && cls[i+1] == '-' {
			if cls[i] <= c && c <= cls[i+2] {
				hit = true
			}
			i += 2
			continue
		}
		if cls[i] == c {
			hit = true
		}
	}
	return hit, ok
}

// shadowRecordOf: the commit, record and working-tree id of the folder's
// shadow ref, or ("", nil, "", reason) when it is missing or unreadable
// (readShadowRecord in folder_shadow.go reads
// the same record without its working tree).
func shadowRecordOf(r *folderRecord) (string, map[string]any, string, string) {
	repo := r.shadowRepo()
	if _, err := os.Stat(repo); err != nil {
		return "", nil, "", "no shadow repository " + repo
	}
	commit, err := gitOutput(repo, "rev-parse", "--verify", "-q", shadowRefPrefix+r.ID+"^{commit}")
	if err != nil {
		return "", nil, "", "no shadow ref " + shadowRefPrefix + r.ID + " in " + repo
	}
	body, err := gitOutput(repo, "cat-file", "commit", commit)
	if err != nil {
		return "", nil, "", "shadow " + commit + " unreadable: " + err.Error()
	}
	parts := strings.SplitN(body, "\n\n", 3)
	if len(parts) < 3 {
		return "", nil, "", "shadow " + commit + ": its record does not parse"
	}
	var rec map[string]any
	if err := json.Unmarshal([]byte(parts[2]), &rec); err != nil {
		return "", nil, "", "shadow " + commit + ": its record does not parse"
	}
	wTree := ""
	if f := strings.Fields(strings.SplitN(body, "\n", 2)[0]); len(f) == 2 && f[0] == "tree" {
		wTree = f[1]
	}
	missing, err := gitOutput(repo, "rev-list", "--objects", "--missing=print", commit, "--")
	if err != nil {
		return "", nil, "", "shadow " + commit + " unreadable: " + err.Error()
	}
	for _, l := range strings.Split(missing, "\n") {
		if strings.HasPrefix(l, "?") {
			return "", nil, "", "shadow " + commit + " unreadable: object " + l[1:] + " missing"
		}
	}
	return commit, rec, wTree, ""
}

// sameJSON: whether two report values are equal as JSON (the record's values
// come back from json.Unmarshal, the fresh ones from Go types).
func sameJSON(a, b any) bool {
	x, err1 := json.Marshal(a)
	y, err2 := json.Marshal(b)
	return err1 == nil && err2 == nil && bytes.Equal(x, y)
}

// takeShadow is the shadow job. It returns the
// report; a folder whose objects the service lacks waits for its next request
// (ruling F8) and the report says so.
func (s *shadowTake) takeShadow() (shadowReport, error) {
	rep := shadowReport{Mode: "shadow"}
	if err := ensureShadowRepo(s.r); err != nil {
		return rep, err
	}
	s.gitView = s.r.gitView()
	s.shadow = s.r.shadowRepo()
	lower, err := (&rechainRunner{r: s.r, fov: s.fov}).masked(s.r.Lowers)
	if err != nil {
		return rep, err
	}
	if err = (&rechainRunner{r: s.r, fov: s.fov}).mount(s.view, lower, false); err != nil {
		return rep, err
	}
	defer unmountQuietly(s.view)
	// The objects HEAD, the branches, the tags and the index name must be in
	// the service's repositories; a folder whose client never delivered them
	// waits (ruling F8). The refs are read from the view's files: git would
	// skip a ref whose object is missing.
	refs := viewRefs(s.gitView, "refs/heads", "refs/tags")
	tips := []string{viewRef(s.gitView, "HEAD")}
	for _, oid := range refs {
		tips = append(tips, oid)
	}
	missing := gitStateMissing(&gitStateRepo{r: s.r, gitdir: s.gitView, work: s.view, objects: s.objects,
		alternates: append([]string{filepath.Join(s.gitView, "objects"), filepath.Join(s.shadow, "objects"), s.store}, s.extra...)}, tips, s.published)
	if len(missing) == 0 {
		still, rerr := s.recoverIndexBlobs()
		if rerr != nil {
			return rep, rerr
		}
		var gone []string
		for _, p := range still {
			if len(p) > 3 {
				p = p[:3]
			}
			gone = append(gone, "index entries "+p)
		}
		missing = gone
	}
	if len(missing) > 0 {
		rep.Waiting = gitStateWaiting("objects of HEAD, the branches, tags or index (" + strings.Join(missing[:min(3, len(missing))], ", ") + ")")
		return rep, nil
	}
	head, err := s.out(s.view, "", "rev-parse", "--verify", "HEAD^{commit}")
	if err != nil {
		return rep, err
	}
	headTree, err := s.out(s.view, "", "rev-parse", "HEAD^{tree}")
	if err != nil {
		return rep, err
	}
	// I: the folder's index; W: its working tree (index + add -A), both through
	// a copy of the index, so the folder's own index is not touched.
	idx := filepath.Join(s.scratch, "index")
	if b, e := os.ReadFile(filepath.Join(s.gitView, "index")); e == nil {
		if e = os.WriteFile(idx, b, 0600); e != nil {
			return rep, e
		}
	} else if _, e = s.out(s.view, idx, "read-tree", "HEAD"); e != nil {
		return rep, e
	}
	iTree, err := s.out(s.view, idx, "write-tree")
	if err != nil {
		return rep, err
	}
	if _, err = s.out(s.view, idx, "add", "-A"); err != nil {
		return rep, err
	}
	wTree, err := s.out(s.view, idx, "write-tree")
	if err != nil {
		return rep, err
	}
	listed, err := s.out(s.view, "", "ls-tree", "-r", "-z", wTree)
	if err != nil {
		return rep, err
	}
	var gitlinks []string
	for _, l := range strings.Split(listed, "\x00") {
		if strings.HasPrefix(l, "160000 ") {
			if _, p, ok := strings.Cut(l, "\t"); ok {
				gitlinks = append(gitlinks, p)
			}
		}
	}
	ignored, err := s.shadowIgnored(gitlinks)
	if err != nil {
		return rep, err
	}
	build := s.r.BuildDirs
	var work, unstored, stored []string
	for _, q := range ignored {
		worth := !underBuildDir(q, build)
		for _, g := range s.r.IgnoredWork {
			worth = worth || globCase(g, q)
		}
		if !worth {
			continue
		}
		work = append(work, q)
		sub := false
		for _, gl := range gitlinks {
			sub = sub || strings.HasPrefix(q, gl+"/")
		}
		if sub {
			unstored = append(unstored, q)
		} else {
			stored = append(stored, q)
		}
	}
	// A5: the ignored files outside the build directories are the agent's work,
	// so the shadow keeps them too (a file inside a submodule belongs to the
	// submodule's repository and is not stored).
	sTree := wTree
	if len(stored) > 0 {
		if _, err = s.git([]byte(strings.Join(stored, "\x00")+"\x00"), s.view, idx, "add", "-f", "--pathspec-from-file=-", "--pathspec-file-nul"); err != nil {
			return rep, err
		}
		if sTree, err = s.out(s.view, idx, "write-tree"); err != nil {
			return rep, err
		}
	}
	// The permission bits a tree cannot hold (mode 100644/100755 only).
	modes := map[string]string{}
	listed, err = s.out(s.view, "", "ls-tree", "-r", "-z", sTree)
	if err != nil {
		return rep, err
	}
	for _, l := range strings.Split(listed, "\x00") {
		meta, path, ok := strings.Cut(l, "\t")
		if !ok {
			continue
		}
		f := strings.Fields(meta)
		if len(f) < 3 || (f[0] != "100644" && f[0] != "100755") {
			continue
		}
		st, e := lstatNoFollow(s.view, path)
		if e != nil {
			continue
		}
		want := uint32(0644)
		if f[0] == "100755" {
			want = 0755
		}
		if perm := st.Mode & 07777; perm != want {
			modes[path] = fmt.Sprintf("%04o", perm)
		}
	}
	unmountQuietly(s.view)
	refs = map[string]string{}
	out, err := s.out("", "", "for-each-ref", "--format=%(refname) %(objectname)", "refs/heads", "refs/tags")
	if err != nil {
		return rep, err
	}
	for _, l := range strings.Split(out, "\n") {
		if name, oid, ok := strings.Cut(strings.TrimSpace(l), " "); ok {
			refs[name] = oid
		}
	}
	rep.Head, rep.HeadTree, rep.IndexTree, rep.WTree = head, headTree, iTree, sTree
	rep.Clean = iTree == headTree && wTree == headTree
	rep.IgnoredWork, rep.IgnoredWorkNotStored, rep.IgnoredBuild = rechainList(work), rechainList(unstored), len(ignored)-len(work)
	rep.Modes = modes
	prev, prec, prevW, why := shadowRecordOf(s.r)
	// Unchanged: the recorded state is the one just read. The working-tree id is
	// the previous commit's own tree (the record does not repeat it).
	if prev != "" && why == "" && prevW == sTree && sameJSON(prec["head"], head) && sameJSON(prec["index_tree"], iTree) &&
		sameJSON(prec["refs"], refs) && sameJSON(prec["modes"], modes) {
		rep.Commit, rep.Unchanged = prev, true
		if t, ok := prec["taken"].(string); ok {
			rep.Taken = t
		}
		return rep, nil
	}
	taken := time.Now().UTC().Format("2006-01-02T15:04:05Z")
	rec := map[string]any{"folder": s.r.ID, "base": s.base, "head": head, "index_tree": iTree, "refs": refs, "modes": modes, "taken": taken}
	index, err := s.out("", "", "commit-tree", iTree, "-p", head, "-m", "folder shadow: index")
	if err != nil {
		return rep, err
	}
	parents := []string{head, index}
	seen := map[string]bool{head: true, index: true}
	var more []string
	for _, oid := range refs {
		if !seen[oid] {
			seen[oid] = true
			more = append(more, oid)
		}
	}
	slices.Sort(more)
	parents = append(parents, more...)
	body, err := json.Marshal(rec)
	if err != nil {
		return rep, err
	}
	argv := []string{"commit-tree", sTree}
	for _, p := range parents {
		argv = append(argv, "-p", p)
	}
	msg := "overlayfs-pipeline folder shadow " + s.r.ID + "\n\n" + string(body) + "\n"
	commit, err := s.git([]byte(msg), "", "", argv...)
	if err != nil {
		return rep, err
	}
	// Everything the commit reaches that neither the published line (the
	// canonical objects) nor the previous shadow already holds, into one new
	// pack of the shadow repository.
	shadowObjs := filepath.Join(s.shadow, "objects")
	if err := os.MkdirAll(filepath.Join(shadowObjs, "pack"), 0700); err != nil {
		return rep, err
	}
	revs := commit + "\n"
	for _, q := range []string{s.published, prev} {
		if q != "" {
			revs += "^" + q + "\n"
		}
	}
	pack := serviceGit(s.r, s.shadow, "-c", "core.fsync=all", "-c", "core.fsyncMethod=fsync", "pack-objects", "--revs",
		"--honor-pack-keep", "-q", filepath.Join(shadowObjs, "pack", "pack"))
	pack.Env = append(folderGitEnv(s.shadow, append([]string{s.objects, filepath.Join(s.gitView, "objects"), s.store}, s.extra...)...), "GIT_OBJECT_DIRECTORY="+shadowObjs)
	pack.Stdin = strings.NewReader(revs)
	var perr bytes.Buffer
	pack.Stderr = &perr
	if err := pack.Run(); err != nil {
		return rep, fmt.Errorf("folder %s: pack the shadow state: %w: %s", s.r.ID, err, strings.TrimSpace(perr.String()))
	}
	upd := []string{"-c", "core.fsync=all", "update-ref", "-m", "shadow " + taken, shadowRefPrefix + s.r.ID, commit}
	if prev != "" {
		upd = append(upd, prev)
	}
	if _, err := shadowGitRun(s.shadow, upd...); err != nil {
		return rep, err
	}
	rep.Commit, rep.Taken = commit, taken
	return rep, nil
}

// runShadowGo is the shadow job's entry (folderShadowJob): the scratch of
// its own (never the rechain's), the report on OUT. Nothing of the folder's
// state is written; a kill leaves the scratch, which the next run removes.
func runShadowGo(r *folderRecord, fov, store, base, published string, out io.Writer) error {
	t0 := time.Now()
	s := &shadowTake{r: r, fov: fov, store: store, base: base, published: published,
		scratch: r.scratch() + "-shadow", view: filepath.Join(r.scratch()+"-shadow", "view")}
	s.objects = filepath.Join(s.scratch, "objects")
	if r.Git.SentObjects != "" && filepath.Join(r.Git.SentObjects, "objects") != store {
		s.extra = []string{filepath.Join(r.Git.SentObjects, "objects")}
	}
	unmountQuietly(s.view)
	if err := os.RemoveAll(s.scratch); err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Join(s.objects, "info"), 0700); err != nil {
		return err
	}
	if err := os.MkdirAll(s.view, 0700); err != nil {
		return err
	}
	defer os.RemoveAll(s.scratch)
	if _, err := buildFolderGitView(r); err != nil {
		return err
	}
	rep, err := s.takeShadow()
	if err != nil {
		return err
	}
	if rep.Waiting != "" {
		// A waiting job reports the reason and nothing
		// else (nothing of the folder's state was read).
		return json.NewEncoder(out).Encode(map[string]any{"mode": "shadow", "waiting": rep.Waiting,
			"seconds": time.Since(t0).Seconds()})
	}
	rep.Seconds = time.Since(t0).Seconds()
	return json.NewEncoder(out).Encode(rep)
}

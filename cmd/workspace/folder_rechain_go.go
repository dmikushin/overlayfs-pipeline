package main

// Go implementation of folder_rechain.py's rechain and materialize modes.
// shadow and restore intentionally remain in Python while their importers do.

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
		cmd = sessionCommand(p[0], append(p[1:], append([]string{"git", "-c", "core.hooksPath=" + x.r.EmptyHooks, "-c", "core.fsmonitor=false", "-c", "safe.directory=*", "-c", "protocol.allow=never"}, args...)...)...)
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
func (x *rechainRunner) mount(target, lower string, writable bool) error {
	opts := "lowerdir=" + lower
	if writable {
		opts += ",upperdir=" + x.r.upper() + ",workdir=" + x.r.work()
	}
	cmd := sessionCommand(x.fov, "-o", opts, target)
	cmd.Env = scrubEnv(os.Environ())
	if out, err := cmd.CombinedOutput(); err != nil {
		return fmt.Errorf("folder %s: mount %s: %w: %s", x.r.ID, target, err, strings.TrimSpace(string(out)))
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
			ok, _ := filepath.Match(g, q)
			keep = keep || ok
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
// Python report's, which the Go rechain replaced (folder_rechain.py:552, :613 initialised all
// six as []): every consumer reads the report's lists, and a null where a list is promised made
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

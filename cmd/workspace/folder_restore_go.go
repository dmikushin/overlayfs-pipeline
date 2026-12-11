package main

// Go implementation of the deleted folder_rechain.py's restore mode (design/one-folder.md
// A4, D1): a folder whose store or lowers are gone is rebuilt on the published
// tip from the state its shadow job recorded (folderGitState's commit) --
// HEAD, index and working tree -- because the agent's repository went with the
// store. The Python the mode replaced is folder_rechain.py; the behaviour it
// must keep, measured by folder_restore_diff_test.go, is
// swarm/C3-restore.md.
//
// The plan is not read from a live view: the state is the shadow record's,
// and the upper is empty. The plan's difference is what the empty upper must
// receive to show the shadow's working tree over the new lower: --new-base's
// tree under T. Steps: plan into <plan>.tmp and rename it whole (so a kill
// before the rename leaves nothing), then apply it -- write the entries and
// the record's exact permission bits, put HEAD and the index in the folder's
// git view, and set mtime = now on the files left. A rerun reads the plan and
// applies it again (idempotent), so a kill at any point after the rename is
// finished by the next run.

import (
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"time"

	"golang.org/x/sys/unix"
)

// restorePlan is plan.json: the rechain plan's fields a shadow's state needs
// (head, the index's tree, the modes a tree cannot hold) and the restore's
// own. It is read back by a rerun, so its JSON names are the Python's.
type restorePlan struct {
	Mode        string            `json:"mode"`
	HeadBefore  string            `json:"head_before"`
	Base        string            `json:"base"`
	Shadow      string            `json:"shadow"`
	ShadowTaken string            `json:"shadow_taken"`
	Modes       map[string]string `json:"modes"`
	I           string            `json:"I"`
	ITree       string            `json:"I_tree"`
	W           string            `json:"W"`
	WTree       string            `json:"W_tree"`
	MTree       string            `json:"M_tree"`
	HeadConf    []string          `json:"head_conflicts"`
	Conflicts   []string          `json:"conflicts"`
	Head        string            `json:"head"`
	TTree       string            `json:"T_tree"`
	IndexTree   string            `json:"index_tree"`
	Entries     []rechainEntry    `json:"entries"`
	Gitlinks    []string          `json:"gitlinks"`
}

// shadowSnapshot is the part of a shadow record's state restore reads.
type shadowSnapshot struct {
	Head      string            `json:"head"`
	Base      string            `json:"base"`
	IndexTree string            `json:"index_tree"`
	Modes     map[string]string `json:"modes"`
	Taken     string            `json:"taken"`
	WTree     string            `json:"-"`
	Commit    string            `json:"-"`
}

// restoreRefusal is a folder's state the restore cannot use: its reason is the
// job's stderr line and the job ends with exit 3 (the Python's read_shadow
// contract, folder_rechain.py:261).
type restoreRefusal struct{ reason string }

func (e *restoreRefusal) Error() string { return e.reason }

// readRestoreShadow: the shadow ref's commit and the folder's state it
// records, or a *restoreRefusal naming why it cannot be used (the Python's
// read_shadow). One deliberate difference: a record whose "modes" is not a
// map is refused here. The Python reaches apply() with it and dies on
// None.items() after writing the plan (a KeyError for an absent key), so
// every retry crashes the same way; the harness's record-without-modes fixture
// states it.
func readRestoreShadow(r *folderRecord) (*shadowSnapshot, error) {
	repo := r.shadowRepo()
	ref := shadowRefPrefix + r.ID
	if st, err := os.Stat(repo); err != nil || !st.IsDir() {
		return nil, &restoreRefusal{"no shadow repository " + repo}
	}
	commit, err := gitOutput(repo, "rev-parse", "--verify", "-q", ref+"^{commit}")
	if err != nil {
		return nil, &restoreRefusal{"no shadow ref " + ref + " in " + repo}
	}
	body, err := gitOutput(repo, "cat-file", "commit", commit)
	if err != nil {
		return nil, &restoreRefusal{fmt.Sprintf("shadow %s unreadable: %v", commit, err)}
	}
	parts := strings.SplitN(body, "\n\n", 3)
	var rec shadowSnapshot
	if len(parts) < 3 {
		return nil, &restoreRefusal{fmt.Sprintf("shadow %s: its record does not parse", commit)}
	}
	if err := json.Unmarshal([]byte(parts[2]), &rec); err != nil {
		return nil, &restoreRefusal{fmt.Sprintf("shadow %s: its record does not parse (%v)", commit, err)}
	}
	// The Python dies in apply on a record whose "modes" is null or absent
	// (None.items(), a KeyError) after writing the plan; the port refuses the
	// record before planning instead (C3-restore.md's note, stated as the
	// harness's record-without-modes divergence). "modes": {} is valid.
	if rec.Modes == nil {
		return nil, &restoreRefusal{fmt.Sprintf("shadow %s: its record names no modes", commit)}
	}
	missing, err := gitOutput(repo, "rev-list", "--objects", "--missing=print", commit, "--")
	if err != nil {
		return nil, &restoreRefusal{fmt.Sprintf("shadow %s unreadable: %v", commit, err)}
	}
	for _, l := range strings.Split(missing, "\n") {
		if strings.HasPrefix(l, "?") {
			return nil, &restoreRefusal{fmt.Sprintf("shadow %s unreadable: object %s missing", commit, l[1:])}
		}
	}
	rec.Commit, rec.WTree = commit, strings.Fields(parts[0])[1]
	return &rec, nil
}

// restoreRunner: one restore job's run, on the folder's git view.
type restoreRunner struct {
	r        *folderRecord
	fov      string
	oldBase  string
	base     string
	scratch  string
	planDir  string
	scratchP *restorePlan
}

func (x *restoreRunner) gitEnv(obj, work, index string) []string {
	alternates := []string{filepath.Join(x.r.gitView(), "objects"), filepath.Join(x.r.shadowRepo(), "objects")}
	alternates = append(alternates, x.r.alternates()...)
	e := folderGitEnv(x.r.gitView(), alternates...)
	if obj != "" {
		e = append(e, "GIT_OBJECT_DIRECTORY="+obj)
	}
	if work != "" {
		e = append(e, "GIT_WORK_TREE="+work)
	}
	if index != "" {
		e = append(e, "GIT_INDEX_FILE="+index)
	}
	return e
}

// git: engine-side git on the folder's git view. WORK != "" runs it where the
// kernel follows no symlink (noSymFollow), OBJ names a private object store,
// INDEX an index file.
func (x *restoreRunner) git(work, obj, index string, args ...string) ([]byte, error) {
	cmd := serviceGit(x.r, x.r.gitView(), args...)
	cmd.Env = x.gitEnv(obj, work, index)
	if work != "" {
		p := noSymFollow(work)
		cmd = sessionCommand(p[0], append(p[1:], append([]string{"git", "-c", "core.hooksPath=" + x.r.EmptyHooks,
			"-c", "core.fsmonitor=false", "-c", "safe.directory=*", "-c", "protocol.allow=never"}, args...)...)...)
		cmd.Env = x.gitEnv(obj, work, index)
	}
	var errb strings.Builder
	cmd.Stderr = &errb
	out, err := cmd.Output()
	if err != nil {
		return nil, fmt.Errorf("git %s failed: %w: %s", strings.Join(args, " "), err, strings.TrimSpace(errb.String()))
	}
	return out, nil
}

// merge: git merge-tree --write-tree (the tree, the conflicted paths).
func (x *restoreRunner) merge(obj, base, ours, theirs string) (string, []string, error) {
	cmd := serviceGit(x.r, x.r.gitView(), "merge-tree", "--write-tree", "--name-only", "--merge-base="+base, ours, theirs)
	cmd.Env = x.gitEnv(obj, "", "")
	var stderr strings.Builder
	cmd.Stderr = &stderr
	out, err := cmd.Output()
	if err != nil {
		var exit interface{ ExitCode() int }
		if !errors.As(err, &exit) || exit.ExitCode() != 1 {
			return "", nil, fmt.Errorf("merge-tree %s %s %s failed: %w: %s", base, ours, theirs, err, strings.TrimSpace(stderr.String()))
		}
	}
	lines := strings.Split(string(out), "\n")
	if len(lines) == 0 || lines[0] == "" {
		return "", nil, fmt.Errorf("merge-tree %s %s %s printed no tree: %s", base, ours, theirs, strings.TrimSpace(stderr.String()))
	}
	var conflicts []string
	for _, line := range lines[1:] {
		if line == "" {
			break
		}
		conflicts = append(conflicts, line)
	}
	slices.Sort(conflicts)
	return strings.TrimSpace(lines[0]), slices.Compact(conflicts), nil
}

// planRestore: steps 1-4 into <plan>.tmp, renamed whole into the plan
// directory (a run killed before the rename left nothing, a refusal wrote
// nothing into the upper). RESTORE mounts no view: the state is the record's.
func (x *restoreRunner) planRestore(s *shadowSnapshot) (*restorePlan, error) {
	tmp := x.planDir + ".tmp"
	if err := os.RemoveAll(tmp); err != nil {
		return nil, err
	}
	obj := filepath.Join(tmp, "objects")
	if err := os.MkdirAll(filepath.Join(obj, "info"), 0700); err != nil {
		return nil, err
	}
	oldBase := x.oldBase
	if oldBase == "" {
		oldBase = s.Base
	}
	head, iTree, wTree := s.Head, s.IndexTree, s.WTree
	headTree, err := x.git("", obj, "", "rev-parse", head+"^{tree}")
	if err != nil {
		return nil, err
	}
	p := &restorePlan{Mode: "restore", HeadBefore: head, Base: x.base, Shadow: s.Commit, ShadowTaken: s.Taken, Modes: s.Modes,
		ITree: iTree, WTree: wTree, HeadConf: []string{}, Conflicts: []string{}, Gitlinks: []string{}}
	if i, err := x.git("", obj, "", "commit-tree", iTree, "-p", head, "-m", "folder rechain: index"); err != nil {
		return nil, err
	} else {
		p.I = gitLine(i)
	}
	if w, err := x.git("", obj, "", "commit-tree", wTree, "-p", head, "-m", "folder rechain: working tree"); err != nil {
		return nil, err
	} else {
		p.W = gitLine(w)
	}
	mTree, headConf, err := x.merge(obj, oldBase, head, x.base)
	if err != nil {
		return nil, err
	}
	m, err := x.git("", obj, "", "commit-tree", mTree, "-p", head, "-p", x.base, "-m", "folder rechain onto "+x.base)
	if err != nil {
		return nil, err
	}
	tTree, conflicts, err := x.merge(obj, gitLine(headTree), gitLine(m), wTree)
	if err != nil {
		return nil, err
	}
	ipTree, _, err := x.merge(obj, gitLine(headTree), gitLine(m), iTree)
	if err != nil {
		return nil, err
	}
	p.Head, p.MTree, p.TTree, p.IndexTree = gitLine(m), mTree, tTree, ipTree
	// Both, as folder_rechain.py:503: head_conflicts is its own field (the
	// conflicts of merging HEAD with the new base) and conflicts is the union
	// with T's. Reporting only the union leaves head_conflicts empty, which the
	// differential harness shows against a restore whose old base differs from
	// the new one.
	p.HeadConf = headConf
	p.Conflicts = append(conflicts, headConf...)
	slices.Sort(p.Conflicts)
	p.Conflicts = slices.Compact(p.Conflicts)
	// What the empty upper must receive: the new base's tree under T.
	baseTree, err := x.git("", obj, "", "rev-parse", x.base+"^{tree}")
	if err != nil {
		return nil, err
	}
	d, err := x.git("", obj, "", "diff-tree", "-r", "-z", "--no-renames", gitLine(baseTree), tTree)
	if err != nil {
		return nil, err
	}
	if p.Entries, err = parseDiff(d); err != nil {
		return nil, err
	}
	// gitlinks: every 160000 entry of T (folder_rechain.py:518 lists T with
	// ls-tree, not the diff), so a submodule the plan does not touch is still
	// reported.
	tree, err := x.git("", obj, "", "ls-tree", "-r", "-z", tTree)
	if err != nil {
		return nil, err
	}
	for _, l := range strings.Split(string(tree), "\x00") {
		if _, q, ok := strings.Cut(l, "\t"); ok && strings.HasPrefix(l, "160000 ") {
			p.Gitlinks = append(p.Gitlinks, q)
		}
	}
	puts := make([]overlayPutEntry, 0, len(p.Entries))
	for _, q := range p.Entries {
		if !strings.Contains(q.OldMode, "160000") && !strings.Contains(q.Mode, "160000") {
			puts = append(puts, overlayPutEntry{Rel: q.Path, WasLink: strings.Contains(q.OldMode, "120000") || strings.Contains(q.Mode, "120000")})
		}
	}
	// Ruling F1: a client symlink step 5 would pass is refused here, before the
	// plan exists, so the restore rolls back and the folder stays as it was.
	if err = checkPuts(x.r.upper(), puts); err != nil {
		return nil, err
	}
	b, err := json.Marshal(p)
	if err != nil {
		return nil, err
	}
	if err = os.WriteFile(filepath.Join(tmp, "plan.json"), b, 0600); err != nil {
		return nil, err
	}
	return p, os.Rename(tmp, x.planDir)
}

// applyRestore: steps 5-6 from the plan; idempotent, so a killed apply is
// finished by running it again.
func (x *restoreRunner) applyRestore(p *restorePlan) (map[string]any, error) {
	if err := emptyDir(x.r.work()); err != nil {
		return nil, err
	}
	obj := filepath.Join(x.planDir, "objects")
	written, deleted, skipped := []string{}, []string{}, []string{}
	for n, e := range p.Entries {
		if strings.Contains(e.OldMode, "160000") || strings.Contains(e.Mode, "160000") {
			skipped = append(skipped, e.Path) // a submodule's checkout comes from the lower
			continue
		}
		wasLink := strings.Contains(e.OldMode, "120000") || strings.Contains(e.Mode, "120000")
		var err error
		if e.Status == "D" {
			err = overlayPut(x.r.upper(), x.r.Lowers, e.Path, "absent", nil, 0, wasLink)
			deleted = append(deleted, e.Path)
		} else {
			data, gerr := x.git("", obj, "", "cat-file", "blob", e.Blob)
			if gerr != nil {
				return nil, gerr
			}
			kind, mode := "file", uint32(0644)
			if e.Mode == "120000" {
				kind = "symlink"
			} else if e.Mode == "100755" {
				mode = 0755
			}
			err = overlayPut(x.r.upper(), x.r.Lowers, e.Path, kind, data, mode, wasLink)
			written = append(written, e.Path)
		}
		if err != nil {
			return nil, err
		}
		if n == len(p.Entries)/2 {
			killPoint("folder-applying")
		}
	}
	// The exact permission bits the shadow recorded (a tree keeps only 644/755).
	paths := make([]string, 0, len(p.Modes))
	for q := range p.Modes {
		paths = append(paths, q)
	}
	slices.Sort(paths)
	for _, q := range paths {
		mode, err := strconv.ParseUint(p.Modes[q], 8, 32)
		if err != nil {
			return nil, fmt.Errorf("the plan's mode %q of %s: %w", p.Modes[q], q, err)
		}
		if err := chmodShown(x.r.upper(), x.r.Lowers, q, uint32(mode)); err != nil {
			return nil, err
		}
	}
	// The new commits and blobs into the folder's repository (the agent's git
	// needs them); restore reads no ignored files (the Python's
	// `ignored = [] if restore`), so no mount is needed for step 6.
	if err := copyObjects(obj, filepath.Join(x.r.gitView(), "objects")); err != nil {
		return nil, err
	}
	if _, err := x.git("", "", "", "update-ref", "--no-deref", "-m", "folder restore onto "+x.base, "HEAD", p.Head); err != nil {
		return nil, err
	}
	if _, err := x.git("", "", "", "read-tree", p.IndexTree); err != nil {
		return nil, err
	}
	killPoint("folder-written")
	files, err := upperFiles(x.r.upper())
	if err != nil {
		return nil, err
	}
	now := unix.NsecToTimespec(time.Now().UnixNano())
	touched := []string{}
	for _, q := range files {
		fd, name, err := openParentNoFollow(x.r.upper(), q, 0)
		if err != nil {
			return nil, err
		}
		err = unix.UtimesNanoAt(fd, name, []unix.Timespec{now, now}, unix.AT_SYMLINK_NOFOLLOW)
		unix.Close(fd)
		if err != nil {
			return nil, err
		}
		touched = append(touched, q)
	}
	killPoint("folder-applied")
	return map[string]any{
		"mode": "restore", "head_before": p.HeadBefore, "base": p.Base, "shadow": p.Shadow, "shadow_taken": p.ShadowTaken,
		"modes": p.Modes, "I": p.I, "I_tree": p.ITree, "W": p.W, "W_tree": p.WTree, "M_tree": p.MTree,
		"head_conflicts": rechainList(p.HeadConf), "conflicts": rechainList(p.Conflicts), "head": p.Head,
		"T_tree": p.TTree, "index_tree": p.IndexTree, "gitlinks": rechainList(p.Gitlinks),
		"written": rechainList(written), "deleted": rechainList(deleted), "skipped_gitlinks": rechainList(skipped),
		"deleted_build_outputs": []string{}, "deleted_build_bytes": 0, "dropped_same_as_new_lower": []string{},
		"touched": rechainList(touched),
	}, nil
}

// runRestoreGo: the restore job in Go, the Python's main() for the mode. The
// refusal (a shadow the restore cannot use) is the job's stderr line and exit
// 3; everything else is the job's failure, as the report's absence is.
func runRestoreGo(r *folderRecord, fov string, oldBase string, out io.Writer) error {
	return runRestoreGoWith(r, fov, oldBase, out, os.Stderr)
}

// runRestoreGoWith is runRestoreGo with the refusal's line (the Python's
// stderr, exit 3 and 2) written to ERROUT.
func runRestoreGoWith(r *folderRecord, fov, oldBase string, out, errOut io.Writer) error {
	x := &restoreRunner{r: r, fov: fov, oldBase: oldBase, base: r.Pending.Base, scratch: r.scratch(),
		planDir: filepath.Join(r.Store, "rechain-plan")}
	unmountQuietly(filepath.Join(x.scratch, "view"))
	unmountQuietly(filepath.Join(x.scratch, "mnt"))
	if err := os.RemoveAll(x.scratch); err != nil {
		return err
	}
	if err := os.MkdirAll(x.scratch, 0700); err != nil {
		return err
	}
	// The shadow record is read before the git view: buildFolderGitView
	// ensures the shadow repository exists (it is the view's object store),
	// and a folder that lost its store before its first shadow has none —
	// the Python reads the ref first for the same reason.
	var p restorePlan
	resumed := fileExists(filepath.Join(x.planDir, "plan.json"))
	if resumed {
		b, err := os.ReadFile(filepath.Join(x.planDir, "plan.json"))
		if err != nil {
			return err
		}
		if err := json.Unmarshal(b, &p); err != nil {
			return err
		}
	}
	var s *shadowSnapshot
	if !resumed {
		var err error
		if s, err = readRestoreShadow(r); err != nil {
			var refusal *restoreRefusal
			if errors.As(err, &refusal) {
				fmt.Fprintf(errOut, "folder_rechain: %s\n", refusal.reason)
				return exitStatus(3)
			}
			return err
		}
	}
	if _, err := buildFolderGitView(r); err != nil {
		return err
	}
	if !resumed {
		q, err := x.planRestore(s)
		if err != nil {
			if refused := refusedError(err); refused != "" {
				fmt.Fprintf(errOut, "folder_rechain: %s\n", refused)
				return exitStatus(2)
			}
			return err
		}
		p = *q
	}
	killPoint("folder-planned")
	rep, err := x.applyRestore(&p)
	if err != nil {
		if refused := refusedError(err); refused != "" {
			fmt.Fprintf(os.Stderr, "folder_rechain: %s; a service-side write never follows a link the client placed (ruling F1)\n", refused)
			return exitStatus(2)
		}
		return err
	}
	rep["resumed"] = resumed
	if err := json.NewEncoder(out).Encode(rep); err != nil {
		return err
	}
	if err := keepPlanObjects(r); err != nil {
		return err
	}
	return syncBackFolderGitView(r, r.gitView())
}

// refusedError: the F1 refusal's text when ERR is one (a symlink the client
// placed on a path the plan writes), "" otherwise. The sentence is the
// Python's (folder_safepath.Refused), not refusedPathError's "operation": the
// restore's stderr is compared with the script's.
func refusedError(err error) string {
	var ref *refusedPathError
	if errors.As(err, &ref) {
		return fmt.Sprintf("refused %s: %s; a service-side write never follows a link the client placed (ruling F1)", ref.Path, ref.Why)
	}
	return ""
}

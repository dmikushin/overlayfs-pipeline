package engine

// The git state of a folder that a tree shadow cannot hold: what the shadow job
// stores beside the working tree's shadow and what the reaper reads as work
// (design/one-folder.md A5; ruling F4).
//
// Work (any one keeps the folder from the reaper), as the shadow's "clean"
// (index and working tree equal HEAD) cannot see it: a stash entry; an edit
// hidden by assume-unchanged or skip-worktree; an operation in progress; a
// note (refs/notes/*); a commit that HEAD, a branch, a tag or HEAD's reflog
// reaches and the published line does not (the shadow repository is removed
// with the folder, so only the published line is durable); per checked-out
// submodule: a repository missing, a HEAD other than the recorded gitlink, a
// changed or untracked file, a stash, a note.
//
// folderGitState stores the state in the shadow repository under
// refs/overlayfs-pipeline/gitstate/<id>: a commit whose tree holds the hidden
// edits and whose parents are every stash entry, every commit of HEAD's
// reflog, the notes refs' tips and each submodule's HEAD and working tree; its
// message records which parent is what. Objects go into one new pack, those
// of the published line and of the previous state left out.
//
// Every repository is read through the folder's git view, never the
// repository the client writes (ruling F3), and every object the state names
// must be in the service's repositories: otherwise the folder waits for its
// next request, whose pack delivers them (ruling F8).

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"reflect"
	"strings"
)

var gitStateBusy = []string{"MERGE_HEAD", "rebase-merge", "rebase-apply", "CHERRY_PICK_HEAD", "REVERT_HEAD", "BISECT_LOG", "sequencer"}

const rechainSubject = "folder rechain onto "

type gitStateRepo struct {
	r                     *folderRecord
	gitdir, work, objects string
	alternates            []string
}
type gitStateEdit struct {
	path, mode string
	data       []byte
}
type gitStateParent struct {
	OID  string `json:"oid"`
	Role string `json:"role"`
}
type gitStateRecord struct {
	Folder  string           `json:"folder"`
	Head    string           `json:"head"`
	Parents []gitStateParent `json:"parents"`
	Work    []string         `json:"work"`
}
type gitStateReport struct {
	Work      []string `json:"work"`
	Commit    string   `json:"commit"`
	Waiting   string   `json:"waiting,omitempty"`
	Unchanged bool     `json:"unchanged"`
}

func (x *gitStateRepo) env(index string) []string {
	e := folderGitEnv(x.gitdir, x.alternates...)
	e = append(e, "GIT_OBJECT_DIRECTORY="+x.objects, "GIT_NO_LAZY_FETCH=1", "GIT_NO_REPLACE_OBJECTS=1")
	if x.work != "" {
		e = append(e, "GIT_WORK_TREE="+x.work)
	}
	if index != "" {
		e = append(e, "GIT_INDEX_FILE="+index)
	}
	return e
}
func (x *gitStateRepo) git(input []byte, index string, args ...string) (string, error) {
	c := serviceGit(x.r, x.gitdir, args...)
	c.Env = x.env(index)
	c.Stdin = bytes.NewReader(input)
	var stderr bytes.Buffer
	c.Stderr = &stderr
	out, err := c.Output()
	if err != nil {
		return "", fmt.Errorf("folder %s: git %s: %w: %s", x.r.ID, strings.Join(args, " "), err, strings.TrimSpace(stderr.String()))
	}
	return strings.TrimSpace(string(out)), nil
}
func (x *gitStateRepo) optional(args ...string) string { q, _ := x.git(nil, "", args...); return q }
func (x *gitStateRepo) rev(spec string) string {
	return x.optional("rev-parse", "--verify", "-q", spec)
}
func (x *gitStateRepo) stash() []string {
	return uniqueStrings(append(strings.Fields(x.optional("reflog", "show", "--format=%H", "refs/stash", "--")), x.rev("refs/stash")))
}
func (x *gitStateRepo) notes() []string {
	return strings.Fields(x.optional("for-each-ref", "--format=%(objectname)", "refs/notes"))
}
func uniqueStrings(in []string) []string {
	var out []string
	seen := map[string]bool{}
	for _, q := range in {
		if q != "" && !seen[q] {
			seen[q] = true
			out = append(out, q)
		}
	}
	return out
}

// gitStateHidden: the index entries flagged assume-unchanged or skip-worktree
// whose file in the view differs from the entry (prefix names a submodule's
// directory of the view).
func gitStateHidden(r *gitStateRepo, view, prefix string) ([]gitStateEdit, error) {
	stage := map[string][]string{}
	listed, err := r.git(nil, "", "ls-files", "-s", "-z")
	if err != nil {
		return nil, err
	}
	for _, q := range strings.Split(listed, "\x00") {
		if meta, path, ok := strings.Cut(q, "\t"); ok {
			stage[path] = strings.Fields(meta)
		}
	}
	flags, err := r.git(nil, "", "ls-files", "-v", "-z")
	if err != nil {
		return nil, err
	}
	var out []gitStateEdit
	for _, q := range strings.Split(flags, "\x00") {
		if len(q) <= 2 || (q[0] >= 'A' && q[0] <= 'Z' && q[0] != 'S') {
			continue
		}
		path := q[2:]
		ent := stage[path]
		if len(ent) < 2 {
			continue
		}
		full := path
		if prefix != "" {
			full = filepath.Join(prefix, path)
		}
		data, e := readFileNoFollow(view, full)
		if errors.Is(e, os.ErrNotExist) {
			continue
		}
		if e != nil {
			return nil, e
		}
		oid, e := r.git(data, "", "hash-object", "--no-filters", "--stdin")
		if e != nil {
			return nil, e
		}
		if oid != ent[1] {
			out = append(out, gitStateEdit{full, ent[0], data})
		}
	}
	return out, nil
}

// gitStateMissing: the objects TIPS name that the service's repositories lack
// (ruling F8: the view's objects borrow only from the shadow repository and
// the canonical objects).
func gitStateMissing(r *gitStateRepo, tips []string, published string) []string {
	tips = uniqueStrings(tips)
	if len(tips) == 0 {
		return nil
	}
	out, err := r.git([]byte(strings.Join(tips, "\n")+"\n"), "", "cat-file", "--batch-check")
	if err != nil {
		return tips
	}
	var missing []string
	for _, q := range strings.Split(out, "\n") {
		if strings.HasSuffix(q, " missing") {
			missing = append(missing, strings.Fields(q)[0])
		}
	}
	if len(missing) > 0 {
		return missing
	}
	in := append([]string{}, tips...)
	if published != "" {
		in = append(in, "^"+published)
	}
	out, err = r.git([]byte(strings.Join(in, "\n")+"\n"), "", "rev-list", "--objects", "--missing=print", "--stdin")
	if err != nil {
		return []string{"(rev-list: " + err.Error() + ")"}
	}
	for _, q := range strings.Split(out, "\n") {
		if strings.HasPrefix(q, "?") {
			missing = append(missing, q[1:])
		}
	}
	return missing
}

// gitStateWaiting: the report's waiting reason for WHAT: the folder waits for
// its next request, whose pack delivers the objects (ruling F8).
func gitStateWaiting(what string) string {
	return what + ": not in the service's repositories (the shadow repository, the canonical objects); the engine does not read the client's object store, so the folder waits for its next request, whose pack delivers them (ruling F8)"
}

// gitStatePatchIDs: the patch-id of each of COMMITS (patch-id --verbatim: a
// whitespace change is a different program, ruling F9 amendment N2).
func gitStatePatchIDs(r *gitStateRepo, commits []string) map[string]bool {
	if len(commits) == 0 {
		return nil
	}
	diff, err := r.git([]byte(strings.Join(commits, "\n")+"\n"), "", "diff-tree", "-p", "--no-renames", "--stdin")
	if err != nil {
		return nil
	}
	out, err := r.git([]byte(diff), "", "patch-id", "--verbatim")
	if err != nil {
		return nil
	}
	ids := map[string]bool{}
	for _, line := range strings.Split(out, "\n") {
		if f := strings.Fields(line); len(f) == 2 {
			ids[f[0]] = true
		}
	}
	return ids
}

// gitStateLanded: COMMIT counts as landed when it is patch-equivalent to a
// commit of the published line, or when the published tip holds its change
// (ruling F9).
func gitStateLanded(r *gitStateRepo, commit, published, publishedTree string, publishedIDs map[string]bool) bool {
	for id := range gitStatePatchIDs(r, []string{commit}) {
		if publishedIDs[id] {
			return true
		}
	}
	parent := r.rev(commit + "^1")
	if parent == "" || publishedTree == "" {
		return false
	}
	out, err := r.git(nil, "", "merge-tree", "--write-tree", "--merge-base="+parent, published, commit)
	return err == nil && strings.Split(out, "\n")[0] == publishedTree
}

// gitStateOwn: the first commit TIPS reach that the published line does not
// and that is the folder's own work, or "". A rechain's merge (subject
// rechainSubject, parents H and N) whose tree is N's tree and whose H is not
// the folder's own adds nothing of the folder's: the engine recreates it. A
// commit that landed is not the folder's own work either (gitStateLanded).
func gitStateOwn(r *gitStateRepo, tips []string, published string) string {
	if len(tips) == 0 {
		return ""
	}
	in := append([]string{}, tips...)
	if published != "" {
		in = append(in, "^"+published)
	}
	out, err := r.git([]byte(strings.Join(in, "\n")+"\n"), "", "rev-list", "--reverse", "--topo-order", "--format=%T %P%n%s", "--stdin")
	if err != nil {
		return "?"
	}
	lines := strings.Split(out, "\n")
	own := map[string]bool{}
	publishedTree := r.rev(published + "^{tree}")
	var publishedIDs map[string]bool
	for i := 0; i+2 < len(lines); i += 3 {
		h := strings.Fields(lines[i])
		meta := strings.Fields(lines[i+1])
		if len(h) < 2 || len(meta) < 1 {
			continue
		}
		oid := h[1]
		recreate := strings.HasPrefix(lines[i+2], rechainSubject) && len(meta) == 3 && !own[meta[1]] && r.rev(meta[2]+"^{tree}") == meta[0]
		if recreate {
			continue
		}
		if published != "" {
			if publishedIDs == nil {
				// The published line's commits the folder's tips do not reach
				// (back to their merge bases).
				side, _ := r.git([]byte(strings.Join(append([]string{published}, func() []string {
					q := []string{}
					for _, t := range tips {
						q = append(q, "^"+t)
					}
					return q
				}()...), "\n")+"\n"), "", "rev-list", "--no-merges", "--stdin")
				publishedIDs = gitStatePatchIDs(r, strings.Fields(side))
			}
			if gitStateLanded(r, oid, published, publishedTree, publishedIDs) {
				continue
			}
		}
		own[oid] = true
		return oid
	}
	return ""
}

// gitStateSubmodules: each checked-out submodule of the view, read in its
// repository <git view>/modules/<path> with that directory of the view as its
// work tree: its stashes and notes as parents, and as work a missing
// repository, a HEAD other than the gitlink, a changed or untracked file, a
// stash, a note, an operation in progress and the hidden edits. A submodule's
// objects come only from the lowers' copies and the shadow repository (ruling
// F8): a commit the service has not got counts as work, it is not read in
// place.
func gitStateSubmodules(top *gitStateRepo, view string, parents *[]gitStateParent, work *[]string) error {
	listed, err := top.git(nil, "", "ls-files", "-s", "-z")
	if err != nil {
		return err
	}
	for _, line := range strings.Split(listed, "\x00") {
		if !strings.HasPrefix(line, "160000 ") {
			continue
		}
		meta, path, ok := strings.Cut(line, "\t")
		if !ok {
			continue
		}
		f := strings.Fields(meta)
		if len(f) < 2 {
			continue
		}
		gitlink := f[1]
		if _, err := os.Lstat(filepath.Join(view, path, ".git")); errors.Is(err, os.ErrNotExist) {
			continue
		}
		gd := filepath.Join(top.gitdir, "modules", path)
		if _, err := os.Stat(filepath.Join(gd, "HEAD")); err != nil {
			*work = append(*work, "the submodule "+path+" is checked out but its repository is not in the folder's")
			continue
		}
		sub := &gitStateRepo{top.r, gd, filepath.Join(view, path), top.objects, append([]string{filepath.Join(gd, "objects")}, top.alternates...)}
		head := sub.rev("HEAD^{commit}")
		if head != gitlink {
			*work = append(*work, "the submodule "+path+" is at "+gitStateFirstN(head, 12)+", not at its recorded "+gitStateFirstN(gitlink, 12))
		}
		status := sub.optional("status", "--porcelain", "--untracked-files=all", "--ignore-submodules=all")
		if status != "" {
			*work = append(*work, fmt.Sprintf("%d changed or untracked paths in the submodule %s", len(strings.Split(status, "\n")), path))
		}
		for _, oid := range sub.stash() {
			*parents = append(*parents, gitStateParent{oid, "stash:" + path})
		}
		if len(sub.stash()) > 0 {
			*work = append(*work, "a stash in the submodule "+path)
		}
		if len(sub.notes()) > 0 {
			*work = append(*work, "notes in the submodule "+path)
		}
		for _, n := range gitStateBusy {
			if _, e := os.Lstat(filepath.Join(gd, n)); e == nil {
				*work = append(*work, "an operation in progress in the submodule "+path+" ("+n+")")
			}
		}
		edits, e := gitStateHidden(sub, view, path)
		if e != nil {
			return e
		}
		if len(edits) > 0 {
			*work = append(*work, fmt.Sprintf("%d hidden edits in the submodule %s", len(edits), path))
		}
	}
	return nil
}

// gitStateFirstN: the first N bytes of S, for naming an object id in a reason.
func gitStateFirstN(s string, n int) string {
	if len(s) > n {
		return s[:n]
	}
	return s
}

// gitStatePack: the state's objects into one new pack of the shadow
// repository, those of the published line (PUBLISHED) and of the previous
// state (PREV) left out: an object both hold would count twice against the
// cap.
func gitStatePack(r *folderRecord, shadow, objects, commit, published, prev string, alternates []string) error {
	if err := os.MkdirAll(filepath.Join(shadow, "objects", "pack"), 0700); err != nil {
		return err
	}
	revs := commit + "\n"
	for _, q := range []string{published, prev} {
		if q != "" {
			revs += "^" + q + "\n"
		}
	}
	c := serviceGit(r, shadow, "-c", "core.fsync=all", "-c", "core.fsyncMethod=fsync", "pack-objects", "--revs", "--honor-pack-keep", "-q", filepath.Join(shadow, "objects", "pack", "pack"))
	c.Env = append(folderGitEnv(shadow, append([]string{objects}, alternates...)...), "GIT_OBJECT_DIRECTORY="+filepath.Join(shadow, "objects"))
	c.Stdin = strings.NewReader(revs)
	return c.Run()
}

// folderGitState reads the folder's git state for its shadow job and reaper
// (folderShadowJob). It runs on the folder's git view and a private read-only
// view of the tree (lowerdir = upper:lowers, the .git mask above it). Waiting
// is set when an object the state names is in neither the view, the shadow
// repository nor the canonical objects (ruling F8); otherwise Commit is the
// state's commit in the shadow repository, unchanged when the state is equal
// to the previous one.
func folderGitState(r *folderRecord, fov string) (gitStateReport, error) {
	var report gitStateReport
	scratch := r.scratch() + "-gitstate"
	view := filepath.Join(scratch, "view")
	unmountQuietly(view)
	if err := os.RemoveAll(scratch); err != nil {
		return report, err
	}
	if err := os.MkdirAll(filepath.Join(scratch, "objects", "info"), 0700); err != nil {
		return report, err
	}
	if err := os.MkdirAll(view, 0700); err != nil {
		return report, err
	}
	defer os.RemoveAll(scratch)
	defer unmountQuietly(view)
	if _, err := buildFolderGitView(r); err != nil {
		return report, err
	}
	mask, err := overlayGitfileMask(r.upper(), r.gitView(), scratch, r.BuildDirs)
	if err != nil {
		return report, err
	}
	lowers := append([]string{r.upper()}, r.Lowers...)
	if mask != "" {
		lowers = append([]string{mask}, lowers...)
	}
	if err = (&rechainRunner{r: r, fov: fov}).mount(view, strings.Join(lowers, ":"), false); err != nil {
		return report, err
	}
	shadow := r.shadowRepo()
	objects := filepath.Join(scratch, "objects")
	alts := append([]string{filepath.Join(r.gitView(), "objects"), filepath.Join(shadow, "objects"), filepath.Join(r.Git.Canonical, "objects")}, r.alternates()[1:]...)
	top := &gitStateRepo{r, r.gitView(), view, objects, alts}
	ref := "refs/overlayfs-pipeline/gitstate/" + r.ID
	tips := append([]string{top.rev("HEAD"), top.rev("refs/stash")}, top.stash()...)
	tips = append(tips, strings.Fields(top.optional("reflog", "show", "--format=%H", "HEAD", "--"))...)
	tips = append(tips, top.notes()...)
	if missing := gitStateMissing(top, tips, r.Pending.Base); len(missing) > 0 {
		report.Waiting = gitStateWaiting("objects of HEAD, its reflog, the branches, tags, notes or stash (" + strings.Join(missing[:min(3, len(missing))], ", ") + ")")
		return report, nil
	}
	head := top.rev("HEAD^{commit}")
	parents, work := []gitStateParent{}, []string{}
	for _, oid := range top.stash() {
		parents = append(parents, gitStateParent{oid, "stash"})
	}
	if n := len(top.stash()); n > 0 {
		work = append(work, fmt.Sprintf("%d stash entries", n))
	}
	var busy []string
	for _, n := range gitStateBusy {
		if _, e := os.Lstat(filepath.Join(r.gitView(), n)); e == nil {
			busy = append(busy, n)
		}
	}
	if len(busy) > 0 {
		work = append(work, "an operation in progress ("+strings.Join(busy, ", ")+")")
	}
	if notes := top.notes(); len(notes) > 0 {
		work = append(work, "notes (refs/notes)")
		for _, oid := range notes {
			parents = append(parents, gitStateParent{oid, "notes"})
		}
	}
	edits, err := gitStateHidden(top, view, "")
	if err != nil {
		return report, err
	}
	if len(edits) > 0 {
		names := []string{}
		for _, e := range edits {
			names = append(names, e.path)
		}
		work = append(work, fmt.Sprintf("%d edits hidden by assume-unchanged or skip-worktree, e.g. %v", len(edits), names[:min(3, len(names))]))
	}
	reflog := strings.Fields(top.optional("reflog", "show", "--format=%H", "HEAD", "--"))
	for _, oid := range reflog {
		if oid != head {
			parents = append(parents, gitStateParent{oid, "reflog"})
		}
	}
	ownTips := append([]string{head}, strings.Fields(top.optional("for-each-ref", "--format=%(objectname)", "refs/heads", "refs/tags"))...)
	ownTips = append(ownTips, reflog...)
	if mine := gitStateOwn(top, uniqueStrings(ownTips), r.Pending.Base); mine != "" {
		work = append(work, "commit "+mine[:min(12, len(mine))]+" is not on the published line (HEAD, a branch, a tag or HEAD's reflog reaches it)")
	}
	if err := gitStateSubmodules(top, view, &parents, &work); err != nil {
		return report, err
	}
	idx := filepath.Join(scratch, "index-edits")
	for _, e := range edits {
		oid, x := top.git(e.data, "", "hash-object", "-w", "--no-filters", "--stdin")
		if x != nil {
			return report, x
		}
		if _, x = top.git(nil, idx, "update-index", "--add", "--cacheinfo", e.mode+","+oid+","+e.path); x != nil {
			return report, x
		}
	}
	tree := ""
	if len(edits) > 0 {
		tree, err = top.git(nil, idx, "write-tree")
	} else {
		tree, err = top.git(nil, "", "mktree")
	}
	if err != nil {
		return report, err
	}
	sg := &gitStateRepo{r, shadow, "", objects, alts}
	rec := gitStateRecord{r.ID, head, parents, work}
	prev := sg.rev(ref)
	if prev != "" {
		body := sg.optional("cat-file", "commit", prev)
		var old gitStateRecord
		if p := strings.Index(body, "\n\n"); p >= 0 && json.Unmarshal([]byte(body[p+2:]), &old) == nil && reflect.DeepEqual(old, rec) && sg.rev(prev+"^{tree}") == tree {
			return gitStateReport{Work: work, Commit: prev, Unchanged: true}, nil
		}
	}
	body, _ := json.Marshal(rec)
	args := []string{"commit-tree", tree}
	for _, p := range parents {
		args = append(args, "-p", p.OID)
	}
	commit, err := sg.git(append(body, '\n'), "", args...)
	if err != nil {
		return report, err
	}
	if err = gitStatePack(r, shadow, objects, commit, r.Pending.Base, prev, alts); err != nil {
		return report, err
	}
	args = []string{"-c", "core.fsync=all", "update-ref", "-m", "gitstate", ref, commit}
	if prev != "" {
		args = append(args, prev)
	}
	if _, err = sg.git(nil, "", args...); err != nil {
		return report, err
	}
	return gitStateReport{Work: work, Commit: commit}, nil
}

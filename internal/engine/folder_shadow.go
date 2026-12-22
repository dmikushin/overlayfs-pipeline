package engine

// Folders over time and after a loss (A4, A5, C4, D1; slice S5).
//
//   - Shadow: the folder's state (HEAD, index, working tree with untracked
//     files and exact permission bits, branches and tags) as git objects in
//     the folder's PRIVATE shadow repository <private>/<project>/shadows/<id>.git
//     under refs/overlayfs-pipeline/shadow/<id> (folder_rechain_go.go:runShadowGo,
//     shadow). Not in the folder's own repository: that one is the upper of the
//     agent's git mount, and the fork's protect= guards only names directly
//     below its root, so the agent could delete a ref or an object file there.
//     Taken by the service's folder pass (`folder -op tick`, every 60 s, only
//     when the upper or the repository changed) and at release.
//   - Lost-store restore: a folder whose store or lowers are gone is rebuilt on
//     the published tip by the D1 merge with its shadow as the working tree
//     (--mode restore); a folder without a readable shadow is marked lost with
//     the reason and is not recreated.
//   - Reaper (R3 for folders, A5): an idle folder is removed only when its
//     shadow, taken on the stopped upper, shows it clean (index and working
//     tree equal HEAD) and no ignored file of the upper counts as work.
//   - Space: the folder's charged bytes (its upper; the trash is a separate
//     directory) go to the daemon's ledger, which books the rest of the cap.

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"time"

	"golang.org/x/sys/unix"
)

const shadowRefPrefix = "refs/overlayfs-pipeline/shadow/"

// shadowHeadRef + <id>: the folder's HEAD as of its last shadow, in its
// shadow repository: the refs the fork's trash classifier checks a removed
// file's content against (folderClassifierOptions).
const shadowHeadRef = "refs/overlayfs-pipeline/head/"

// folderTickPeriod: how often the daemon runs the folder pass (shadows,
// lost-store restore, reaper, ledger).
const folderTickPeriod = 60 * time.Second

type folderShadow struct {
	Commit string `json:"commit"`
	// Taken: when the commit was written; Checked: when it was last
	// confirmed equal to the folder's state.
	Taken   string `json:"taken"`
	Checked string `json:"checked"`
	// Stamp: the newest change (ns) in the upper and the repository when the
	// shadow was checked; a pass skips a folder whose stamp did not move.
	Stamp       int64    `json:"stamp"`
	Clean       bool     `json:"clean"`
	IgnoredWork []string `json:"ignored_work,omitempty"`
	// GitWork: the git state that is work beyond the working tree
	// (folderGitState: stash, hidden edits, an operation in progress,
	// notes, commits off the published line, submodules); GitState: its
	// commit in the shadow repository (refs/overlayfs-pipeline/gitstate/<id>).
	GitWork  []string `json:"git_work,omitempty"`
	GitState string   `json:"gitstate,omitempty"`
	// Bytes: the shadow repository's size after the shadow.
	Bytes uint64 `json:"bytes,omitempty"`
}

type folderLost struct {
	At     string `json:"at"`
	Reason string `json:"reason"`
	// Store is why the folder was found lost (its store or a lower gone).
	Store string `json:"store"`
}

type folderRestored struct {
	At          string   `json:"at"`
	Shadow      string   `json:"shadow"`
	ShadowTaken string   `json:"shadow_taken"`
	OldBase     string   `json:"old_base"`
	Base        string   `json:"base"`
	Head        string   `json:"head"`
	Written     int      `json:"written"`
	Conflicts   []string `json:"conflicts,omitempty"`
	Kept        []string `json:"kept"`
	Lost        []string `json:"lost"`
}

// shadowRepo: <private>/<project>/shadows/<id>.git (Repo is
// <private>/<project>/folders/<id>.git).
func (r *folderRecord) shadowRepo() string {
	if r.Git == nil {
		return "" // a kind with no repository (overlay) has no shadow either
	}
	return filepath.Join(filepath.Dir(filepath.Dir(r.Git.Repo)), "shadows", r.ID+".git")
}

// folderWorkRules: the build paths and ignored-work globs a folder records;
// a path with ',' or ':' cannot be passed in the fork's options.
func (p *project) folderWorkRules() ([]string, []string, error) {
	build := p.folderBuildPaths()
	var globs []string
	if f := p.file.Folder; f != nil {
		globs = f.IgnoredWork
	}
	for _, s := range append(slices.Clone(build), globs...) {
		if strings.ContainsAny(s, ",:") {
			return nil, nil, usageError{fmt.Errorf("project %s: folder build path or ignored_work glob %q contains ',' or ':'", p.name, s)}
		}
	}
	return build, globs, nil
}

// folderLostReason: why the folder's store is gone ("" when it is not).
func folderLostReason(r *folderRecord) string {
	if _, err := os.Stat(r.upper()); err != nil {
		return fmt.Sprintf("its upper %s is gone (%v)", r.upper(), err)
	}
	for _, l := range r.Lowers {
		if _, err := os.Stat(l); err != nil {
			return fmt.Sprintf("its lower %s is gone (%v)", l, err)
		}
	}
	return ""
}

// folderStamp: the newest mtime or ctime (ns) in the upper and in the
// repository's HEAD, index, refs and packed-refs.
func folderStamp(r *folderRecord) int64 {
	var newest int64
	note := func(path string) {
		var st unix.Stat_t
		if unix.Lstat(path, &st) == nil {
			newest = max(newest, st.Mtim.Nano(), st.Ctim.Nano())
		}
	}
	walk := func(root string) {
		_ = filepath.WalkDir(root, func(path string, d fs.DirEntry, err error) error {
			if err == nil {
				note(path)
			}
			return nil
		})
	}
	walk(r.upper())
	if r.Git == nil || r.Git.Repo == "" {
		// A folder without a repository (the overlay kind): its work is its
		// upper and nothing else; the git paths below belong to a repository it
		// does not have.
		return newest
	}
	for _, name := range []string{"HEAD", "index", "packed-refs"} {
		note(filepath.Join(r.Git.Repo, name))
	}
	// A pack the client delivered over the channel (keepClientPack): a job
	// waiting for objects (ruling F8) is retried.
	note(filepath.Join(r.shadowRepo(), deliveredMarker))
	walk(filepath.Join(r.Git.Repo, "refs"))
	return newest
}

// upperBytes: the bytes the folder's upper holds (allocated blocks, each
// inode once); the trash is a separate directory and is not counted.
func upperBytes(r *folderRecord) uint64 {
	var total uint64
	seen := map[uint64]bool{}
	_ = filepath.WalkDir(r.upper(), func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return nil
		}
		var st unix.Stat_t
		if unix.Lstat(path, &st) != nil || seen[st.Ino] {
			return nil
		}
		seen[st.Ino] = true
		total += uint64(st.Blocks) * 512
		return nil
	})
	return total
}

// takeFolderShadow runs the shadow job (the folder's lock held) and records
// the result; it returns the job's report.
func takeFolderShadow(ctx context.Context, cfg *Config, r *folderRecord) (map[string]any, error) {
	if r.Git == nil || r.Git.Repo == "" {
		return nil, fmt.Errorf("folder %s has no repository of its own (created before S3, or a kind without one); no shadow", r.ID)
	}
	published, err := gitOutput(r.Git.Canonical, "rev-parse", "--verify", "-q", publishedRef+"^{commit}")
	if err != nil {
		published = ""
	}
	stamp := folderStamp(r)
	if err := sanitizeFolderRepo(r.Git.Repo, r.Git.EmptyHooks); err != nil {
		return nil, err
	}
	var report map[string]any
	err = folderJob(ctx, cfg, r, &folderPending{Op: "shadow", Base: published}, &report)
	r.Pending = nil
	if err != nil {
		_ = saveFolder(cfg, r)
		return nil, err
	}
	if ref, ok := report["refused"].(map[string]any); ok {
		size, _ := ref["bytes"].(float64)
		r.Git.ShadowRefused = &folderShadowRefused{At: time.Now().UTC().Format(time.RFC3339), Bytes: uint64(size), Cap: r.shadowCap(),
			Reason: fmt.Sprintf("the shadow repository %s would hold %d bytes, above its cap of %d (the folder's max_upper_bytes)", r.shadowRepo(), uint64(size), r.shadowCap())}
		if err := saveFolder(cfg, r); err != nil {
			return nil, err
		}
		logger.Error("folder shadow refused: over the shadow cap; the folder is not reapable", "folder", r.ID, "project", r.Project,
			"owner_uid", r.OwnerUID, "bytes", uint64(size), "cap", r.shadowCap(), "repo", r.shadowRepo())
		return nil, fmt.Errorf("folder %s: shadow refused: %s; the folder is not reapable until a shadow fits", r.ID, r.Git.ShadowRefused.Reason)
	}
	r.Git.ShadowRefused = nil
	if why, _ := report["waiting"].(string); why != "" {
		// Ruling F8: the state names objects the service does not have; the
		// last shadow stays, the folder waits for its next request.
		if r.Git.Waiting == nil || r.Git.Waiting.Reason != why {
			logger.Warn("folder shadow waits for the folder's next request: objects the client has not delivered", "folder", r.ID,
				"project", r.Project, "owner_uid", r.OwnerUID, "reason", why)
		}
		r.Git.Waiting = &folderWaiting{At: time.Now().UTC().Format(time.RFC3339), Reason: why, Stamp: stamp}
		if err := saveFolder(cfg, r); err != nil {
			return nil, err
		}
		return report, nil
	}
	r.Git.Waiting = nil
	commit, _ := report["commit"].(string)
	taken, _ := report["taken"].(string)
	clean, _ := report["clean"].(bool)
	size, _ := report["shadow_bytes"].(float64)
	r.Git.Shadow = &folderShadow{Commit: commit, Taken: taken, Checked: time.Now().UTC().Format(time.RFC3339), Stamp: stamp,
		Clean: clean, IgnoredWork: jsonStrings(report["ignored_work"]), GitWork: jsonStrings(report["git_work"]),
		GitState: stringOf(report["gitstate"]), Bytes: uint64(size)}
	if err := saveFolder(cfg, r); err != nil {
		return nil, err
	}
	if unchanged, _ := report["unchanged"].(bool); !unchanged {
		logger.Info("folder shadow taken", "folder", r.ID, "project", r.Project, "commit", commit, "ref", shadowRefPrefix+r.ID,
			"repo", r.shadowRepo(), "clean", clean, "ignored_work", len(r.Git.Shadow.IgnoredWork))
	}
	return report, nil
}

// folderShadowCommand is `folder -op shadow -id ID` (the service's).
func folderShadowCommand(ctx context.Context, cfg *Config, id string, asJSON bool) error {
	lock, err := lockFolder(cfg, id)
	if err != nil {
		return err
	}
	defer lock.Close()
	r, err := loadFolder(cfg, id)
	if err != nil {
		return err
	}
	if r.Lost != nil {
		return fmt.Errorf("folder %s is lost (%s); no shadow", id, r.Lost.Reason)
	}
	if why := folderLostReason(r); why != "" {
		return fmt.Errorf("folder %s: %s; the folder pass restores it from its shadow", id, why)
	}
	report, err := takeFolderShadow(ctx, cfg, r)
	if err != nil {
		return err
	}
	if asJSON {
		return json.NewEncoder(os.Stdout).Encode(report)
	}
	if r.Git.Waiting != nil {
		fmt.Fprintf(os.Stdout, "%s\twaiting\t%s\n", id, r.Git.Waiting.Reason)
		return nil
	}
	fmt.Fprintf(os.Stdout, "%s\tshadow=%s\tclean=%v\tignored_work=%d\n", id, r.Git.Shadow.Commit, r.Git.Shadow.Clean, len(r.Git.Shadow.IgnoredWork))
	return nil
}

// readShadowRecord reads the folder's shadow ref: its commit and record, or
// the reason it cannot be used.
func readShadowRecord(r *folderRecord) (string, map[string]any, string) {
	repo := r.shadowRepo()
	if _, err := os.Stat(repo); err != nil {
		return "", nil, fmt.Sprintf("no shadow repository %s (%v): the folder was never shadowed", repo, err)
	}
	commit, err := gitOutput(repo, "rev-parse", "--verify", "-q", shadowRefPrefix+r.ID+"^{commit}")
	if err != nil {
		return "", nil, fmt.Sprintf("no shadow ref %s in %s", shadowRefPrefix+r.ID, repo)
	}
	body, err := gitOutput(repo, "cat-file", "commit", commit)
	if err != nil {
		return "", nil, fmt.Sprintf("shadow %s unreadable: %v", commit, err)
	}
	var rec map[string]any
	parts := strings.SplitN(body, "\n\n", 3)
	if len(parts) < 3 || json.Unmarshal([]byte(parts[2]), &rec) != nil {
		return "", nil, fmt.Sprintf("shadow %s: its record does not parse", commit)
	}
	missing, err := gitOutput(repo, "rev-list", "--objects", "--missing=print", commit, "--")
	if err != nil {
		return "", nil, fmt.Sprintf("shadow %s unreadable: %v", commit, err)
	}
	for _, l := range strings.Split(missing, "\n") {
		if strings.HasPrefix(l, "?") {
			return "", nil, fmt.Sprintf("shadow %s unreadable: object %s missing", commit, l[1:])
		}
	}
	return commit, rec, ""
}

// folderRestoreLost rebuilds folder R (its lock held), whose store or lowers
// are gone, on the published tip from its shadow (A4, D1); without a usable
// shadow it is marked lost.
//
// Journal <state>/folders/<id>.restore (restoreJournal), written before the
// first step: until the record is saved it names the cause and folderRecover
// runs the whole restore again (every step reruns: a stale view of the next
// name is removed, the restore job rewrites the upper from the shadow); once
// the record is saved it also holds the report and recovery only finishes
// (plan removed, mounted, reported). Kill points: family folder-restore.
func folderRestoreLost(ctx context.Context, cfg *Config, r *folderRecord, why string) (map[string]any, error) {
	if err := stopFolderMount(cfg, r); err != nil {
		return nil, err
	}
	if err := saveRestoreJournal(cfg, r.ID, &restoreJournal{Why: why}); err != nil {
		return nil, err
	}
	killPoint("folder-restore-journaled")
	shadow, rec, unusable := readShadowRecord(r)
	if unusable != "" {
		r.Lost = &folderLost{At: time.Now().UTC().Format(time.RFC3339), Reason: unusable, Store: why}
		if err := saveFolder(cfg, r); err != nil {
			return nil, err
		}
		logger.Error("folder lost with the store: no usable shadow, not recreated", "folder", r.ID, "project", r.Project,
			"owner_uid", r.OwnerUID, "store", why, "reason", unusable)
		if err := os.Remove(folderRestorePath(cfg, r.ID)); err != nil {
			return nil, err
		}
		return map[string]any{"id": r.ID, "action": "lost", "reason": unusable, "store": why}, nil
	}
	p, err := loadProject(cfg, r.Project)
	if err != nil {
		return nil, err
	}
	sn, closeSn, err := dial(cfg)
	if err != nil {
		return nil, err
	}
	defer closeSn()
	records, err := walkRecords(ctx, sn)
	if err != nil {
		return nil, err
	}
	k, err := kindOf(p)
	if err != nil {
		return nil, err
	}
	gen, err := k.Generation(ctx, p, records)
	if err != nil {
		return nil, err
	}
	if gen == "" {
		return nil, fmt.Errorf("folder %s: project %s has no generation yet (its re-seed runs); retried next pass", r.ID, r.Project)
	}
	tip := strings.TrimPrefix(gen, p.prefix(p.state.Epoch))
	view := fmt.Sprintf("folder-%s-%d", r.ID, r.Views+1)
	if err := sn.Remove(ctx, view); err != nil && !isNotFound(err) {
		return nil, fmt.Errorf("folder %s: remove a stale view %s: %w", r.ID, view, err)
	}
	lowers, err := chainLowers(ctx, cfg, sn, gen, view)
	if err != nil {
		return nil, err
	}
	killPoint("folder-restore-view")
	if err := sn.Remove(ctx, r.View); err != nil && !isNotFound(err) {
		logger.Warn("folder restore: old view not removed", "folder", r.ID, "view", r.View, "error", err)
	}
	// HEAD at the loss, read from the repository's files without git and
	// without following a link (ruling F8: no git runs in a directory the
	// client can write; the review measured git here opening the agent's
	// commondir config).
	headAtLoss := folderRepoHead(r.Git.Repo)
	shadowBase, _ := rec["base"].(string)
	shadowHead, _ := rec["head"].(string)
	shadowTaken, _ := rec["taken"].(string)
	oldBase := r.Git.Base
	r.Views++
	r.View, r.Lowers, r.Generation, r.Git.GenCommit, r.Git.SentObjects = view, lowers, gen, tip, ""
	if err := os.MkdirAll(r.Store, 0700); err != nil {
		return nil, err
	}
	var report map[string]any
	if err := folderJob(ctx, cfg, r, &folderPending{Op: "restore", Base: tip, OldBase: shadowBase}, &report); err != nil {
		return nil, err
	}
	when := shadowTaken
	if r.Git.Shadow != nil && r.Git.Shadow.Commit == shadow && r.Git.Shadow.Checked != "" {
		when = r.Git.Shadow.Checked // the state was confirmed unchanged until then
	}
	res := &folderRestored{At: time.Now().UTC().Format(time.RFC3339), Shadow: shadow, ShadowTaken: when, OldBase: oldBase, Base: tip,
		Written: len(jsonStrings(report["written"])), Conflicts: jsonStrings(report["conflicts"]),
		Kept: []string{"tracked and untracked files, index, HEAD, branches and tags as of the shadow of " + when},
		Lost: []string{"build outputs (ignored files of the upper and the warm outputs of the old base's layers)",
			"uncommitted edits made after the shadow of " + when}}
	if headAtLoss != "" && shadowHead != "" && headAtLoss != shadowHead {
		res.Lost = append(res.Lost, fmt.Sprintf("HEAD %s at the loss differs from the shadow's %s; the shadow's is restored (the other stays in the repository)", headAtLoss, shadowHead))
	}
	r.Git.Base = tip
	r.Git.Head, _ = report["head"].(string)
	res.Head = r.Git.Head
	r.Git.Conflicts = res.Conflicts
	r.Git.Materialized = nil
	r.Pending = nil
	r.Git.Rechains++
	if err := saveFolder(cfg, r); err != nil {
		return nil, err
	}
	if err := saveRestoreJournal(cfg, r.ID, &restoreJournal{Why: why, Restored: res}); err != nil {
		return nil, err
	}
	killPoint("folder-restore-recorded")
	if err := finishRestore(cfg, r, res); err != nil {
		return nil, err
	}
	logger.Warn("folder restored after a store loss", "folder", r.ID, "project", r.Project, "owner_uid", r.OwnerUID, "store", why,
		"shadow", shadow, "shadow_as_of", when, "old_base", oldBase, "base", tip, "head", r.Git.Head, "written", res.Written,
		"conflicts", len(res.Conflicts), "lost", strings.Join(res.Lost, "; "))
	return map[string]any{"id": r.ID, "action": "restored", "restored": res}, nil
}

// folderRestoreJob is the restore job (folder-job, the host's namespaces):
// the store's directories, the repository (rebuilt when it went too), then
// folder_restore_go.go:runRestoreGo.
func folderRestoreJob(cfg *Config, r *folderRecord, fov string) error {
	for _, dir := range []string{r.upper(), r.work(), r.trash()} {
		if err := os.Mkdir(dir, 0700); err != nil && !errors.Is(err, os.ErrExist) {
			return err
		}
	}
	if err := folderDirs(r); err != nil {
		return err
	}
	if err := buildFolderRepo(r, r.Git.GenCommit); err != nil {
		return err
	}
	if err := sanitizeFolderRepo(r.Git.Repo, r.Git.EmptyHooks); err != nil {
		return err
	}
	return runRechainScript(r, fov, "restore", filepath.Join(r.Git.Canonical, "objects"), nil, r.Lowers, r.Pending.Base)
}

// folderTick is `folder -op tick [-id ID]`: the service's pass over its
// folders (the daemon's, every folderTickPeriod and after a project's
// runtime was restored). For each folder, under its lock (a busy one is left
// for the next pass): a lost store is restored from the shadow; a changed
// folder is shadowed; an idle one goes through the reaper.
func folderTick(ctx context.Context, cfg *Config, only string, asJSON bool) error {
	files, err := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.json"))
	if err != nil {
		return err
	}
	slices.Sort(files)
	var out []map[string]any
	var errs []error
	for _, f := range files {
		id := strings.TrimSuffix(filepath.Base(f), ".json")
		if only != "" && id != only {
			continue
		}
		entry, err := folderTickOne(ctx, cfg, id)
		if err != nil {
			errs = append(errs, fmt.Errorf("folder %s: %w", id, err))
			entry = map[string]any{"id": id, "error": err.Error()}
		}
		if entry != nil {
			out = append(out, entry)
		}
	}
	if asJSON {
		_ = json.NewEncoder(os.Stdout).Encode(map[string]any{"folders": out})
	} else {
		for _, e := range out {
			data, _ := json.Marshal(e)
			fmt.Fprintln(os.Stdout, string(data))
		}
	}
	return errors.Join(errs...)
}

func folderTickOne(ctx context.Context, cfg *Config, id string) (map[string]any, error) {
	lock, err := lockFolderWithin(cfg, id, 0)
	if err != nil {
		return map[string]any{"id": id, "busy": err.Error()}, nil
	}
	defer lock.Close()
	r, err := loadFolder(cfg, id)
	if err != nil {
		return nil, err
	}
	if fileExists(folderRestorePath(cfg, id)) {
		// A restore after a store loss that did not end (a kill, or a step
		// that failed, e.g. no generation yet): each pass runs it again, as
		// before it was journaled.
		if err := recoverRestore(ctx, cfg, id); err != nil {
			return nil, err
		}
		r, err := loadFolder(cfg, id)
		if err != nil {
			return nil, err
		}
		return map[string]any{"id": id, "action": "restored", "restored": r.Restored, "lost": r.Lost}, nil
	}
	if r.Pending != nil && r.Pending.Op != "shadow" && r.Pending.Op != "snapshot" {
		return map[string]any{"id": id, "busy": "a " + r.Pending.Op + " is unfinished (the recovery pass ends it)"}, nil
	}
	if r.Lost != nil {
		return map[string]any{"id": id, "lost": r.Lost.Reason}, nil
	}
	if fileExists(folderJournalPath(cfg, id)) || fileExists(folderCreatePath(cfg, id)) || fileExists(folderRemovePath(cfg, id)) {
		return map[string]any{"id": id, "busy": "a rechain, create or remove journal exists (the recovery pass ends it)"}, nil
	}
	k, err := folderKindOf(r)
	if err != nil {
		return nil, err
	}
	if why := folderLostReason(r); why != "" {
		return k.RestoreLost(ctx, cfg, r, why)
	}
	if k.Kind() == (gitFolder{}).Kind() && (r.Git == nil || r.Git.Repo == "") {
		return nil, nil // no repository: no shadow, nothing to tick
	}
	return folderTickAfter(ctx, cfg, r, k)
}

// folderTickAfter is the rest of folderTickOne: the kind's pass (its shadow
// and reaper for the git kind), the idle clock and the reaper's decision.
func folderTickAfter(ctx context.Context, cfg *Config, r *folderRecord, k folderKind) (map[string]any, error) {
	id := r.ID
	entry, err := k.Tick(ctx, cfg, r)
	if err != nil {
		return nil, err
	}
	if entry == nil {
		entry = map[string]any{"id": id}
	}
	p, err := loadProject(cfg, r.Project)
	if err != nil {
		return nil, err
	}
	stamp := k.Stamp(r)
	hours := p.folderIdleReapHours()
	idle := time.Since(time.Unix(0, stamp)).Hours()
	entry["idle_hours"] = idle
	if l := liveLease(cfg, r); l != nil {
		entry["lease"] = l.holder()
		if hours > 0 && idle >= hours {
			entry["reap"] = "kept: leased by " + l.holder()
			logger.Info("folder reaper: idle folder kept", "folder", id, "idle_hours", idle, "idle_reap_hours", hours, "reason", "leased by "+l.holder())
		}
	} else if hours > 0 && idle >= hours {
		res, err := folderReap(ctx, cfg, r, idle, hours)
		if err != nil {
			return nil, err
		}
		entry["reap"] = res
	}
	return entry, nil
}

// gitTick: the git kind's pass - the shadow, when the folder changed since
// the last one; the reaper's clean test comes from the shadow.
func gitTick(ctx context.Context, cfg *Config, r *folderRecord) (map[string]any, error) {
	entry := map[string]any{"id": r.ID}
	stamp := folderStamp(r)
	waiting := r.Git.Waiting != nil && stamp <= r.Git.Waiting.Stamp
	if (r.Git.Shadow == nil || stamp > r.Git.Shadow.Stamp) && !waiting {
		if _, err := takeFolderShadow(ctx, cfg, r); err != nil {
			return nil, err
		}
		if r.Git.Waiting != nil {
			entry["waiting"] = r.Git.Waiting.Reason
		} else {
			entry["shadow"] = r.Git.Shadow.Commit
		}
	}
	return entry, nil
}

// folderReap: R3 for an idle folder (A5). The mount is stopped, so the shadow
// taken next is the folder's final state; the folder is removed only when
// that shadow is clean (index and working tree equal HEAD, untracked files
// included) and no ignored file of the upper counts as work (outside the
// build directories, or matching folder.ignored_work), and its git state is
// in the shadow repository (written and fsynced by the job). Otherwise it is
// mounted again. Either way an audit line says why.
func folderReap(ctx context.Context, cfg *Config, r *folderRecord, idle, hours float64) (string, error) {
	if r.Kind == overlayKindName {
		return overlayReap(ctx, cfg, r, idle, hours)
	}
	waitKeep := func() string {
		keep := "it waits for its next request (ruling F8): " + r.Git.Waiting.Reason
		logger.Info("folder reaper: idle folder kept", "folder", r.ID, "project", r.Project, "owner_uid", r.OwnerUID,
			"idle_hours", idle, "idle_reap_hours", hours, "reason", keep)
		return "kept: " + keep
	}
	if r.Git.Waiting != nil && folderStamp(r) <= r.Git.Waiting.Stamp {
		return waitKeep(), nil
	}
	if err := stopFolderMount(cfg, r); err != nil {
		return "", err
	}
	if _, err := takeFolderShadow(ctx, cfg, r); err != nil {
		// A refused shadow (over the cap) keeps the folder too.
		if merr := startFolderMount(cfg, r); merr != nil {
			err = fmt.Errorf("%w; and the folder could not be mounted again: %v", err, merr)
		}
		return "", err
	}
	if r.Git.Waiting != nil {
		if err := startFolderMount(cfg, r); err != nil {
			return "", err
		}
		return waitKeep(), nil
	}
	k, err := folderKindOf(r)
	if err != nil {
		return "", err
	}
	clean, keep, err := k.Clean(ctx, cfg, r)
	if err != nil {
		return "", err
	}
	s := r.Git.Shadow
	if !clean {
		if err := startFolderMount(cfg, r); err != nil {
			return "", err
		}
		logger.Info("folder reaper: idle folder kept", "folder", r.ID, "project", r.Project, "owner_uid", r.OwnerUID,
			"idle_hours", idle, "idle_reap_hours", hours, "reason", keep, "shadow", s.Commit)
		return "kept: " + keep, nil
	}
	if err := removeFolder(ctx, cfg, r); err != nil {
		return "", err
	}
	logger.Info("folder reaped", "folder", r.ID, "project", r.Project, "owner_uid", r.OwnerUID, "idle_hours", idle,
		"idle_reap_hours", hours, "shadow", s.Commit, "shadow_repo", r.shadowRepo(), "proof", "clean; no ignored work outside "+strings.Join(r.BuildDirs, ":"))
	return "removed", nil
}

// gitClean: the git kind's reap proof - the folder's state is in its shadow
// repository, and no ignored file outside the build directories is work.
func gitClean(_ context.Context, _ *Config, r *folderRecord) (bool, string, error) {
	s := r.Git.Shadow
	if s == nil {
		return false, "no shadow is recorded, so nothing shows the folder's state", nil
	}
	switch {
	case !s.Clean:
		return false, "uncommitted changes (index or working tree differ from HEAD, untracked files included)", nil
	case len(s.GitWork) > 0:
		return false, "git state that is work: " + strings.Join(firstN(s.GitWork, 5), "; "), nil
	case len(s.IgnoredWork) > 0:
		return false, fmt.Sprintf("ignored files outside the build directories count as work: %s", strings.Join(firstN(s.IgnoredWork, 5), ", ")), nil
	}
	return true, "", nil
}

func firstN(s []string, n int) []string {
	if len(s) > n {
		return s[:n]
	}
	return s
}

// removeFolder removes a stopped folder (its lock held): the store, the
// repository and the directories, its shadow repository and git view
// (ruling F5: collected at release and reap; the reaper removes only a
// folder whose proof shows nothing the published line lacks), its view,
// its record.
//
// Journal <state>/folders/<id>.remove (the record as removed), written before
// the first step and removed after the last: a kill anywhere between leaves it,
// and folderRecover (recoveryPass) runs removeFolder again from it; every step
// is idempotent. Kill points: family folder-remove.
func removeFolder(ctx context.Context, cfg *Config, r *folderRecord) error {
	data, err := json.Marshal(r)
	if err != nil {
		return err
	}
	if err := writeAtomic(folderRemovePath(cfg, r.ID), append(data, '\n')); err != nil {
		return err
	}
	killPoint("folder-remove-journaled")
	if err := folderJob(ctx, cfg, r, &folderPending{Op: "remove"}, nil); err != nil {
		return err
	}
	killPoint("folder-remove-store-removed")
	if r.Git != nil && r.Git.Repo != "" {
		if err := removeShadowRepo(r.shadowRepo()); err != nil {
			return fmt.Errorf("folder %s: %w", r.ID, err)
		}
		if err := os.RemoveAll(r.gitView()); err != nil {
			return fmt.Errorf("folder %s: remove %s: %w", r.ID, r.gitView(), err)
		}
		if err := sweepRequestViews(r, true); err != nil {
			return err
		}
	}
	if r.Kind == overlayKindName {
		if err := removeTree(r.snapshotsDir(cfg)); err != nil {
			return fmt.Errorf("folder %s: remove its snapshots: %w", r.ID, err)
		}
	}
	sn, closeSn, err := dial(cfg)
	if err != nil {
		return err
	}
	if err := sn.Remove(ctx, r.View); err != nil && !isNotFound(err) {
		logger.Warn("folder view not removed", "folder", r.ID, "view", r.View, "error", err)
	}
	closeSn()
	if err := os.Remove(folderRecordPath(cfg, r.ID)); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	killPoint("folder-remove-record-removed")
	if err := forgetFolder(cfg, r.ID); err != nil {
		return err
	}
	return os.Remove(folderRemovePath(cfg, r.ID))
}

// removeShadowRepo removes the folder's shadow repository and its objects
// lock <repo>.objects-lock, holding that lock (lockShadowObjects verifies the
// inode, so a request waiting on it locks the file now at the path and finds
// the repository gone). Idempotent: a missing shadows directory is nothing to do.
func removeShadowRepo(repo string) error {
	if _, err := os.Stat(filepath.Dir(repo)); errors.Is(err, os.ErrNotExist) {
		return nil
	}
	lock, err := lockShadowObjects(repo)
	if err != nil {
		return fmt.Errorf("lock %s.objects-lock: %w", repo, err)
	}
	defer lock.Close()
	if err := os.RemoveAll(repo); err != nil {
		return fmt.Errorf("remove %s: %w", repo, err)
	}
	if err := os.Remove(repo + ".objects-lock"); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	return nil
}

// restoreJournal: <state>/folders/<id>.restore (folderRestoreLost).
type restoreJournal struct {
	Why      string          `json:"why"`
	Restored *folderRestored `json:"restored,omitempty"`
}

func folderRestorePath(cfg *Config, id string) string {
	return filepath.Join(cfg.folderStateDir(), id+".restore")
}

func saveRestoreJournal(cfg *Config, id string, j *restoreJournal) error {
	data, err := json.Marshal(j)
	if err != nil {
		return err
	}
	return writeAtomic(folderRestorePath(cfg, id), append(data, '\n'))
}

// finishRestore ends a restore whose record is saved: the plan goes, the
// folder is mounted, then reported restored, and the journal goes last.
func finishRestore(cfg *Config, r *folderRecord, res *folderRestored) error {
	if err := os.RemoveAll(r.planDir()); err != nil {
		return err
	}
	if err := startFolderMount(cfg, r); err != nil {
		return err
	}
	// Reported restored once it is mounted again.
	r.Restored = res
	if err := saveFolder(cfg, r); err != nil {
		return err
	}
	return os.Remove(folderRestorePath(cfg, r.ID))
}

// recoverRestore ends the restore journaled in <id>.restore (its lock held).
func recoverRestore(ctx context.Context, cfg *Config, id string) error {
	data, err := os.ReadFile(folderRestorePath(cfg, id))
	if err != nil {
		return err
	}
	var j restoreJournal
	if err := json.Unmarshal(data, &j); err != nil {
		return fmt.Errorf("folder %s: the restore journal %s does not parse: %w", id, folderRestorePath(cfg, id), err)
	}
	r, err := loadFolder(cfg, id)
	if err != nil {
		return err
	}
	if j.Restored != nil && r.Pending == nil {
		logger.Info("folder restore recovered: finished from its journal", "folder", id)
		return finishRestore(cfg, r, j.Restored)
	}
	logger.Info("folder restore recovered: run again", "folder", id, "store", j.Why)
	k, err := folderKindOf(r)
	if err != nil {
		return err
	}
	_, err = k.RestoreLost(ctx, cfg, r, j.Why)
	return err
}

func folderRemovePath(cfg *Config, id string) string {
	return filepath.Join(cfg.folderStateDir(), id+".remove")
}

// recoverRemove finishes the removal journaled in <id>.remove (its lock held).
func recoverRemove(ctx context.Context, cfg *Config, id string) error {
	data, err := os.ReadFile(folderRemovePath(cfg, id))
	if err != nil {
		return err
	}
	var r folderRecord
	if err := json.Unmarshal(data, &r); err != nil {
		return fmt.Errorf("folder %s: the remove journal %s does not parse: %w", id, folderRemovePath(cfg, id), err)
	}
	if err := stopFolderMount(cfg, &r); err != nil {
		return err
	}
	if err := removeFolder(ctx, cfg, &r); err != nil {
		return err
	}
	logger.Info("folder removal recovered: finished from its journal", "folder", id)
	return nil
}

// folderSpace: what the ledger books for the folder (its cap, create to
// release) and what its upper holds now (charged; the trash not counted).
func folderSpace(r *folderRecord) map[string]uint64 {
	charged := upperBytes(r)
	return map[string]uint64{"booked": r.MaxUpperBytes, "charged": charged}
}

// runFolderPass is the daemon's folder pass: `folder -op tick` as a child
// (its jobs run in units), then the ledger's folder bookings brought to the
// records (the charged bytes of each upper; a reaped folder's booking goes).
func runFolderPass(ctx context.Context, cfg *Config, self string) {
	if files, _ := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.json")); len(files) > 0 {
		cmd := sessionCommandContext(ctx, self, "folder", "-config", cfg.path, "-op", "tick")
		cmd.Env = scrubEnv(os.Environ())
		roundCancel(cmd)
		if out, err := cmd.CombinedOutput(); err != nil {
			logger.Warn("folder pass failed; retried next period", "error", err, "output", tail(strings.TrimSpace(string(out)), 2000))
		}
	}
	if theLedger == nil {
		return
	}
	charged := map[string]uint64{}
	shadows := map[string]folderShadowBooking{}
	files, _ := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.json"))
	for _, f := range files {
		if r, err := loadFolder(cfg, strings.TrimSuffix(filepath.Base(f), ".json")); err == nil {
			charged[r.ID] = upperBytes(r)
			if r.Git != nil && r.Git.Repo != "" {
				// The device of the directory that holds the shadow repositories.
				dev, _ := deviceOf(filepath.Dir(filepath.Dir(r.Git.Repo)))
				shadows[r.ID] = folderShadowBooking{project: r.Project, cap: r.shadowCap(), bytes: dirBytes(r.shadowRepo()), dev: dev}
			}
			if r.Kind == overlayKindName && r.Snapshot != nil {
				// The snapshot is a copy of the upper, so the upper's cap.
				dir := filepath.Dir(r.Snapshot.Dir)
				dev, _ := deviceOf(dir)
				shadows[r.ID] = folderShadowBooking{project: r.Project, cap: r.shadowCap(), bytes: dirBytes(dir), dev: dev}
			}
		}
	}
	theLedger.syncFolders(charged, shadows)
}

// startFolderPass runs the folder pass every folderTickPeriod; kick asks for
// one now (after a project's runtime was restored).
func startFolderPass(ctx context.Context, cfg *Config, self string) {
	go func() {
		ticker := time.NewTicker(folderTickPeriod)
		defer ticker.Stop()
		for {
			runFolderPass(ctx, cfg, self)
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
			case <-folderPassKick:
			}
		}
	}()
}

var folderPassKick = make(chan struct{}, 1)

func kickFolderPass() {
	select {
	case folderPassKick <- struct{}{}:
	default:
	}
}

// folderShadowRefused: a shadow refused because the shadow repository would
// exceed its cap (ruling F5).
type folderShadowRefused struct {
	At     string `json:"at"`
	Bytes  uint64 `json:"bytes"`
	Cap    uint64 `json:"cap"`
	Reason string `json:"reason"`
}

// shadowCap: the bytes a folder's shadow repository may hold. A shadow holds
// the folder's work (tracked, untracked and ignored-work files, its own
// commits and git state), all of which the upper holds within
// max_upper_bytes, so the same cap; the ledger books it beside the upper's
// (folderShadowBookings).
func (r *folderRecord) shadowCap() uint64 { return max(r.MaxUpperBytes, 1) }

// shadowGit: git on a shadow repository (service-owned, no client ever
// writes it): no global or system config, no lazy fetch.
func shadowGit(repo string, args ...string) *exec.Cmd {
	cmd := sessionCommand("git", append([]string{"-c", "core.hooksPath=/dev/null", "-c", "core.fsmonitor=false"}, args...)...)
	cmd.Env = append(scrubEnv(os.Environ()), "GIT_DIR="+repo, "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_SYSTEM=/dev/null",
		"GIT_CONFIG_NOSYSTEM=1", "GIT_NO_LAZY_FETCH=1", "GIT_NO_REPLACE_OBJECTS=1")
	cmd.Dir = "/"
	return cmd
}

func shadowGitRun(repo string, args ...string) (string, error) {
	cmd := shadowGit(repo, args...)
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	out, err := cmd.Output()
	if err != nil {
		return "", fmt.Errorf("shadow repository %s: git %s: %w: %s", repo, strings.Join(args, " "), err, strings.TrimSpace(stderr.String()))
	}
	return strings.TrimSpace(string(out)), nil
}

// shadowRefs: the refs a folder keeps in its shadow repository.
func (r *folderRecord) shadowRefs() []string {
	return []string{shadowRefPrefix + r.ID, shadowHeadRef + r.ID, gitStateRef + r.ID}
}

const gitStateRef = "refs/overlayfs-pipeline/gitstate/"

// dirBytes: the bytes a directory tree allocates (each inode once).
func dirBytes(root string) uint64 {
	var total uint64
	seen := map[uint64]bool{}
	_ = filepath.WalkDir(root, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return nil
		}
		var st unix.Stat_t
		if unix.Lstat(path, &st) != nil || seen[st.Ino] {
			return nil
		}
		seen[st.Ino] = true
		total += uint64(st.Blocks) * 512
		return nil
	})
	return total
}

// shadowStateBytes: the bytes on disk of the objects the folder's refs in
// its shadow repository reach, the published line's left out.
func shadowStateBytes(r *folderRecord, repo string) (uint64, error) {
	args := []string{"rev-list", "--objects", "--disk-usage"}
	for _, ref := range r.shadowRefs() {
		if oid, _ := shadowGitRun(repo, "rev-parse", "-q", "--verify", ref); oid != "" {
			args = append(args, oid)
		}
	}
	if r.Pending != nil && r.Pending.Base != "" {
		args = append(args, "^"+r.Pending.Base)
	}
	out, err := shadowGitRun(repo, args...)
	if err != nil {
		return 0, err
	}
	return strconv.ParseUint(out, 10, 64)
}

func packCount(repo string) int {
	packs, _ := filepath.Glob(filepath.Join(repo, "objects", "pack", "*.pack"))
	return len(packs)
}

// gcShadowRepo collects a shadow repository: one pack of what its refs reach
// (objects of the canonical repository left out), unreachable objects
// removed. Nothing else writes the repository (the folder's lock is held).
func gcShadowRepo(repo string) error {
	// A pack a request delivers meanwhile (keepClientPack) is not collected
	// half-way: both hold the repository's objects lock.
	lock, err := lockShadowObjects(repo)
	if err != nil {
		return err
	}
	defer lock.Close()
	if _, err := shadowGitRun(repo, "-c", "pack.threads=1", "repack", "-a", "-d", "-l", "-q"); err != nil {
		return err
	}
	_, err = shadowGitRun(repo, "prune", "--expire=now")
	return err
}

// folderShadowJob is the shadow job (folder-job, the folder's lock held by
// the caller): runShadowGo (folder_rechain_go.go) and folderGitState on
// the folder's git view, the classifier's HEAD ref, then the cap: the shadow
// repository is collected when it grows, and a shadow that leaves it above
// the cap is refused (its refs set back, its objects collected) and reported
// as "refused". Prints the combined report.
func folderShadowJob(r *folderRecord, fov string) error {
	repo := r.shadowRepo()
	before := map[string]string{}
	if fileExists(repo) {
		for _, ref := range r.shadowRefs() {
			before[ref], _ = shadowGitRun(repo, "rev-parse", "-q", "--verify", ref)
		}
	}
	var out bytes.Buffer
	store := filepath.Join(r.Git.Canonical, "objects")
	// Two values, as folder_rechain.py's --new-base and --published: the
	// record's "base" is the folder's own base (restore merges onto it), while
	// the pack boundary and the missing-object check are the published tip
	// takeFolderShadow put in Pending.Base. One value for both either leaves
	// history only the client holds out of the pack (an off-line base: the
	// shadow becomes unreadable once the store is lost) or records the
	// published tip as the folder's base, so a restore silently reverts the
	// published line's changes.
	published := ""
	if r.Pending != nil {
		published = r.Pending.Base
	}
	if err := runShadowGo(r, fov, store, r.Git.Base, published, &out); err != nil {
		return err
	}
	var report map[string]any
	if err := json.Unmarshal(out.Bytes(), &report); err != nil {
		return fmt.Errorf("folder %s: the shadow job printed no report: %w: %q", r.ID, err, out.String())
	}
	if why, _ := report["waiting"].(string); why != "" {
		return json.NewEncoder(os.Stdout).Encode(map[string]any{"waiting": why})
	}
	gs, err := folderGitState(r, fov)
	if err != nil {
		return fmt.Errorf("folder %s: git state: %w", r.ID, err)
	}
	if gs.Waiting != "" {
		// The working tree's shadow was written before the git state found
		// objects missing: the repository goes back to the previous shadow,
		// so a waiting folder's shadow is the last whole one (a half state
		// would also count against the cap: measured in
		// s5_shadow_cap_refused_rolled_back, 8935859 bytes).
		if err := resetShadowRefs(r, repo, before); err != nil {
			return err
		}
		return json.NewEncoder(os.Stdout).Encode(map[string]any{"waiting": gs.Waiting})
	}
	// "clean" stays the working tree's (index and working tree equal HEAD);
	// the reaper reads git_work beside it.
	report["git_work"], report["gitstate"] = gs.Work, gs.Commit
	if head, _ := report["head"].(string); head != "" {
		if _, err := shadowGitRun(repo, "update-ref", shadowHeadRef+r.ID, head); err != nil {
			return err
		}
	}
	// The new state's own bytes (its objects in this repository; those of the
	// published line are the canonical repository's), decided before any
	// collection: the previous state must still be there to go back to.
	need, err := shadowStateBytes(r, repo)
	if err != nil {
		return err
	}
	if need > r.shadowCap() {
		// Refused: the repository goes back to the previous shadow.
		if err := resetShadowRefs(r, repo, before); err != nil {
			return err
		}
		if err := gcShadowRepo(repo); err != nil {
			return err
		}
		report["refused"] = map[string]any{"bytes": need, "cap": r.shadowCap(), "after": dirBytes(repo)}
	} else {
		// The shadow recorded the folder's state: its refs reach what the
		// deliveries kept so far held (deliverClientPack), so their packs
		// are collected like any other from now on.
		if err := dropDeliveryKeeps(repo); err != nil {
			return err
		}
		if size, packs := dirBytes(repo), packCount(repo); size > r.shadowCap()/2 || packs > 8 {
			// Collected when it grows: what no ref reaches (older states) goes.
			if err := gcShadowRepo(repo); err != nil {
				return err
			}
		}
	}
	report["shadow_bytes"], report["shadow_cap"] = dirBytes(repo), r.shadowCap()
	return json.NewEncoder(os.Stdout).Encode(report)
}

func stringOf(v any) string {
	s, _ := v.(string)
	return s
}

// resetShadowRefs sets the folder's refs in its shadow repository back to
// BEFORE (a ref absent there is deleted).
func resetShadowRefs(r *folderRecord, repo string, before map[string]string) error {
	for _, ref := range r.shadowRefs() {
		var err error
		if before[ref] == "" {
			_, err = shadowGitRun(repo, "update-ref", "-d", ref)
		} else {
			_, err = shadowGitRun(repo, "update-ref", ref, before[ref])
		}
		if err != nil {
			return err
		}
	}
	return nil
}

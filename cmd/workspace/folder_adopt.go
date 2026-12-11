package main

// `folder adopt`: the migration of a worktree of the old mode (the retired worktree client)
// into an agent folder (design/one-folder.md A6, C5, D1, ruling F6).
//
// The service cannot read the client's upper (0700, the client's uid) and the
// client refuses any other mode (the retired worktree client ensure_uppers), so the client
// SENDS its state; nothing is read in place:
//
//	descriptor 3  the git state: a tar of state.json (HEAD, branch, index and
//	              working-tree commits, stash, submodule HEADs), objects.pack
//	              (every object of those commits the published line lacks) and
//	              modules/<n>.pack (a submodule's commits)
//	descriptor 4  the old upper directory as a tar (whiteouts as 0/0 character
//	              devices, opaque directories as an xattr)
//
// The adopt is a create with the same journal (<state>/folders/<id>.create,
// written before anything of the folder exists): killed at any point before
// the journal goes, the create is undone (by the adopt itself or by
// folderRecover in the next recovery pass), so the service ends with either
// no folder or a fully adopted one. The client keeps its old worktree intact
// until `folder adopt-state` reports the folder adopted (the retired worktree client
// Client.adopt / settle_adopt).
//
// The folder's lowers are the snapshots up to the nearest first-parent
// ancestor G of the old worktree's base B that has one; the old upper is
// adopted as the folder's upper, and folder_adopt.py writes into it every
// tracked path where the view (G's snapshots under the old upper) differs from
// the client's working-tree commit W, sets HEAD, branch, index and stash, and
// applies the rechain's step 6 (D1): build outputs under the build directories
// are deleted (rebuilt once: the path inside the container is the project's
// build path, not the old worktree's), files identical to the new lowers are
// dropped, the rest get mtime = now (old mtimes would look older than the
// warm objects of the lowers). It then checks that the view's working-tree
// commit equals W; any difference fails the adopt (and undoes it).

import (
	"archive/tar"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"os/user"
	"path"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"

	"golang.org/x/sys/unix"
)

// folderAdopted: what an adopt brought over (the record's `adopted`).
type folderAdopted struct {
	Worktree   string   `json:"worktree"`
	OldBase    string   `json:"old_base"`
	Head       string   `json:"head"`
	Branch     string   `json:"branch,omitempty"`
	IndexTree  string   `json:"index_tree"`
	WorkTree   string   `json:"work_tree"`
	Stash      int      `json:"stash"`
	Submodules []string `json:"submodules,omitempty"`
	At         string   `json:"at"`
	// DeletedBuildOutputs: the agent's build outputs deleted from the upper
	// (rebuilt once at the build path); Written: tracked paths written into
	// the upper because G's snapshots differ from B there.
	DeletedBuildOutputs int      `json:"deleted_build_outputs"`
	Written             []string `json:"written,omitempty"`
}

// adoptState is state.json, as the client wrote it.
type adoptState struct {
	Version    int               `json:"version"`
	Worktree   string            `json:"worktree"`
	Base       string            `json:"base"`
	Head       string            `json:"head"`
	Branch     string            `json:"branch"`
	IndexTree  string            `json:"index_tree"`
	WorkTree   string            `json:"work_tree"`
	IndexCommt string            `json:"index_commit"`
	WorkCommit string            `json:"work_commit"`
	Branches   map[string]string `json:"branches"`
	Stash      []struct {
		Oid     string `json:"oid"`
		Message string `json:"message"`
	} `json:"stash"`
	Submodules []struct {
		Path string `json:"path"`
		Head string `json:"head"`
		Pack string `json:"pack"`
	} `json:"submodules"`
}

var (
	adoptPackName = regexp.MustCompile(`^modules/[0-9]{1,4}\.pack$`)
	adoptRefName  = regexp.MustCompile(`^refs/heads/[A-Za-z0-9._/-]{1,200}$`)
)

func (r *folderRecord) adoptDir() string { return filepath.Join(r.Store, "adopt") }

// ---------------------------------------------------------------- client

// folderAdoptClient: `folder adopt --project P --name ID --state FILE --upper
// FILE [--json]` (run by `folder adopt-worktree`, which prepares both files) and
// `folder adopt-state ID`.
func folderAdoptClient(ctx context.Context, op string, args []string) error {
	flags := flag.NewFlagSet("folder "+op, flag.ContinueOnError)
	project := flags.String("project", "", "project name")
	name := flags.String("name", "", "folder id")
	state := flags.String("state", "", "the git state tar (folder adopt-worktree writes it)")
	upper := flags.String("upper", "", "the old upper as a tar (folder adopt-worktree writes it)")
	asJSON := flags.Bool("json", false, "print one JSON object")
	if err := flags.Parse(args); err != nil {
		return usageError{err}
	}
	if op == "adopt-state" {
		if flags.NArg() != 1 {
			return usageError{errors.New("folder adopt-state ID")}
		}
		return relay(ctx, []string{"folder", "-op", "adopt-state", "-id", flags.Arg(0)})
	}
	if *project == "" || *name == "" || *state == "" || *upper == "" || flags.NArg() != 0 {
		return usageError{errors.New("folder adopt --project P --name ID --state FILE --upper FILE [--json] (the client runs it: `folder adopt-worktree PATH`)")}
	}
	sf, err := os.Open(*state)
	if err != nil {
		return err
	}
	defer sf.Close()
	uf, err := os.Open(*upper)
	if err != nil {
		return err
	}
	defer uf.Close()
	argv := []string{"folder", "-op", "adopt", "-project", *project, "-id", *name, "-objects-fd", "3", "-upper-fd", "4"}
	if *asJSON {
		argv = append(argv, "-json")
	}
	return relay(ctx, argv, sf, uf)
}

// ---------------------------------------------------------------- service

// folderAdoptState prints the adopt's state of folder ID for its owner:
// pending (an adopt or create holds the folder's lock, or its create journal
// waits for recovery), adopted (with the record's `adopted`), other (a folder
// not made by an adopt), absent. The client decides from it whether to keep
// its old worktree (absent) or retire it (adopted); pending decides nothing.
func folderAdoptState(cfg *Config, uid int, id string) error {
	out := map[string]any{"id": id}
	// The lock is waited for within the client's bound (cfg.lockTimeout, as
	// every client request on a folder waits): the folder pass (folderTick:
	// a shadow, a restore) holds it for seconds right after a restart, and a
	// zero timeout answered pending then, so the client's settle left an
	// adopt that had in fact finished (measured: folder-main's adopt kill
	// points adopt-sent, adopt-unregistered and adopt-parked, audit "folder
	// shadow taken" while adopt-state answered pending).
	lock, err := lockFolderWithin(cfg, id, cfg.lockTimeout())
	if err != nil {
		out["state"] = "pending"
		out["why"] = "the folder's lock stayed held for lock_timeout_seconds: an adopt or create is running"
		return json.NewEncoder(os.Stdout).Encode(out)
	}
	defer lock.Close()
	switch r, err := loadFolder(cfg, id); {
	case fileExists(folderCreatePath(cfg, id)):
		out["state"] = "pending"
		out["why"] = "a create journal waits for the recovery pass (it undoes the interrupted adopt)"
	case err != nil && errors.As(err, new(usageError)):
		out["state"] = "absent"
	case err != nil:
		return err
	case folderAllowed(r, uid) != nil:
		return folderAllowed(r, uid)
	case r.Adopted == nil:
		out["state"] = "other"
	default:
		out["state"] = "adopted"
		out["adopted"] = r.Adopted
	}
	return json.NewEncoder(os.Stdout).Encode(out)
}

// spoolInto reads descriptor FD (the client's) into a new file PATH, bounded
// like every client stream (maxSpoolBytes, the request's idle deadline).
func spoolInto(cfg *Config, fd int, path, what string) error {
	defer unix.Close(fd)
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
	if err != nil {
		return err
	}
	idle := time.Duration(cfg.RequestTimeoutSeconds) * time.Second
	rerr := readIdle(fd, idle, maxSpoolBytes, f)
	if err := errors.Join(rerr, f.Sync(), f.Close()); err != nil {
		var over errTooLarge
		if errors.As(rerr, &over) {
			return usageError{fmt.Errorf("folder adopt: receive %s: more than %d bytes", what, int64(maxSpoolBytes))}
		}
		if errors.Is(rerr, errIdle) {
			return refusal{fmt.Errorf("folder adopt: receive %s: the client sent nothing for %s (request_timeout_seconds); cut off", what, idle)}
		}
		return fmt.Errorf("folder adopt: receive %s: %w", what, err)
	}
	return nil
}

// readAdoptState reads state.json from the state tar and checks every field
// the engine acts on (object ids, ref names, submodule paths and packs).
func readAdoptState(tarPath string) (*adoptState, error) {
	f, err := os.Open(tarPath)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	tr := tar.NewReader(f)
	for {
		h, err := tr.Next()
		if err == io.EOF {
			return nil, usageError{errors.New("folder adopt: the git state names no state.json")}
		}
		if err != nil {
			return nil, usageError{fmt.Errorf("folder adopt: read the git state: %w", err)}
		}
		if h.Name != "state.json" {
			continue
		}
		data, err := io.ReadAll(io.LimitReader(tr, 16<<20))
		if err != nil {
			return nil, err
		}
		var s adoptState
		if err := json.Unmarshal(data, &s); err != nil {
			return nil, usageError{fmt.Errorf("folder adopt: state.json: %w", err)}
		}
		return &s, s.check()
	}
}

func (s *adoptState) check() error {
	bad := func(format string, a ...any) error {
		return usageError{fmt.Errorf("folder adopt: state.json: "+format, a...)}
	}
	if s.Version != 1 {
		return bad("version %d, expected 1", s.Version)
	}
	for k, v := range map[string]string{"base": s.Base, "head": s.Head, "index_tree": s.IndexTree, "work_tree": s.WorkTree,
		"index_commit": s.IndexCommt, "work_commit": s.WorkCommit} {
		if !oidPattern.MatchString(v) {
			return bad("%s %q is not an object id", k, v)
		}
	}
	if s.Branch != "" && !adoptRefName.MatchString(s.Branch) {
		return bad("branch %q is not refs/heads/<name>", s.Branch)
	}
	for ref, oid := range s.Branches {
		if !adoptRefName.MatchString(ref) || !oidPattern.MatchString(oid) {
			return bad("branch %q=%q", ref, oid)
		}
	}
	for _, e := range s.Stash {
		if !oidPattern.MatchString(e.Oid) || strings.ContainsAny(e.Message, "\n\x00") || len(e.Message) > 4096 {
			return bad("stash entry %q", e.Oid)
		}
	}
	for _, m := range s.Submodules {
		if !oidPattern.MatchString(m.Head) || !adoptPackName.MatchString(m.Pack) || !safeRelPath(m.Path) {
			return bad("submodule %q head %q pack %q", m.Path, m.Head, m.Pack)
		}
	}
	return nil
}

// safeRelPath: a clean relative path without "..", "." or ".git" components.
func safeRelPath(p string) bool {
	if p == "" || strings.HasPrefix(p, "/") || path.Clean(p) != p {
		return false
	}
	for _, c := range strings.Split(p, "/") {
		if c == ".." || c == "." || c == ".git" || c == "" {
			return false
		}
	}
	return true
}

// extractTarMember writes the tar member NAME of TARPATH into DST.
func extractTarMember(tarPath, name, dst string) error {
	f, err := os.Open(tarPath)
	if err != nil {
		return err
	}
	defer f.Close()
	tr := tar.NewReader(f)
	for {
		h, err := tr.Next()
		if err == io.EOF {
			return usageError{fmt.Errorf("folder adopt: the git state has no %s", name)}
		}
		if err != nil {
			return err
		}
		if h.Name != name || h.Typeflag != tar.TypeReg {
			continue
		}
		out, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0600)
		if err != nil {
			return err
		}
		_, err = io.Copy(out, tr)
		return errors.Join(err, out.Close())
	}
}

// folderAdopt: `folder -op adopt`, the service side of the migration.
func folderAdopt(ctx context.Context, cfg *Config, uid int, name, id string, stateFD, upperFD int, asJSON bool) (err error) {
	closeFDs := func() {
		for _, fd := range []int{stateFD, upperFD} {
			if fd >= 0 {
				unix.Close(fd)
			}
		}
	}
	if stateFD < 0 || upperFD < 0 {
		closeFDs()
		return usageError{errors.New("folder -op adopt needs -objects-fd 3 (the git state) and -upper-fd 4 (the upper)")}
	}
	p, err := loadProject(cfg, name)
	if err != nil {
		closeFDs()
		return err
	}
	if p.file.Path == "" {
		closeFDs()
		return usageError{fmt.Errorf("project %s declares no path: a folder stands on its source snapshots", name)}
	}
	if !folderID.MatchString(id) {
		closeFDs()
		return usageError{fmt.Errorf("folder id %q must match %s", id, folderID)}
	}
	if err := checkLinger(); err != nil {
		closeFDs()
		return err
	}
	lock, err := lockFolder(cfg, id)
	if err != nil {
		closeFDs()
		return err
	}
	defer lock.Close()
	if prev, lerr := loadFolder(cfg, id); lerr == nil {
		closeFDs()
		from := ""
		if prev.Adopted != nil {
			from = fmt.Sprintf(", adopted from worktree %s at %s", prev.Adopted.Worktree, prev.Adopted.At)
		}
		return usageError{fmt.Errorf("folder adopt refused: folder %s exists (mount %s%s)", id, prev.Mount, from)}
	}
	r, err := newAdoptRecord(cfg, p, uid, name, id)
	if err != nil {
		closeFDs()
		return err
	}
	// The create journal before anything of the folder exists: from here on a
	// kill is undone by recoverCreate (the next recovery pass).
	if err := os.MkdirAll(cfg.folderStateDir(), 0700); err != nil {
		closeFDs()
		return err
	}
	if err := saveCreateJournal(cfg, r); err != nil {
		closeFDs()
		return err
	}
	killPoint("folder-adopt-journaled")
	if err := os.MkdirAll(filepath.Dir(r.Store), 0700); err != nil {
		closeFDs()
		return err
	}
	if err := os.Mkdir(r.Store, 0700); err != nil {
		closeFDs()
		os.Remove(folderCreatePath(cfg, id))
		return fmt.Errorf("folder %s: create its store %s: %w", id, r.Store, err)
	}
	sn, closeSn, err := dial(cfg)
	if err != nil {
		closeFDs()
		os.RemoveAll(r.Store)
		os.Remove(folderCreatePath(cfg, id))
		return err
	}
	defer closeSn()
	created := false
	defer func() {
		if err != nil && !created {
			if rerr := undoCreate(context.Background(), cfg, sn, r); rerr != nil {
				err = fmt.Errorf("%w; undoing the adopt: %v (the next recovery pass retries)", err, rerr)
			}
		}
	}()
	if err := os.Mkdir(r.adoptDir(), 0700); err != nil {
		closeFDs()
		return err
	}
	stateTar, upperTar := filepath.Join(r.adoptDir(), "state.tar"), filepath.Join(r.adoptDir(), "upper.tar")
	serr := spoolInto(cfg, stateFD, stateTar, "the git state")
	uerr := spoolInto(cfg, upperFD, upperTar, "the upper")
	if err := errors.Join(serr, uerr); err != nil {
		return err
	}
	killPoint("folder-adopt-received")
	s, err := readAdoptState(stateTar)
	if err != nil {
		return err
	}
	// The client's commits go into a repository of the folder's own that
	// borrows the canonical objects (as create --base does), checked by
	// index-pack --strict; the folder's repository copies them in.
	r.SentObjects = filepath.Join(r.Store, "sent.git")
	if err := initBorrowing(r.SentObjects, filepath.Join(p.repo, "objects")); err != nil {
		return err
	}
	pack := filepath.Join(r.adoptDir(), "objects.pack")
	if err := extractTarMember(stateTar, "objects.pack", pack); err != nil {
		return err
	}
	pf, err := os.Open(pack)
	if err != nil {
		return err
	}
	err = receiveObjectsFrom(r.SentObjects, pf)
	pf.Close()
	if err != nil {
		return err
	}
	for _, oid := range []string{s.Base, s.Head, s.IndexCommt, s.WorkCommit} {
		if _, err := gitOutput(r.SentObjects, "cat-file", "-e", oid+"^{commit}"); err != nil {
			return usageError{fmt.Errorf("folder adopt: %s is not a commit the client sent or the service has", oid)}
		}
	}
	for _, e := range s.Stash {
		if _, err := gitOutput(r.SentObjects, "cat-file", "-e", e.Oid+"^{commit}"); err != nil {
			return usageError{fmt.Errorf("folder adopt: stash entry %s was not sent", e.Oid)}
		}
	}
	records, err := walkRecords(ctx, sn)
	if err != nil {
		return err
	}
	// The folder stands on B (the old worktree's lowers show B's tree); the
	// agent's own commits are above it in HEAD, as after a create at B.
	r.Base = s.Base
	if r.Generation, r.GenCommit, err = nearestGeneration(ctx, p, r.SentObjects, s.Base, records); err != nil {
		return err
	}
	if r.Lowers, err = chainLowers(ctx, cfg, sn, r.Generation, r.View); err != nil {
		return err
	}
	killPoint("folder-adopt-view")
	r.Head = s.Head
	var report map[string]any
	if err := folderJob(ctx, cfg, r, &folderPending{Op: "adopt", Base: s.Base}, &report); err != nil {
		return err
	}
	deleted := jsonStrings(report["deleted_build_outputs"])
	r.Materialized = jsonStrings(report["written"])
	var subs []string
	for _, m := range s.Submodules {
		subs = append(subs, m.Path)
	}
	r.Adopted = &folderAdopted{Worktree: s.Worktree, OldBase: s.Base, Head: s.Head, Branch: s.Branch, IndexTree: s.IndexTree,
		WorkTree: s.WorkTree, Stash: len(s.Stash), Submodules: subs, At: time.Now().UTC().Format(time.RFC3339),
		DeletedBuildOutputs: len(deleted), Written: r.Materialized}
	bytes, _ := report["deleted_build_bytes"].(float64)
	r.Cleaned = &folderCleaned{Base: s.Base, Files: len(deleted), Bytes: uint64(bytes)}
	r.Pending = nil
	if err := saveFolder(cfg, r); err != nil {
		return err
	}
	killPoint("folder-adopt-prepared")
	if err := os.RemoveAll(r.adoptDir()); err != nil {
		return err
	}
	if err := startFolderMount(cfg, r); err != nil {
		return err
	}
	killPoint("folder-adopt-mounted")
	// The commit point: without the journal the folder is adopted.
	if err := os.Remove(folderCreatePath(cfg, id)); err != nil {
		return err
	}
	created = true
	logger.Info("folder adopted", "folder", id, "project", name, "owner_uid", uid, "worktree", s.Worktree, "base", s.Base,
		"head", s.Head, "generation", r.Generation, "written", len(r.Materialized), "deleted_build_outputs", len(deleted),
		"stash", len(s.Stash), "submodules", len(subs))
	if asJSON {
		out := folderView(cfg, r)
		out["adopt"] = report
		return json.NewEncoder(os.Stdout).Encode(out)
	}
	return printFolder(cfg, r, false)
}

// newAdoptRecord is folderCreate's record as planned, for an adopt.
func newAdoptRecord(cfg *Config, p *project, uid int, name, id string) (*folderRecord, error) {
	gid := uid
	if g, err := lookupGID(uid); err == nil {
		gid = g
	}
	maxUpper, trashMax := p.folderCaps(cfg)
	r := &folderRecord{ID: id, Project: name, OwnerUID: uid, OwnerGID: gid, Store: cfg.folderStore(id),
		Parent: filepath.Join(cfg.foldersDir(), id), PathInContainer: p.file.Path,
		MaxUpperBytes: maxUpper, TrashMaxBytes: trashMax, Created: time.Now().UTC().Format(time.RFC3339)}
	r.Mount = filepath.Join(r.Parent, filepath.Base(p.file.Path))
	var err error
	if r.BuildDirs, r.IgnoredWork, err = p.folderWorkRules(); err != nil {
		return nil, err
	}
	r.Repo, r.EmptyHooks, r.Canonical = cfg.folderRepo(name, id), cfg.folderEmptyHooks(name), p.repo
	r.RepoParent = filepath.Join(cfg.foldersDir(), id+".repo")
	r.RepoMount = filepath.Join(r.RepoParent, id+".git")
	r.Views = 1
	r.View = fmt.Sprintf("folder-%s-%d", id, r.Views)
	return r, nil
}

// ---------------------------------------------------------------- job

// folderAdoptJob (folder-job, op adopt) runs in the folder's job unit: the
// old upper is extracted as the folder's upper, the folder's repository is
// built, the submodule commits imported, and folder_adopt.py does the rest.
//
// Engine-side git runs on the folder's repository directly here, not on the
// git view (F3): the repository was made by this job from the engine's
// template, the lowers' modules and the objects index-pack --strict admitted;
// the client has never had access to it (the folder is not mounted yet).
func folderAdoptJob(cfg *Config, r *folderRecord, fov string) error {
	for _, dir := range []string{r.upper(), r.work(), r.trash()} {
		if err := os.Mkdir(dir, 0700); err != nil && !errors.Is(err, os.ErrExist) {
			return err
		}
		if err := os.Chmod(dir, 0700); err != nil {
			return err
		}
		if err := emptyDir(dir); err != nil {
			return err
		}
	}
	if err := folderDirs(r); err != nil {
		return err
	}
	stateTar, upperTar := filepath.Join(r.adoptDir(), "state.tar"), filepath.Join(r.adoptDir(), "upper.tar")
	n, err := extractUpperTar(r.upper(), upperTar)
	if err != nil {
		return err
	}
	killPoint("folder-adopt-extracted")
	// A repository that a killed run of this job left behind goes: the build
	// below starts from the engine's template.
	for _, dir := range []string{r.Repo, r.Repo + ".tmp"} {
		if err := os.RemoveAll(dir); err != nil {
			return err
		}
	}
	if err := buildFolderRepo(r, r.GenCommit); err != nil {
		return err
	}
	s, err := readAdoptState(stateTar)
	if err != nil {
		return err
	}
	for _, m := range s.Submodules {
		mod := filepath.Join(r.Repo, "modules", m.Path)
		if !fileExists(filepath.Join(mod, "HEAD")) {
			return fmt.Errorf("folder adopt: submodule %s has a commit %s in the worktree, but the snapshots of %s have no repository modules/%s for it", m.Path, m.Head, r.GenCommit, m.Path)
		}
		pack := filepath.Join(r.adoptDir(), "module.pack")
		if err := extractTarMember(stateTar, m.Pack, pack); err != nil {
			return err
		}
		pf, err := os.Open(pack)
		if err != nil {
			return err
		}
		err = receiveObjectsFrom(mod, pf)
		pf.Close()
		os.Remove(pack)
		if err != nil {
			return fmt.Errorf("folder adopt: submodule %s: %w", m.Path, err)
		}
	}
	p, err := loadProject(cfg, r.Project)
	if err != nil {
		return err
	}
	self, err := os.Executable()
	if err != nil {
		return err
	}
	args := []string{filepath.Join(filepath.Dir(self), "folder_adopt.py"),
		"--upper", r.upper(), "--work", r.work(), "--lowers", strings.Join(r.Lowers, ":"),
		"--git-dir", r.Repo, "--hooks-dir", r.EmptyHooks, "--store", filepath.Join(p.repo, "objects"),
		"--extra-objects", filepath.Join(r.SentObjects, "objects"), "--state", stateTar, "--scratch", r.scratch(),
		"--fov", fov, "--build-dirs", strings.Join(r.BuildDirs, ":"), "--ignored-work", strings.Join(r.IgnoredWork, ":"),
		"--extracted", fmt.Sprint(n)}
	if point := testHook("KILL_AT"); slices.Contains(adoptScriptKillPoints, point) && killOnceClaim(point) {
		args = append(args, "--kill-at", point)
	}
	cmd := sessionCommand("/usr/bin/python3", args...)
	cmd.Stdout, cmd.Stderr = os.Stdout, os.Stderr
	return cmd.Run()
}

// adoptScriptKillPoints: folder_adopt.py's kill points (kill_point).
var adoptScriptKillPoints = []string{"folder-adopt-written", "folder-adopt-applied"}

// lookupGID: the primary group of UID (as folderCreate takes it).
func lookupGID(uid int) (int, error) {
	u, err := user.LookupId(strconv.Itoa(uid))
	if err != nil {
		return 0, err
	}
	return strconv.Atoi(u.Gid)
}

// opaqueXattrs: how an overlay upper marks a directory opaque; the
// unprivileged fork writes and reads the user.* names.
var opaqueXattrs = map[string]bool{"trusted.overlay.opaque": true, "user.overlay.opaque": true, "user.fuseoverlayfs.opaque": true}

// extractUpperTar extracts the client's upper tar into UPPER (empty): every
// member is created below UPPER through descriptors opened without
// following a symlink (RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS), so a symlink in
// the tar is created as a symlink and never followed; every member with a
// ".git" path component, of any type at any depth, is left out (ruling F10:
// the old worktree's pointers into the client's repository, and any nested
// repository or link the client's tar holds there; the review kept
// sub/.git/config and other/.git -> <elsewhere>, and the adopt's git add -A
// then opened that config); a 0/0
// character device is a whiteout; an opaque marker becomes the fork's
// user.fuseoverlayfs.opaque. Any other device, a fifo or a hard link outside
// the extracted tree refuses. Returns the number of members extracted.
func extractUpperTar(upper, tarPath string) (int, error) {
	f, err := os.Open(tarPath)
	if err != nil {
		return 0, err
	}
	defer f.Close()
	rootfd, err := unix.Open(upper, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
	if err != nil {
		return 0, err
	}
	defer unix.Close(rootfd)
	type dirMode struct {
		rel  string
		mode uint32
	}
	var dirs []dirMode
	tr := tar.NewReader(f)
	n := 0
	refuse := func(name, why string) error {
		return usageError{fmt.Errorf("folder adopt: the upper's tar member %q: %s; nothing is adopted", name, why)}
	}
	for {
		h, err := tr.Next()
		if err == io.EOF {
			break
		}
		if err != nil {
			return n, usageError{fmt.Errorf("folder adopt: read the upper's tar: %w", err)}
		}
		name := strings.TrimSuffix(strings.TrimPrefix(h.Name, "./"), "/")
		if name == "" || name == "." {
			continue
		}
		if !upperRelPath(name) {
			return n, refuse(h.Name, "not a clean relative path")
		}
		base := path.Base(name)
		if hasGitComponent(name) || h.Typeflag == tar.TypeLink && hasGitComponent(strings.TrimPrefix(h.Linkname, "./")) {
			continue // the folder's `.git` files are written by buildFolderRepo; nothing else of a .git is adopted
		}
		dir := path.Dir(name)
		if dir != "." {
			if err := mkdirBeneath(upper, rootfd, dir); err != nil {
				return n, err
			}
		}
		dfd, err := openBeneath(rootfd, orDot(dir), unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW, 0)
		if err != nil {
			return n, errSymlink(upper, dir, err)
		}
		mode := uint32(h.Mode) & 07777
		err = func() error {
			defer unix.Close(dfd)
			switch h.Typeflag {
			case tar.TypeDir:
				if err := unix.Mkdirat(dfd, base, 0700); err != nil && !errors.Is(err, unix.EEXIST) {
					return err
				}
				dirs = append(dirs, dirMode{name, mode})
				for k, v := range h.PAXRecords {
					if x, ok := strings.CutPrefix(k, "SCHILY.xattr."); ok && opaqueXattrs[x] && strings.HasPrefix(v, "y") {
						fd, err := openBeneath(rootfd, name, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW, 0)
						if err != nil {
							return errSymlink(upper, name, err)
						}
						err = unix.Fsetxattr(fd, "user.fuseoverlayfs.opaque", []byte("y"), 0)
						unix.Close(fd)
						if err != nil {
							return fmt.Errorf("mark %s opaque: %w", name, err)
						}
					}
				}
			case tar.TypeReg:
				fd, err := unix.Openat(dfd, base, unix.O_WRONLY|unix.O_CREAT|unix.O_EXCL|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0600)
				if err != nil {
					return err
				}
				out := os.NewFile(uintptr(fd), name)
				_, werr := io.Copy(out, tr)
				if werr == nil {
					werr = out.Chmod(os.FileMode(mode))
				}
				if err := errors.Join(werr, out.Close()); err != nil {
					return err
				}
			case tar.TypeSymlink:
				return unix.Symlinkat(h.Linkname, dfd, base)
			case tar.TypeLink:
				target := strings.TrimPrefix(h.Linkname, "./")
				if !upperRelPath(target) {
					return fmt.Errorf("hard link to %q", h.Linkname)
				}
				tdir := path.Dir(target)
				tfd, err := openBeneath(rootfd, orDot(tdir), unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW, 0)
				if err != nil {
					return errSymlink(upper, tdir, err)
				}
				defer unix.Close(tfd)
				// flags 0: a symlink at the target is linked itself, never followed.
				return unix.Linkat(tfd, path.Base(target), dfd, base, 0)
			case tar.TypeChar:
				if h.Devmajor != 0 || h.Devminor != 0 {
					return fmt.Errorf("a character device %d:%d", h.Devmajor, h.Devminor)
				}
				return unix.Mknodat(dfd, base, unix.S_IFCHR|0, 0)
			default:
				return fmt.Errorf("type %q is not adopted", string(h.Typeflag))
			}
			return nil
		}()
		if err != nil {
			return n, refuse(h.Name, err.Error())
		}
		n++
	}
	// Directory modes last (a 0555 directory would refuse its own members).
	for i := len(dirs) - 1; i >= 0; i-- {
		fd, err := openBeneath(rootfd, dirs[i].rel, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW, 0)
		if err != nil {
			return n, errSymlink(upper, dirs[i].rel, err)
		}
		err = unix.Fchmod(fd, dirs[i].mode)
		unix.Close(fd)
		if err != nil {
			return n, err
		}
	}
	return n, nil
}

func upperRelPath(p string) bool {
	if p == "" || strings.HasPrefix(p, "/") || path.Clean(p) != p {
		return false
	}
	for _, c := range strings.Split(p, "/") {
		if c == ".." || c == "." || c == "" {
			return false
		}
	}
	return true
}

// hasGitComponent: the slash-separated path P has a ".git" component.
func hasGitComponent(p string) bool {
	return slices.Contains(strings.Split(p, "/"), ".git")
}

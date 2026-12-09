package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

var (
	timeSince     = time.Since
	atomicTempAge = time.Minute
)

// killPoint SIGKILLs this process when the test names POINT
// (BUILD_SNAPSHOTTER_TEST_KILL_AT; a release has no test hooks). Under
// BUILD_SNAPSHOTTER_TEST_KILL_ONCE=DIR only the first process to reach the
// point dies (DIR/POINT.killed is created exclusively), so the request that
// checks the recovery is not killed in turn. journal-points exports every
// point (journalpoints.go, families daemon-*).
func killPoint(point string) {
	if testHook("KILL_AT") != point {
		return
	}
	if dir := testHook("KILL_ONCE"); dir != "" {
		f, err := os.OpenFile(filepath.Join(dir, strings.ReplaceAll(point, "/", "_")+".killed"), os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
		if err != nil {
			return
		}
		f.Close()
	}
	_ = syscall.Kill(os.Getpid(), syscall.SIGKILL)
	// The init of a PID namespace (the mount worker) ignores a SIGKILL sent
	// from inside it (measured: vfolder-mounted was claimed and the build
	// went on); it ends at once instead, which the kernel turns into the end
	// of every process of the namespace, as a SIGKILL from outside would.
	unix.Exit(137)
}

// recoveryPass is the automatic rerun of R4: at the daemon's start and every
// reap interval it finishes or undoes what a killed destructive action left.
// Every step takes the lock its action takes, without waiting (a busy
// project is retried next round), and is idempotent.
func recoveryPass(ctx context.Context, cfg *Config) {
	finishPurges(cfg)
	finishArchives(cfg)
	finishUps(ctx, cfg)
	finishReleases(ctx, cfg)
	reconcileTrains(cfg)
	finishPinCollections(cfg)
	sweepRejections(cfg)
	scanQueues(cfg)
	sweepMountPoints(cfg)
	sweepAtomicTemps(cfg)
	sweepGitLocks(cfg)
	sweepIncoming(cfg)
	sweepQuarantines(cfg)
	recoverFolders(ctx, cfg)
}

// --- down -purge ---------------------------------------------------------

// purgeDir holds one journal per `down -purge` in progress: the paths it
// removes, written before the first removal. A purge killed midway is rolled
// forward by finishPurges; `up` of the same name finishes it first.
func purgeDir(cfg *Config) string { return filepath.Join(cfg.State, "purges") }

func purgeJournalPath(cfg *Config, name string) string {
	return filepath.Join(purgeDir(cfg), name+".json")
}

type purgeJournal struct {
	Project string   `json:"project"`
	Paths   []string `json:"paths"`
}

func writePurgeJournal(cfg *Config, name string, paths []string) error {
	if err := os.MkdirAll(purgeDir(cfg), 0700); err != nil {
		return err
	}
	data, err := json.Marshal(purgeJournal{Project: name, Paths: paths})
	if err != nil {
		return err
	}
	return writeAtomic(purgeJournalPath(cfg, name), append(data, '\n'))
}

// runPurge removes every journaled path, then the journal: the roll-forward
// of a purge, the same code for the first run and every rerun.
func runPurge(cfg *Config, name string) error {
	data, err := os.ReadFile(purgeJournalPath(cfg, name))
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	var j purgeJournal
	if err := json.Unmarshal(data, &j); err != nil {
		return fmt.Errorf("purge journal %s: %w", purgeJournalPath(cfg, name), err)
	}
	for i, path := range j.Paths {
		if err := os.RemoveAll(path); err != nil {
			return fmt.Errorf("purge of project %s: remove %s: %w", name, path, err)
		}
		if i == 0 {
			killPoint("purge-removing")
		}
	}
	return os.Remove(purgeJournalPath(cfg, name))
}

// finishPurges rolls forward every purge a killed `down -purge` left, under
// the project's up lock (a project being brought up or down is left to that
// operation, which finishes it itself).
func finishPurges(cfg *Config) {
	entries, _ := os.ReadDir(purgeDir(cfg))
	for _, e := range entries {
		name, ok := strings.CutSuffix(e.Name(), ".json")
		if !ok {
			continue
		}
		if err := finishPurge(cfg, name); err != nil {
			logger.Warn("finishing an interrupted purge failed; retried next round", "project", name, "error", err)
		} else {
			logger.Warn("interrupted purge finished", "project", name)
		}
	}
}

func finishPurge(cfg *Config, name string) error {
	if _, err := os.Stat(purgeJournalPath(cfg, name)); errors.Is(err, os.ErrNotExist) {
		return nil
	}
	lock, err := upLock(cfg, name, "finishing a purge")
	if err != nil {
		return err
	}
	defer lock.Close()
	testPause("purge-finishing")
	return runPurge(cfg, name)
}

// --- up ------------------------------------------------------------------

// upDir holds one journal per `up` in progress. The up process holds the
// journal's flock for its whole life; a journal whose flock is free belongs
// to a killed up. finishUps rolls back the up of a project with no record
// (its claim, canonical repository and mirrors go, the name is free again:
// nothing was published) and rolls forward the up of a project with one
// (finishExistingUp).
func upDir(cfg *Config) string { return filepath.Join(cfg.State, "ups") }

func upJournalPath(cfg *Config, name string) string { return filepath.Join(upDir(cfg), name+".json") }

func upRollbackPaths(cfg *Config, name string) []string {
	p := &project{name: name, repo: filepath.Join(cfg.Projects, name+".git"), cfg: cfg}
	return []string{p.repo, p.repo + ".new", p.modulesDir(), p.liveModulesDir(), claimPath(cfg, name)}
}

// beginUpJournal writes and flocks the journal of a new project's up. The
// returned file is closed (and the journal removed) by endUpJournal.
func beginUpJournal(cfg *Config, name string) (*os.File, error) {
	if err := os.MkdirAll(upDir(cfg), 0700); err != nil {
		return nil, err
	}
	path := upJournalPath(cfg, name)
	file, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR|syscall.O_CLOEXEC, 0600)
	if err != nil {
		return nil, err
	}
	if err := unix.Flock(int(file.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
		file.Close()
		return nil, refusal{fmt.Errorf("project %s: another up is running (journal %s): %w", name, path, err)}
	}
	data, _ := json.Marshal(map[string]any{"project": name, "pid": os.Getpid(), "paths": upRollbackPaths(cfg, name)})
	if err := file.Truncate(0); err == nil {
		_, _ = file.WriteAt(append(data, '\n'), 0)
		_ = file.Sync()
	}
	return file, nil
}

func endUpJournal(file *os.File) {
	if file == nil {
		return
	}
	_ = os.Remove(file.Name())
	file.Close()
}

func finishUps(ctx context.Context, cfg *Config) {
	entries, _ := os.ReadDir(upDir(cfg))
	for _, e := range entries {
		name, ok := strings.CutSuffix(e.Name(), ".json")
		if !ok {
			continue
		}
		held, file, err := probeLease(upJournalPath(cfg, name))
		if err != nil || held || file == nil {
			continue
		}
		if _, err := os.Stat(filepath.Join(cfg.Projects, name+".json")); err == nil {
			// An up of a project with a record: rolled forward.
			if err := finishExistingUp(ctx, cfg, name); err != nil {
				logger.Warn("finishing a killed up failed; retried next round", "project", name, "error", err)
				file.Close()
				continue
			}
			_ = os.Remove(file.Name())
			file.Close()
			continue
		}
		lock, err := upLock(cfg, name, "rolling back a killed up")
		if err != nil {
			file.Close()
			continue
		}
		for _, path := range upRollbackPaths(cfg, name) {
			if err := os.RemoveAll(path); err != nil {
				logger.Warn("rolling back a killed up failed; retried next round", "project", name, "path", path, "error", err)
				lock.Close()
				file.Close()
				return
			}
		}
		auditLogger.Info("killed up of a new project rolled back", "project", name)
		logger.Warn("killed up of a new project rolled back", "project", name)
		_ = os.Remove(file.Name())
		file.Close()
		lock.Close()
	}
}

// finishExistingUp rolls forward an up of a project that has a record: the
// project is marked up (its record's file and epoch: the killed up's upload
// is gone), its train opened, and its generation restored by the same code
// as the restart policy's restore. A down after the killed up removed the
// journal, so a project the operator stopped is not brought back.
func finishExistingUp(ctx context.Context, cfg *Config, name string) error {
	lock, err := upLock(cfg, name, "finishing a killed up")
	if err != nil {
		return err
	}
	p, err := loadProject(cfg, name)
	if err == nil && p.state.Down {
		var state *os.File
		if state, err = stateLock(cfg, name, unix.LOCK_EX); err == nil {
			p.state.Down = false
			err = p.saveState()
			state.Close()
		}
	}
	if err == nil {
		if rerr := os.Remove(trainClosedPath(cfg, name)); rerr != nil && !errors.Is(rerr, os.ErrNotExist) {
			err = rerr
		}
	}
	lock.Close()
	if err != nil {
		return err
	}
	if p.file.Landing != nil {
		if err := restoreProject(ctx, cfg, name); err != nil {
			return err
		}
	}
	auditLogger.Info("killed up rolled forward: project up", "project", name, "epoch", p.state.Epoch)
	logger.Warn("killed up rolled forward: project up", "project", name, "epoch", p.state.Epoch)
	return nil
}

// dropKilledUp removes the journal of a killed up (flock free); down calls
// it under the up lock, so the operator's down supersedes the killed up.
func dropKilledUp(cfg *Config, name string) {
	held, file, err := probeLease(upJournalPath(cfg, name))
	if err != nil || held || file == nil {
		return
	}
	_ = os.Remove(file.Name())
	file.Close()
}

// --- stale git locks -------------------------------------------------------

// gitLockAge: a git process holds its lock for the length of one ref or
// config update; a lock this old belongs to a git killed outright (a host
// reset kills every git), and it would make every later update of that ref
// fail.
var gitLockAge = time.Hour

// sweepGitLocks removes *.lock files older than gitLockAge in the canonical
// repositories and the submodule mirrors: at their top level (packed-refs,
// HEAD, config, index) and under refs/, logs/ and worktrees/, each audited.
// gitRepos lists the canonical repositories and the submodule mirrors.
func gitRepos(cfg *Config) []string {
	if cfg.Projects == "" {
		return nil
	}
	repos, _ := filepath.Glob(filepath.Join(cfg.Projects, "*.git"))
	mods, _ := filepath.Glob(filepath.Join(cfg.Projects, "*.modules"))
	for _, dir := range mods {
		_ = filepath.WalkDir(dir, func(path string, d os.DirEntry, err error) error {
			if err == nil && d.IsDir() && strings.HasSuffix(path, ".git") {
				repos = append(repos, path)
				return filepath.SkipDir
			}
			return nil
		})
	}
	return repos
}

func sweepGitLocks(cfg *Config) {
	repos := gitRepos(cfg)
	remove := func(path string, info os.FileInfo) {
		if age := timeSince(info.ModTime()); age >= gitLockAge && os.Remove(path) == nil {
			auditLogger.Info("stale git lock removed", "path", path, "age_s", int(age.Seconds()))
			logger.Warn("stale git lock removed", "path", path, "age_s", int(age.Seconds()))
		}
	}
	for _, repo := range repos {
		top, _ := os.ReadDir(repo)
		for _, e := range top {
			if e.Type().IsRegular() && strings.HasSuffix(e.Name(), ".lock") {
				if info, err := e.Info(); err == nil {
					remove(filepath.Join(repo, e.Name()), info)
				}
			}
		}
		for _, sub := range []string{"refs", "logs", "worktrees"} {
			_ = filepath.WalkDir(filepath.Join(repo, sub), func(path string, d os.DirEntry, err error) error {
				if err != nil || !d.Type().IsRegular() || !strings.HasSuffix(path, ".lock") {
					return nil
				}
				if info, err := d.Info(); err == nil {
					remove(path, info)
				}
				return nil
			})
		}
	}
}

// --- down: release of the project's snapshots ----------------------------

func releaseDir(cfg *Config) string { return filepath.Join(cfg.State, "releases") }

func releaseJournalPath(cfg *Config, name string) string {
	return filepath.Join(releaseDir(cfg), name)
}

func beginRelease(cfg *Config, name string) error {
	if err := os.MkdirAll(releaseDir(cfg), 0700); err != nil {
		return err
	}
	return writeAtomic(releaseJournalPath(cfg, name), []byte("down\n"))
}

// finishReleases reruns the release of a down that was killed while it
// released the project's snapshots; a project brought up again meanwhile
// drops the journal (up removes it too).
func finishReleases(ctx context.Context, cfg *Config) {
	entries, _ := os.ReadDir(releaseDir(cfg))
	for _, e := range entries {
		name := e.Name()
		if strings.HasPrefix(name, ".") {
			continue
		}
		lock, err := upLock(cfg, name, "finishing a down")
		if err != nil {
			continue
		}
		p, err := loadProject(cfg, name)
		if err == nil && p.state.Down {
			n, rerr := releaseProjectSnapshots(ctx, cfg, name)
			if rerr != nil {
				logger.Warn("finishing an interrupted down failed; retried next round", "project", name, "error", rerr)
				lock.Close()
				continue
			}
			logger.Warn("interrupted down finished", "project", name, "released", n)
		}
		_ = os.Remove(releaseJournalPath(cfg, name))
		lock.Close()
	}
}

// reconcileTrains makes the train's closed flag agree with the project's
// record: up and down each write the record first and the flag second, so a
// kill between the two leaves them disagreeing, and the record wins.
func reconcileTrains(cfg *Config) {
	names, _ := projectNames(cfg)
	disagree := func(name string) bool {
		p, err := loadProject(cfg, name)
		_, serr := os.Stat(trainClosedPath(cfg, name))
		return err == nil && p.state.Down != (serr == nil)
	}
	for _, name := range names {
		// Checked without the lock first: the up lock is taken only for a
		// project that needs it, so up and down are not refused every round.
		if !disagree(name) {
			continue
		}
		lock, err := upLock(cfg, name, "reconciling the train")
		if err != nil {
			continue
		}
		p, err := loadProject(cfg, name)
		if err == nil {
			_, serr := os.Stat(trainClosedPath(cfg, name))
			closed := serr == nil
			switch {
			case p.state.Down && !closed:
				if writeAtomic(trainClosedPath(cfg, name), []byte("project is down\n")) == nil {
					logger.Warn("train of a down project was open (killed down); closed", "project", name)
				}
			// Not reopened when the record says up and the train is closed:
			// that is a down still draining or one that ran out of
			// publication_wait (slice harmless: the train stays closed until
			// down runs again or up reopens it). A killed up is rolled
			// forward by finishUps (its journal), which opens the train.
			}
		}
		lock.Close()
	}
}

// --- submodule pins ------------------------------------------------------

const pinsCollecting = "pins.collecting"

// finishPinCollections reruns pin collection for every project with a mirror
// whose collection was killed (pins.collecting left).
func finishPinCollections(cfg *Config) {
	names, _ := projectNames(cfg)
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil {
			continue
		}
		// A collection was killed (pins.collecting), or a receive was killed
		// between its ref and its pin (a ref without a pin: unused, it is
		// past retention and collected now).
		marked := false
		_ = filepath.WalkDir(p.modulesDir(), func(path string, d os.DirEntry, err error) error {
			if err != nil || marked {
				return filepath.SkipAll
			}
			if !d.IsDir() || !strings.HasSuffix(path, ".git") {
				return nil
			}
			if _, err := os.Stat(filepath.Join(path, pinsCollecting)); err == nil {
				marked = true
				return filepath.SkipAll
			}
			pins := readPins(path)
			refs, _ := gitIn(path, "for-each-ref", "--format=%(objectname)", "refs/pipeline/")
			for _, oid := range strings.Fields(refs) {
				if _, ok := pins[oid]; !ok {
					marked = true
					return filepath.SkipAll
				}
			}
			return filepath.SkipDir
		})
		if !marked {
			continue
		}
		if n, err := p.collectPins(); err != nil {
			logger.Warn("finishing an interrupted pin collection failed; retried next round", "project", name, "error", err)
		} else {
			logger.Warn("interrupted pin collection finished", "project", name, "dropped", n)
		}
	}
}

// --- rejected verification output ---------------------------------------

func sweepRejections(cfg *Config) {
	if cfg.Projects == "" {
		return
	}
	dirs, _ := filepath.Glob(filepath.Join(cfg.Projects, "*.rejected"))
	for _, dir := range dirs {
		tmps, _ := filepath.Glob(filepath.Join(dir, "*.log.tmp"))
		for _, tmp := range tmps {
			if info, err := os.Stat(tmp); err == nil && timeSince(info.ModTime()) >= atomicTempAge {
				if os.Remove(tmp) == nil {
					logger.Info("temporary of a killed rejection record removed", "path", tmp)
				}
			}
		}
		logs, _ := filepath.Glob(filepath.Join(dir, "*.log"))
		sort.Strings(logs)
		for len(logs) > cfg.verifyLogKeep() {
			_ = os.Remove(logs[0])
			logs = logs[1:]
		}
	}
}

// --- ticket queues -------------------------------------------------------

// scanQueues discards the tickets of dead holders in every queue, as the next
// arrival would; a queue nobody joins again is cleaned too.
func scanQueues(cfg *Config) {
	queues := []ticketQueue{publicationQueue(cfg)}
	names, _ := projectNames(cfg)
	for _, name := range names {
		queues = append(queues, trainQueue(cfg, name))
	}
	for _, q := range queues {
		if _, err := os.Stat(q.dir); err != nil {
			continue
		}
		if err := q.withLock(cfg, func() error { _, err := q.scan(); return err }); err != nil {
			logger.Warn("queue scan failed; retried next round", "queue", q.what, "error", err)
		}
	}
}

// --- transient mount points ----------------------------------------------

// sweepMountPoints removes empty mount points of transients whose lease is
// free or gone (the transient's process died before close). The lease is
// taken before the directory is made, so a live transient always holds it.
func sweepMountPoints(cfg *Config) {
	entries, _ := os.ReadDir(cfg.mountDir())
	for _, e := range entries {
		if !e.IsDir() {
			continue
		}
		held, file, err := probeLease(leasePath(cfg, e.Name()))
		if err != nil || held {
			continue
		}
		if os.Remove(filepath.Join(cfg.mountDir(), e.Name())) == nil {
			logger.Info("mount point of a dead transient removed", "path", filepath.Join(cfg.mountDir(), e.Name()))
		}
		if file != nil {
			file.Close()
		}
	}
}

// --- writeAtomic temporaries ---------------------------------------------

// sweepAtomicTemps removes the temporaries of writeAtomic that a kill
// between CreateTemp and Rename leaves (".<base>-<digits>") in the
// directories writeAtomic writes. Only files older than a minute are taken:
// a live writer renames its temporary within that time.
func sweepAtomicTemps(cfg *Config) {
	dirs := []string{cfg.State, cfg.lockDir(), purgeDir(cfg), releaseDir(cfg), filepath.Join(cfg.State, "runtime"),
		filepath.Join(cfg.State, "restore"), discardedDir(cfg), archiveDir(cfg),
		filepath.Join(cfg.lockDir(), "publication.queue"), cfg.Root,
		// The folders' records and journals (saveFolder, saveJournal,
		// saveCreateJournal, saveRestoreJournal, removeFolder): slice
		// folder-r4 found this directory unswept.
		cfg.folderStateDir()}
	// daemon.go:daemon writes the handover record (control+".handover") with
	// writeAtomic beside the control socket (B6, slice b6-gaps): a kill
	// between CreateTemp and Rename leaves ".control.sock.handover-<digits>"
	// there, so the control socket's directory is swept too.
	if cfg.Control != "" {
		dirs = append(dirs, filepath.Dir(cfg.Control))
	}
	if cfg.Projects != "" {
		dirs = append(dirs, cfg.Projects)
		mirrors, _ := filepath.Glob(filepath.Join(cfg.Projects, "*.modules", "*.git"))
		dirs = append(dirs, mirrors...)
	}
	names, _ := projectNames(cfg)
	for _, name := range names {
		dirs = append(dirs, trainQueue(cfg, name).dir)
	}
	// worktree.go:writeMountScan's ".mount-scan-<project>-<digits>.json"
	// beside the projects' layer stores: removed by its caller's defer, which
	// a kill skips (slice r4-chain).
	if cfg.WorktreeLayers != "" {
		entries, _ := os.ReadDir(cfg.WorktreeLayers)
		for _, e := range entries {
			n := e.Name()
			if !strings.HasPrefix(n, ".mount-scan-") || !strings.HasSuffix(n, ".json") || !e.Type().IsRegular() {
				continue
			}
			if info, err := e.Info(); err == nil && timeSince(info.ModTime()) >= atomicTempAge {
				if os.Remove(filepath.Join(cfg.WorktreeLayers, n)) == nil {
					logger.Info("stale mount scan removed", "path", filepath.Join(cfg.WorktreeLayers, n))
				}
			}
		}
	}
	for _, dir := range dirs {
		entries, _ := os.ReadDir(dir)
		for _, e := range entries {
			n := e.Name()
			if !strings.HasPrefix(n, ".") || !e.Type().IsRegular() || !atomicTempName(n) {
				continue
			}
			info, err := e.Info()
			if err != nil || timeSince(info.ModTime()) < atomicTempAge {
				continue
			}
			if os.Remove(filepath.Join(dir, n)) == nil {
				logger.Info("stale atomic-write temporary removed", "path", filepath.Join(dir, n))
			}
		}
	}
}

// atomicTempName matches ".<base>-<digits>" as os.CreateTemp names them.
func atomicTempName(n string) bool {
	i := strings.LastIndexByte(n, '-')
	if i <= 1 || i == len(n)-1 {
		return false
	}
	for _, c := range n[i+1:] {
		if c < '0' || c > '9' {
			return false
		}
	}
	return true
}

// --- spool temporaries ---------------------------------------------------

// sweepIncoming removes what a kill of spool (modules.go) between CreateTemp
// and its immediate unlink leaves in projects/.incoming. A live spool unlinks
// its file right after creating it, so any name older than atomicTempAge is a
// killed one; removing it twice is a no-op (R4, slice r4-none).
func sweepIncoming(cfg *Config) {
	if cfg.Projects == "" {
		return
	}
	dir := filepath.Join(cfg.Projects, ".incoming")
	entries, _ := os.ReadDir(dir)
	for _, e := range entries {
		if !e.Type().IsRegular() {
			continue
		}
		info, err := e.Info()
		if err != nil || timeSince(info.ModTime()) < atomicTempAge {
			continue
		}
		if os.Remove(filepath.Join(dir, e.Name())) == nil {
			logger.Info("stale spool file removed", "path", filepath.Join(dir, e.Name()))
		}
	}
}

// --- receiveObjectsFrom quarantines --------------------------------------

// sweepQuarantines removes what a kill of receiveObjectsFrom (project.go)
// leaves in a canonical repository or submodule mirror: its quarantine
// objects/incoming-* (removed by a defer the kill skips), and a pack moved
// into objects/pack without its .idx (the .idx is moved last; git ignores
// such a pack, nothing else removes it). Only what has not changed for
// gitLockAge is taken: a live index-pack writes its pack all along. The
// client resends the objects, so removing them loses nothing; a rerun is a
// no-op (R4, slice r4-none). exec -commit repositories are swept whole by
// sweepExecDirs.
func sweepQuarantines(cfg *Config) {
	for _, repo := range gitRepos(cfg) {
		store := filepath.Join(repo, "objects")
		quarantines, _ := filepath.Glob(filepath.Join(store, "incoming-*"))
		for _, q := range quarantines {
			if newestChange(q) >= gitLockAge && os.RemoveAll(q) == nil {
				logger.Warn("stale object quarantine removed", "path", q)
			}
		}
		packs, _ := filepath.Glob(filepath.Join(store, "pack", "*.pack"))
		for _, pack := range packs {
			base := strings.TrimSuffix(pack, ".pack")
			if _, err := os.Lstat(base + ".idx"); !errors.Is(err, os.ErrNotExist) {
				continue
			}
			if newestChange(pack) < gitLockAge {
				continue
			}
			// Its companions (.rev, .bitmap, .promisor) go with it; the
			// .pack last, so a kill here leaves a pack this pass sees again.
			others, _ := filepath.Glob(base + ".*")
			for _, o := range others {
				if o != pack {
					_ = os.Remove(o)
				}
			}
			if os.Remove(pack) == nil {
				logger.Warn("pack without index removed", "path", pack)
			}
		}
	}
}

// newestChange is the time since the newest modification of anything at or
// below path (0 when it cannot be read).
func newestChange(path string) time.Duration {
	newest := time.Duration(1<<63 - 1)
	err := filepath.WalkDir(path, func(_ string, d os.DirEntry, err error) error {
		if err != nil {
			return err
		}
		info, err := d.Info()
		if err != nil {
			return err
		}
		if age := timeSince(info.ModTime()); age < newest {
			newest = age
		}
		return nil
	})
	if err != nil {
		return 0
	}
	return newest
}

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

// Kill points of the daemon's destructive actions (R4, I5). Each is a place
// where a test SIGKILLs the process (BUILD_SNAPSHOTTER_TEST_KILL_AT=<point>)
// and then asserts that the automatic passes alone (the daemon's start and
// one maintenance round, recoveryPass) end in one terminal state.
// `journal-points` prints the list; the reviewer's inventory, not this list,
// is the source of truth for what must be covered.
type journalPoint struct {
	Function string // file.go:function
	Point    string
	Class    string // JOURNAL | IDEMPOTENT | GARBAGE
	Pass     string // the automatic pass that finishes it
}

const (
	passStart = "recoverStore at daemon start"
	passRound = "recoveryPass at daemon start and every reap interval"
	passLease = "dropStaleLeases every reap interval"
)

var journalPoints = []journalPoint{
	{"storeloss.go:writeStoreID", "storeid-pending", "JOURNAL", passStart},
	{"storeloss.go:writeStoreID", "storeid-store", "JOURNAL", passStart},
	{"storeloss.go:recoverStore", "store-record", "JOURNAL", passStart},
	{"storeloss.go:recoverStore", "store-reset", "JOURNAL", passStart},
	{"storeloss.go:recoverStore", "store-quota", "JOURNAL", passStart},
	{"storeloss.go:recoverStore", "store-id", "JOURNAL", passStart},
	{"storeloss.go:showRuntime", "atomic-temp:<project>.json", "IDEMPOTENT", passRound},
	{"compose.go:down", "down-state-saved", "JOURNAL", passRound + " (train-closed reconciled with the record)"},
	{"compose.go:down", "purge-journaled", "JOURNAL", passRound},
	{"compose.go:down", "purge-removing", "JOURNAL", passRound},
	{"compose.go:releaseProjectSnapshots", "down-released-one", "JOURNAL", passRound},
	{"compose.go:up", "up-journaled", "JOURNAL", passRound},
	{"compose.go:up", "up-canonical", "JOURNAL", passRound},
	{"compose.go:up", "up-state-saved", "JOURNAL", passRound + " (train-closed reconciled with the record)"},
	{"compose.go:claim", "atomic-temp:<project>.claim", "JOURNAL", passRound + " (up journal)"},
	{"compose.go:createCanonical", "canonical-staged", "JOURNAL", passRound + " (up journal rolls back <project>.git.new)"},
	{"daemon.go:daemon", "control-removed", "IDEMPOTENT", "daemon start"},
	{"gc.go:sweep", "sweep-removed", "IDEMPOTENT", "each snapshot removal is atomic; the next scheduled sweep takes the rest"},
	{"gc.go:sweep", "atomic-temp:maintenance.stamp", "IDEMPOTENT", passRound},
	{"gc.go:pruneLeases", "prune-lease-removed", "IDEMPOTENT", passLease},
	{"gc.go:safeRemove", "remove-snapshot-removed", "GARBAGE", passLease},
	{"modules.go:receiveModules", "modules-ref-created", "GARBAGE", "an unpinned ref is past retention: the next pin collection drops it"},
	{"modules.go:touchPin", "atomic-temp:pins.json", "IDEMPOTENT", passRound},
	{"modules.go:collectPins", "pins-collecting", "JOURNAL", passRound},
	{"modules.go:collectPins", "pins-ref-dropped", "JOURNAL", passRound},
	{"modules.go:collectPins", "pins-written", "JOURNAL", passRound},
	{"modules.go:liveCommits", "live-marker-removed", "IDEMPOTENT", passRound + " (pin collection)"},
	{"ops.go:writeAtomic", "atomic-temp", "GARBAGE", passRound},
	{"ops.go:openRotating", "log-rotating", "IDEMPOTENT", "openRotating at the next process start resumes from the free slot"},
	{"publication.go:countAdmission", "atomic-temp:admissions", "IDEMPOTENT", passRound},
	{"publication.go:publishHead", "atomic-temp:head", "IDEMPOTENT", passRound},
	{"publication.go:runBuild", "build-lease-left", "GARBAGE", passLease},
	{"publication.go:close", "transient-close", "GARBAGE", passRound + " (mount points) and " + passLease},
	{"reservation.go:enqueue", "ticket-created", "GARBAGE", passRound},
	{"reservation.go:enqueue", "atomic-temp:next", "IDEMPOTENT", passRound},
	{"reservation.go:release", "ticket-releasing", "GARBAGE", passRound},
	{"reservation.go:scan", "ticket-discarding", "IDEMPOTENT", passRound},
	{"reservation.go:write", "ticket-truncated", "GARBAGE", passRound},
	{"train.go:keepRejection", "rejection-tmp", "GARBAGE", passRound},
	{"train.go:keepRejection", "rejection-evicting", "IDEMPOTENT", passRound},
}

const (
	killAtEnv   = "BUILD_SNAPSHOTTER_TEST_KILL_AT"
	killOnceEnv = "BUILD_SNAPSHOTTER_TEST_KILL_ONCE"
)

// killPoint SIGKILLs this process when the test names POINT. Under
// BUILD_SNAPSHOTTER_TEST_KILL_ONCE=DIR only the first process to reach the
// point dies (DIR/POINT.killed is created exclusively), so the request that
// checks the recovery is not killed in turn.
func killPoint(point string) {
	if os.Getenv(killAtEnv) != point {
		return
	}
	if dir := os.Getenv(killOnceEnv); dir != "" {
		f, err := os.OpenFile(filepath.Join(dir, strings.ReplaceAll(point, "/", "_")+".killed"), os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
		if err != nil {
			return
		}
		f.Close()
	}
	_ = syscall.Kill(os.Getpid(), syscall.SIGKILL)
}

func printJournalPoints() {
	for _, p := range journalPoints {
		fmt.Fprintf(clientStdout, "%s\t%s\t%s\t%s\n", p.Function, p.Point, p.Class, p.Pass)
	}
}

// recoveryPass is the automatic rerun of R4: at the daemon's start and every
// reap interval it finishes or undoes what a killed destructive action left.
// Every step takes the lock its action takes, without waiting (a busy
// project is retried next round), and is idempotent.
func recoveryPass(ctx context.Context, cfg *Config) {
	finishPurges(cfg)
	finishUps(cfg)
	finishReleases(ctx, cfg)
	reconcileTrains(cfg)
	finishPinCollections(cfg)
	sweepRejections(cfg)
	scanQueues(cfg)
	sweepMountPoints(cfg)
	sweepAtomicTemps(cfg)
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

// --- up of a new project -------------------------------------------------

// upDir holds one journal per `up` of a project that has no record yet. The
// up process holds the journal's flock for its whole life; a journal whose
// flock is free belongs to a killed up, and finishUps rolls it back: the
// claim, the canonical repository and the mirrors it may have created go, so
// the name is free again (no record was written, so nothing was published).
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

func finishUps(cfg *Config) {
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
		lock, err := upLock(cfg, name, "rolling back a killed up")
		if err != nil {
			file.Close()
			continue
		}
		if _, err := os.Stat(filepath.Join(cfg.Projects, name+".json")); err == nil {
			// The record was written: the up got past its last journaled
			// step; what is left is reconciled by reconcileTrains.
			logger.Warn("interrupted up of a new project had written its record; journal dropped", "project", name)
		} else {
			for _, path := range upRollbackPaths(cfg, name) {
				if err := os.RemoveAll(path); err != nil {
					logger.Warn("rolling back a killed up failed; retried next round", "project", name, "path", path, "error", err)
					lock.Close()
					file.Close()
					return
				}
			}
			logger.Warn("interrupted up of a new project rolled back", "project", name)
		}
		_ = os.Remove(file.Name())
		file.Close()
		lock.Close()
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
			case !p.state.Down && closed:
				if os.Remove(trainClosedPath(cfg, name)) == nil {
					logger.Warn("train of an up project was closed (killed up); opened", "project", name)
				}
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
		filepath.Join(cfg.lockDir(), "publication.queue"), cfg.Root}
	if cfg.Projects != "" {
		dirs = append(dirs, cfg.Projects)
		mirrors, _ := filepath.Glob(filepath.Join(cfg.Projects, "*.modules", "*.git"))
		dirs = append(dirs, mirrors...)
	}
	names, _ := projectNames(cfg)
	for _, name := range names {
		dirs = append(dirs, trainQueue(cfg, name).dir)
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

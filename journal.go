package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"syscall"
	"time"
)

var (
	timeSince     = time.Since
	atomicTempAge = time.Minute
)

// Kill points of the daemon's destructive actions (R4, I5). Each is a place
// where a test SIGKILLs the process (BUILD_SNAPSHOTTER_TEST_KILL_AT=<point>)
// and then asserts that the automatic passes alone (the daemon's start and
// one maintenance round) end in one terminal state. `journal-points` prints
// the list; the inventory, not this list, is the source of truth for what
// must be covered.
type journalPoint struct {
	Function string // file.go:function
	Point    string
	Class    string // JOURNAL | IDEMPOTENT | GARBAGE
	Pass     string // the automatic pass that finishes it
}

var journalPoints = []journalPoint{
	{"storeloss.go:writeStoreID", "storeid-pending", "JOURNAL", "recoverStore at daemon start"},
	{"storeloss.go:writeStoreID", "storeid-store", "JOURNAL", "recoverStore at daemon start"},
	{"storeloss.go:recoverStore", "store-record", "JOURNAL", "recoverStore at daemon start"},
	{"storeloss.go:recoverStore", "store-reset", "JOURNAL", "recoverStore at daemon start"},
	{"storeloss.go:recoverStore", "store-quota", "JOURNAL", "recoverStore at daemon start"},
	{"storeloss.go:recoverStore", "store-id", "JOURNAL", "recoverStore at daemon start"},
	{"compose.go:down", "purge-journaled", "JOURNAL", "finishPurges at daemon start and every reap interval"},
	{"compose.go:down", "purge-removing", "JOURNAL", "finishPurges at daemon start and every reap interval"},
	{"ops.go:writeAtomic", "atomic-temp", "GARBAGE", "sweepAtomicTemps at daemon start and every reap interval"},
}

const killAtEnv = "BUILD_SNAPSHOTTER_TEST_KILL_AT"

// killPoint SIGKILLs this process when the test names POINT.
func killPoint(point string) {
	if os.Getenv(killAtEnv) == point {
		_ = syscall.Kill(os.Getpid(), syscall.SIGKILL)
	}
}

func printJournalPoints() {
	for _, p := range journalPoints {
		fmt.Fprintf(clientStdout, "%s\t%s\t%s\t%s\n", p.Function, p.Point, p.Class, p.Pass)
	}
}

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
	return runPurge(cfg, name)
}

// sweepAtomicTemps removes the temporaries of writeAtomic that a kill
// between CreateTemp and Rename leaves (".<base>-<random>") in the state
// directories the daemon owns. Only files older than a minute are taken: a
// live writer renames its temporary within that time.
func sweepAtomicTemps(cfg *Config) {
	dirs := []string{cfg.State, cfg.lockDir(), purgeDir(cfg), filepath.Join(cfg.State, "runtime"), cfg.Projects, cfg.Root}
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

package engine

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime/debug"
	"strconv"
	"strings"
	"syscall"
	"time"
)

// Release identity, set by install.sh:
// go build -ldflags "-X build-snapshotter/internal/engine.releaseCommit=<12 hex>
// -X build-snapshotter/internal/engine.releaseDate=<UTC>".
// A plain `go build` in a checkout falls back to the VCS stamp Go embeds.
var releaseCommit, releaseDate string

func releaseID() (commit, date string) {
	commit, date = releaseCommit, releaseDate
	dirty := false
	if info, ok := debug.ReadBuildInfo(); ok && commit == "" {
		for _, s := range info.Settings {
			switch s.Key {
			case "vcs.revision":
				commit = s.Value
			case "vcs.time":
				date = s.Value
			case "vcs.modified":
				dirty = s.Value == "true"
			}
		}
	}
	if len(commit) > 12 {
		commit = commit[:12]
	}
	if commit == "" {
		commit = "unknown"
	} else if dirty {
		commit += "+dirty"
	}
	if date == "" {
		date = "unknown"
	}
	return commit, date
}

func printVersion() {
	commit, date := releaseID()
	hooks := "off"
	if testHooksBuilt {
		hooks = "on"
	}
	fmt.Fprintf(clientStdout, "%s commit=%s built=%s state_format=%d testhooks=%s\n", programName(), commit, date, stateFormatVersion, hooks)
}

// stateFormatVersion is the format of the state directory this release
// reads and writes, recorded in <state>/format_version by init and by the
// daemon's start. A state without the file predates the record and is
// format 1.
const stateFormatVersion = 1

// stateMigrations[N] turns a state of format N into format N+1. A release
// that raises stateFormatVersion adds the step from the previous format.
// A step must be idempotent: the daemon records format N+1 only after the
// step returned, so a daemon killed inside it runs it again at its next start.
var stateMigrations = map[int]func(*Config) error{}

func formatVersionPath(cfg *Config) string { return filepath.Join(cfg.State, "format_version") }
func formatJournalPath(cfg *Config) string { return filepath.Join(cfg.State, "format_migrations.log") }
func unsupportedFormat(found string) error {
	commit, _ := releaseID()
	return refusal{fmt.Errorf("state format %s is not supported by this release (%s reads format %d and migrates older ones at the daemon's start): "+
		"activate a release that supports format %s", found, commit, stateFormatVersion, found)}
}

// readStateFormat returns the recorded format (1 when no record exists) and
// whether a record exists; a record that is not a positive number is an
// unsupported format.
func readStateFormat(cfg *Config) (int, bool, error) {
	data, err := os.ReadFile(formatVersionPath(cfg))
	if errors.Is(err, os.ErrNotExist) {
		return 1, false, nil
	}
	if err != nil {
		return 0, false, fmt.Errorf("state format: read %s: %w", formatVersionPath(cfg), err)
	}
	text := strings.TrimSpace(string(data))
	v, err := strconv.Atoi(text)
	if err != nil || v < 1 {
		return 0, true, unsupportedFormat(strconv.Quote(text))
	}
	return v, true, nil
}

// checkStateFormat is the check of every command but the daemon's: the state
// must be in this release's format (an older one is migrated by the daemon
// at its start, not by an operator command).
func checkStateFormat(cfg *Config) (int, error) {
	v, _, err := readStateFormat(cfg)
	switch {
	case err != nil:
		return 0, err
	case v > stateFormatVersion:
		return v, unsupportedFormat(strconv.Itoa(v))
	case v < stateFormatVersion:
		return v, refusal{fmt.Errorf("state format %d predates this release's format %d: the daemon migrates it at its start", v, stateFormatVersion)}
	}
	return v, nil
}

// migrateState brings the state to this release's format at the daemon's
// start (see migrateStateTo).
func migrateState(cfg *Config) error {
	return migrateStateTo(cfg, stateFormatVersion, stateMigrations)
}

// migrateStateTo runs the steps from the recorded format to target, one at
// a time: each step is logged (audit log and <state>/format_migrations.log,
// "from=N to=N+1 started|done") and the new format is recorded atomically
// only after the step succeeded. A format newer than target, or one without
// a step, is an unsupported format (a refusal), and nothing is changed.
func migrateStateTo(cfg *Config, target int, steps map[int]func(*Config) error) error {
	v, recorded, err := readStateFormat(cfg)
	if err != nil {
		return err
	}
	if v > target {
		return unsupportedFormat(strconv.Itoa(v))
	}
	for k := v; k < target; k++ {
		if steps[k] == nil {
			return unsupportedFormat(strconv.Itoa(v))
		}
	}
	for ; v < target; v++ {
		if err := journalFormat(cfg, v, "started"); err != nil {
			return err
		}
		logger.Info("state format migration started", "from", v, "to", v+1)
		if err := steps[v](cfg); err != nil {
			_ = journalFormat(cfg, v, "failed: "+err.Error())
			return fmt.Errorf("state format migration from %d to %d: %w", v, v+1, err)
		}
		if err := writeAtomic(formatVersionPath(cfg), []byte(strconv.Itoa(v+1)+"\n")); err != nil {
			return fmt.Errorf("state format migration from %d to %d: record format %d: %w", v, v+1, v+1, err)
		}
		recorded = true
		if err := journalFormat(cfg, v, "done"); err != nil {
			return err
		}
		logger.Info("state format migrated", "from", v, "to", v+1)
	}
	if !recorded {
		return writeAtomic(formatVersionPath(cfg), []byte(strconv.Itoa(v)+"\n"))
	}
	return nil
}

// journalFormat appends one migration line to <state>/format_migrations.log,
// bounded like the other logs (B6, slice b6-gaps): past
// migrations_log_max_bytes (0: 1 MiB) the journal is rotated to
// format_migrations.log.1 (one generation kept, as rotate_log caps the other
// logs), so a step that keeps failing adds lines at every daemon start but
// cannot grow the file without bound.
func journalFormat(cfg *Config, from int, what string) error {
	path := formatJournalPath(cfg)
	if info, err := os.Stat(path); err == nil && info.Size() >= cfg.migrationsLogMaxBytes() {
		// The rename is the rotation: the append below recreates the journal.
		// A kill between the two leaves .1 holding the old lines, which the
		// next rotation replaces again: one generation is kept, never more.
		if err := os.Rename(path, path+".1"); err != nil && !errors.Is(err, os.ErrNotExist) {
			return fmt.Errorf("state format journal: rotate %s: %w", path, err)
		}
	}
	f, err := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0600)
	if err != nil {
		return fmt.Errorf("state format journal: %w", err)
	}
	commit, _ := releaseID()
	_, werr := fmt.Fprintf(f, "%s release=%s from=%d to=%d %s\n", time.Now().UTC().Format(time.RFC3339), commit, from, from+1, what)
	return errors.Join(werr, f.Sync(), f.Close())
}

// daemonRecord is what the running daemon says about itself, in
// <state>/daemon.json, written at its start; status reports it.
type daemonRecord struct {
	PID     int    `json:"pid"`
	Started string `json:"started"`
	Release string `json:"release"`
}

const daemonPIDEnv = "BUILD_SNAPSHOTTER_DAEMON_PID"

func daemonRecordPath(cfg *Config) string { return filepath.Join(cfg.State, "daemon.json") }

func writeDaemonRecord(cfg *Config) error {
	commit, _ := releaseID()
	data, _ := json.Marshal(daemonRecord{PID: os.Getpid(), Started: time.Now().UTC().Format(time.RFC3339), Release: commit})
	return writeAtomic(daemonRecordPath(cfg), append(data, '\n'))
}

// daemonFacts adds the daemon's identity to status facts: release (of this
// binary), daemon_release, daemon_pid, daemon_started and
// daemon_uptime_seconds, or daemon_pid=none when no live daemon wrote the record.
func daemonFacts(cfg *Config, facts map[string]any) {
	commit, _ := releaseID()
	facts["release"] = commit
	facts["state_format_version"] = stateFormatVersion
	facts["daemon_pid"] = "none"
	data, err := os.ReadFile(daemonRecordPath(cfg))
	if err != nil {
		return
	}
	var rec daemonRecord
	if json.Unmarshal(data, &rec) != nil || rec.PID <= 0 {
		facts["daemon_record_error"] = "unreadable " + daemonRecordPath(cfg)
		return
	}
	// Run by the daemon (a client's status), the request is in its own PID
	// namespace and the daemon tells its pid; run by an operator, the
	// recorded pid must be alive.
	told := os.Getenv(daemonPIDEnv) == strconv.Itoa(rec.PID)
	if err := syscall.Kill(rec.PID, 0); !told && errors.Is(err, syscall.ESRCH) {
		facts["daemon_record_stale"] = fmt.Sprintf("pid %d recorded in %s is not running", rec.PID, daemonRecordPath(cfg))
		return
	}
	facts["daemon_pid"] = rec.PID
	facts["daemon_release"] = rec.Release
	facts["daemon_started"] = rec.Started
	if t, err := time.Parse(time.RFC3339, rec.Started); err == nil {
		facts["daemon_uptime_seconds"] = int(time.Since(t).Seconds())
	}
}

// readStateFormatBounded reads the state format within the fsguard's bound; a read that
// does not answer is a refusal naming the hang (the daemon then refuses
// every request with it).
func readStateFormatBounded(cfg *Config) (int, bool, error) {
	type format struct {
		v        int
		recorded bool
	}
	f, err := boundedFS("read the state format "+formatVersionPath(cfg), cfg.fsTimeout(), func() (format, error) {
		v, recorded, err := readStateFormat(cfg)
		return format{v, recorded}, err
	})
	if errors.Is(err, errFSUnresponsive) {
		return 0, false, refusal{fmt.Errorf("state format: %w", err)}
	}
	return f.v, f.recorded, nil // other errors: migrateState reports them
}

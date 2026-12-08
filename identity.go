package main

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
// go build -ldflags "-X main.releaseCommit=<12 hex> -X main.releaseDate=<UTC>".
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
	fmt.Fprintf(clientStdout, "build-snapshotter commit=%s built=%s state_format=%d testhooks=%s\n", commit, date, stateFormatVersion, hooks)
}

// stateFormatVersion is the format of the state directory this release
// reads and writes, recorded in <state>/format_version by init and by the
// daemon's start. A state without the file predates the record and is
// format 1.
const stateFormatVersion = 1

func formatVersionPath(cfg *Config) string { return filepath.Join(cfg.State, "format_version") }

// checkStateFormat refuses a state directory written in a format this
// release does not know (a newer release's, or a damaged record), instead
// of misreading it.
func checkStateFormat(cfg *Config) (int, error) {
	data, err := os.ReadFile(formatVersionPath(cfg))
	if errors.Is(err, os.ErrNotExist) {
		return stateFormatVersion, nil
	}
	if err != nil {
		return 0, fmt.Errorf("state format check: read %s: %w", formatVersionPath(cfg), err)
	}
	v, err := strconv.Atoi(strings.TrimSpace(string(data)))
	commit, _ := releaseID()
	if err != nil || v != stateFormatVersion {
		return 0, fmt.Errorf("state format check: %s records state format %s; release %s reads only format %d: refusing to read this state "+
			"(it was written by another release: activate a release of that format)", formatVersionPath(cfg), strings.TrimSpace(string(data)), commit, stateFormatVersion)
	}
	return v, nil
}

func writeStateFormat(cfg *Config) error {
	if _, err := os.Stat(formatVersionPath(cfg)); err == nil {
		return nil
	}
	return writeAtomic(formatVersionPath(cfg), []byte(strconv.Itoa(stateFormatVersion)+"\n"))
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

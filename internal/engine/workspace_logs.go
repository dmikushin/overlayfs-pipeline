package engine

// `workspace logs NAME` (WORKSPACE-SPEC §4): the container's stdout and
// stderr, then the exit result systemd recorded for its unit. `up` starts the
// unit with StandardOutput/StandardError appending to the caller's own log
// file (workspaceLogPath), so the output is the unit's own and is readable by
// the caller alone; it cannot come from `journalctl --user` here, because the
// manager keeps user units' output in the system journal unless journald splits
// by uid, and that journal is not readable by the user who owns the unit.
// Only the caller's own record is read: a record of another uid is refused
// before any file of it is opened.

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
)

// workspaceLogPath is the file the container's unit appends its output to:
// <runtime>/NAME.log, created by the caller's own systemd user manager.
func workspaceLogPath(name string) (string, error) {
	dir, err := workspaceRuntimeDir()
	if err != nil {
		return "", err
	}
	return filepath.Join(dir, name+".log"), nil
}

// workspaceLogTail is the last LIMIT bytes of the container's unit log, without its trailing newline, or a
// line naming the file when the unit wrote nothing: a failed start reports what the unit itself said.
func workspaceLogTail(name string, limit int) string {
	path, err := workspaceLogPath(name)
	if err != nil {
		return "no output"
	}
	b, err := os.ReadFile(path)
	if err != nil || len(b) == 0 {
		return "no output (the unit wrote nothing; log " + path + ")"
	}
	if len(b) > limit {
		b = b[len(b)-limit:]
	}
	return strings.TrimRight(string(b), "\n")
}

// workspaceLogsArgs parses `logs NAME`.
func workspaceLogsArgs(ctx context.Context, args []string) error {
	if len(args) != 1 || strings.HasPrefix(args[0], "-") {
		return usageError{errors.New("workspace logs takes one container name")}
	}
	return workspaceLogs(ctx, args[0])
}

// workspaceLogs prints the unit's recorded output and the exit result.
func workspaceLogs(ctx context.Context, name string) error {
	if !workspaceName.MatchString(name) {
		return usageError{fmt.Errorf("container name %q must match %s", name, workspaceName)}
	}
	rec, err := loadWorkspaceRecord(name)
	if err != nil {
		return err
	}
	if rec == nil {
		return fmt.Errorf("workspace: container %s does not exist", name)
	}
	if rec.UID != os.Getuid() {
		return fmt.Errorf("workspace: container %s belongs to uid %d, not to the caller (uid %d)", name, rec.UID, os.Getuid())
	}
	path, err := workspaceLogPath(name)
	if err != nil {
		return err
	}
	f, err := os.Open(path)
	switch {
	case err == nil:
		_, cerr := io.Copy(os.Stdout, f)
		f.Close()
		if cerr != nil {
			return fmt.Errorf("workspace: container %s: reading %s: %w", name, path, cerr)
		}
	case errors.Is(err, os.ErrNotExist):
		fmt.Fprintf(os.Stdout, "unit %s: no output recorded (%s does not exist yet)\n", rec.Unit, path)
	default:
		return fmt.Errorf("workspace: container %s: reading %s: %w", name, path, err)
	}
	st, err := workspaceUnitShow(ctx, rec.Unit)
	if err != nil {
		return err
	}
	if st["LoadState"] == "not-found" {
		fmt.Fprintf(os.Stdout, "unit %s: not known to systemd (never started under this name, or reset since)\n", rec.Unit)
		return nil
	}
	state, result, status := st["ActiveState"], st["Result"], st["ExecMainStatus"]
	if state == "" {
		state = "unknown"
	}
	if result == "" {
		result = "unknown"
	}
	if status == "" {
		status = "unknown"
	}
	fmt.Fprintf(os.Stdout, "exit: result=%s status=%s state=%s\n", result, status, state)
	return nil
}

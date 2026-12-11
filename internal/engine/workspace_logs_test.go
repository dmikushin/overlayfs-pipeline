package engine

// `workspace logs NAME` (WORKSPACE-SPEC §4): the output the container's unit
// recorded, and the exit result systemd holds, for the caller who owns the
// container only.

import (
	"context"
	"os"
	"strings"
	"testing"
)

// logsRecord writes NAME's record for uid UID.
func logsRecord(t *testing.T, name string, uid int) {
	t.Helper()
	if err := saveWorkspaceRecord(&workspaceRecord{Name: name, UID: uid, Unit: workspaceUnit(name)}); err != nil {
		t.Fatal(err)
	}
}

// writeUnitLog puts TEXT in the caller's log file for NAME, as the unit's
// StandardOutput=append: does.
func writeUnitLog(t *testing.T, name, text string) string {
	t.Helper()
	path, err := workspaceLogPath(name)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte(text), 0600); err != nil {
		t.Fatal(err)
	}
	return path
}

func TestWorkspaceLogsPrintsOutputAndResult(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	logsRecord(t, "c1", os.Getuid())
	// The scripted manager knows c1 as failed: Result=exit-code, status 1.
	rmUnit(t, f, workspaceUnit("c1"), "failed")
	writeUnitLog(t, "c1", "container-c1-started\n")

	out, err := captureStdout(func() error { return workspaceLogs(context.Background(), "c1") })
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(out, "container-c1-started") {
		t.Fatalf("logs printed %q, want the unit's output", out)
	}
	if !strings.Contains(out, "result=exit-code status=1 state=failed") {
		t.Fatalf("logs printed %q, want the recorded exit result", out)
	}
}

func TestWorkspaceLogsWithoutOutput(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	logsRecord(t, "c1", os.Getuid())
	rmUnit(t, f, workspaceUnit("c1"), "inactive")

	out, err := captureStdout(func() error { return workspaceLogs(context.Background(), "c1") })
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(out, "no output recorded") {
		t.Fatalf("logs without a log file printed %q", out)
	}
	if !strings.Contains(out, "result=success status=0 state=inactive") {
		t.Fatalf("logs printed %q, want the recorded exit result", out)
	}
}

func TestWorkspaceLogsUnknownUnit(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	logsRecord(t, "k1", os.Getuid())
	rmUnit(t, f, "overlayfs-workspace-other.service", "inactive") // k1 is not in the units file
	writeUnitLog(t, "k1", "output-without-a-unit\n")

	out, err := captureStdout(func() error { return workspaceLogs(context.Background(), "k1") })
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(out, "output-without-a-unit") || !strings.Contains(out, "not known to systemd") {
		t.Fatalf("logs of a unit systemd does not know printed %q", out)
	}
	if strings.Contains(out, "result=") {
		t.Fatalf("logs printed an exit result for a unit systemd does not know: %q", out)
	}
}

func TestWorkspaceLogsRefusesAnotherCaller(t *testing.T) {
	f := newWorkspaceFixture(t)
	f.setenv()
	logsRecord(t, "c1", os.Getuid()+1)
	// The file is there: it is the ownership check that must refuse, not its absence.
	writeUnitLog(t, "c1", "another-caller's-output\n")

	if err := workspaceLogs(context.Background(), "c1"); err == nil || !strings.Contains(err.Error(), "belongs to uid") {
		t.Fatalf("logs of another caller's container: %v", err)
	}
	out, err := captureStdout(func() error { return workspaceLogs(context.Background(), "c1") })
	if err == nil || out != "" {
		t.Fatalf("logs of another caller's container printed %q (%v)", out, err)
	}
	if err := workspaceLogs(context.Background(), "absent"); err == nil || !strings.Contains(err.Error(), "does not exist") {
		t.Fatalf("logs of an absent container: %v", err)
	}
}

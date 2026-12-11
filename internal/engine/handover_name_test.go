package engine

import (
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"
)

// handoverFakeDaemon is the stand-in daemon of TestHandoverFindsDaemonInstalledAsWorkspaced:
// the test binary copied into a release and started with argv[0] =
// PREFIX/current/workspaced and argv[1] = "daemon", as the unit starts the real one. The
// command finds serving daemons by that argv, and a plain process is what it must find, not
// an interpreter standing in for one (a script's /proc cmdline starts with its interpreter).
func handoverFakeDaemon() {
	if os.Getenv("HANDOVER_TEST_FAKE_DAEMON") != "1" {
		return
	}
	time.Sleep(time.Minute)
	os.Exit(0)
}

// A release's daemon runs PREFIX/current/workspaced: R3 split the engine into two programs,
// and the unit's ExecStart is `@PREFIX@/current/workspaced daemon`. handoverCommand has to
// find that process by that name -- activation runs `workspaced handover PREFIX` while the
// old daemon still serves, so a lookup by the retired binary name finds no entry at all
// (filed 2026-12-11: `lstat .../build-snapshotter: no such file or directory` on a freshly
// installed release).
func TestHandoverFindsDaemonInstalledAsWorkspaced(t *testing.T) {
	self, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	prefix := t.TempDir()
	release := filepath.Join(prefix, "releases", "21e9433aaaaa")
	if err := os.MkdirAll(release, 0o755); err != nil {
		t.Fatal(err)
	}
	exe := filepath.Join(release, "workspaced")
	data, err := os.ReadFile(self)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(exe, data, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(release, filepath.Join(prefix, "current")); err != nil {
		t.Fatal(err)
	}
	entry := filepath.Join(prefix, "current", "workspaced")
	daemon := &exec.Cmd{
		Path:   entry,
		Args:   []string{entry, "daemon", "-config", filepath.Join(prefix, "missing.json")},
		Env:    append(os.Environ(), "HANDOVER_TEST_FAKE_DAEMON=1"),
		Stdout: io.Discard,
		Stderr: io.Discard,
	}
	if err := daemon.Start(); err != nil {
		t.Fatal(err)
	}
	defer func() {
		_ = daemon.Process.Kill()
		_ = daemon.Wait()
	}()

	// handoverCommand reports through os.Stderr.
	log, err := os.Create(filepath.Join(prefix, "handover.stderr"))
	if err != nil {
		t.Fatal(err)
	}
	old := os.Stderr
	os.Stderr = log
	herr := handoverCommand([]string{prefix})
	os.Stderr = old
	log.Close()
	out, err := os.ReadFile(log.Name())
	if err != nil {
		t.Fatal(err)
	}

	// The daemon must be found: its config is unreadable, so the command reports that daemon
	// and fails without signalling it. The message names its pid.
	want := "daemon pid " + strconv.Itoa(daemon.Process.Pid)
	if !strings.Contains(string(out), want) {
		t.Fatalf("handover did not find the daemon started as %s (want %q in its report): %q", entry, want, out)
	}
	if herr == nil || exitCode(herr) != int(exitFailure) {
		t.Fatalf("handoverCommand = %v (exit %d), want a failure: the daemon it found has no readable config", herr, exitCode(herr))
	}
}

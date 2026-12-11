//go:build testhooks

package engine

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"

	"golang.org/x/sys/unix"
)

// The test harness's build (go build -tags testhooks): hook points read
// BUILD_SNAPSHOTTER_TEST_<NAME> from the environment, and file hooks from
// test-hooks/<NAME> next to the config, which only the harness writes into
// its disposable config directory. Never installed (install.sh builds
// without the tag).

const testHooksBuilt = true

func testHook(name string) string { return os.Getenv(testHookPrefix + name) }

func testHookFile(cfg *Config, name string) string {
	data, err := os.ReadFile(filepath.Join(filepath.Dir(cfg.path), "test-hooks", name))
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(data))
}

// scrubEnv keeps the environment unchanged: a test build carries every hook,
// and its harness sets them for the processes it starts.
func scrubEnv(env []string) []string { return env }

// testHookPrefix is the daemon's test hook variables' prefix (testHook).
const testHookPrefix = "BUILD_SNAPSHOTTER_TEST_"

// testHookEnv is the variable of a kill hook, as journal-points prints it.
func testHookEnv(name string) string { return name }

// jobTrace appends the start of the folder job OP of folder ID to the file
// test-hooks/JOB_TRACE names, and returns what appends its end to the same
// file (nothing when the start was not traced): "EVENT PID MONO_NS ID OP",
// one O_APPEND write per line. The harness reads the intervals and checks
// that no two jobs of one folder overlap (folder_s3_acceptance.py --only
// joblock).
func jobTrace(cfg *Config, id, op string) (end func()) {
	path := testHookFile(cfg, "JOB_TRACE")
	if path == "" {
		return func() {}
	}
	write := func(event string) {
		var ts unix.Timespec
		_ = unix.ClockGettime(unix.CLOCK_MONOTONIC, &ts)
		f, err := os.OpenFile(path, os.O_WRONLY|os.O_APPEND|os.O_CREATE, 0600)
		if err != nil {
			return
		}
		defer f.Close()
		_, _ = fmt.Fprintf(f, "%s %d %d %s %s\n", event, os.Getpid(), ts.Nano(), id, op)
	}
	write("start")
	return func() { write("end") }
}

// jobGate holds a job of operation OP until the harness lets it go:
// test-hooks/JOB_GATE holds "PATH OP"; the job takes a shared flock on PATH,
// which the harness holds exclusively. Jobs of other operations pass.
func jobGate(cfg *Config, op string) {
	path, gated, _ := strings.Cut(testHookFile(cfg, "JOB_GATE"), " ")
	if path == "" || gated != op {
		return
	}
	// test-hooks/JOB_STUBBORN = OP: the gated job first starts a child in a
	// session of its own that ignores SIGTERM and SIGINT, a child that does
	// not end on them (cancelFolderJobOnSignal must SIGKILL it); its pid goes
	// to test-hooks/JOB_STUBBORN.pid.
	if testHookFile(cfg, "JOB_STUBBORN") == op {
		child := sessionCommand("/bin/sh", "-c", `trap "" TERM INT; exec sleep 600`)
		if child.Start() == nil {
			_ = os.WriteFile(filepath.Join(filepath.Dir(cfg.path), "test-hooks", "JOB_STUBBORN.pid"), []byte(fmt.Sprintln(child.Process.Pid)), 0644)
		}
	}
	f, err := os.Open(path)
	if err != nil {
		return
	}
	defer f.Close()
	// The runtime's preemption signal interrupts the blocking flock (EINTR).
	for unix.Flock(int(f.Fd()), unix.LOCK_SH) == unix.EINTR {
	}
}

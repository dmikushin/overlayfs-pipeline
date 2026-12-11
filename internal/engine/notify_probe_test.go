package engine

// The main-pid handover probe on a real systemd manager (review F5). Its three roles, chosen by
// environment:
//
//   - the runner (NOTIFY_PROBE_RUNS=N): run RUNS disposable units of THIS test binary under
//     `systemd-run -p Type=simple -p NotifyAccess=all`, one per iteration, and require that
//     systemd keeps every one active with the child as its main process. sudo is passwordless
//     and limited to the one unit name below.
//   - the unit's main process (NOTIFY_PROBE_ROLE=parent): starts a child in the same cgroup;
//     the child announces itself with sdNotify("MAINPID=<child>\nREADY=1") (MAINPID, READY,
//     then BARRIER=1) and tells the parent, which exits at once.
//   - the child (NOTIFY_PROBE_ROLE=child): sends that state, writes its pid for the runner, then
//     serves until stopped. NOTIFY_PROBE_NOBARRIER=1 sends the state without the barrier, as
//     the code did between f1efa75 and the fix.
//
// Outside the runner role the test skips: it needs a systemd manager and sudo.
//
// Measured on main (2026-12-11, systemd 261): mode=barrier total=5 kept=5 lost=0. What the probe
// proves: the unit is LOST on every run (5/5) when the main process exits at once without waiting
// for the child's notify — the f1efa75 shape, and also a main process killed right after the
// child's notify returns when sdNotify's barrier is refused (both BARRIER sends are masked by the
// runner's `|` and a short write of MAINPID= can still be in effect, so the unit's state depends
// only on what has reached systemd by the main's exit). A main that waits for the child's notify
// and exits normally keeps the unit even with no barrier at all (5/5): BARRIER=1 is what makes
// the wait mean "MAINPID= is in effect" (the pipe's write end comes back after every earlier
// message was handled), which is what the daemon's handover needs before it overwrites the pid
// file and signals its predecessor.

import (
	"bufio"
	"bytes"
	"fmt"
	"os"
	"os/exec"
	"strconv"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// notifyProbeUnit is the disposable unit's name; sudo is granted for it only.
const notifyProbeUnit = "overlayfs-pipeline-rehearsal-probe"

func TestNotifyProbe(t *testing.T) {
	if runs := os.Getenv("NOTIFY_PROBE_RUNS"); runs != "" {
		n, err := strconv.Atoi(runs)
		if err != nil || n <= 0 {
			t.Fatalf("NOTIFY_PROBE_RUNS=%q: want a positive count", runs)
		}
		probeRun(t, n, os.Getenv("NOTIFY_PROBE_NOBARRIER") != "")
		return
	}
	switch os.Getenv("NOTIFY_PROBE_ROLE") {
	case "parent":
		cmd := exec.Command(os.Args[0], "-test.run=^TestNotifyProbe$")
		cmd.Env = append(os.Environ(), "NOTIFY_PROBE_ROLE=child")
		out, err := cmd.StdoutPipe()
		if err != nil {
			t.Fatal(err)
		}
		cmd.Stderr = os.Stderr
		if err := cmd.Start(); err != nil {
			t.Fatal(err)
		}
		line, err := bufio.NewReader(out).ReadString('\n')
		fmt.Fprintf(os.Stderr, "probe parent %d: child %d said %q (%v); exiting now\n", os.Getpid(), cmd.Process.Pid, line, err)
		os.Exit(0)
	case "child":
		state := fmt.Sprintf("MAINPID=%d\nREADY=1", os.Getpid())
		var err error
		if os.Getenv("NOTIFY_PROBE_NOBARRIER") != "" {
			fd, e := unix.Socket(unix.AF_UNIX, unix.SOCK_DGRAM|unix.SOCK_CLOEXEC, 0)
			if e == nil {
				err = unix.Sendmsg(fd, []byte(state), nil, &unix.SockaddrUnix{Name: os.Getenv("NOTIFY_SOCKET")}, 0)
				unix.Close(fd)
			} else {
				err = e
			}
		} else {
			err = sdNotify(state)
		}
		fmt.Fprintf(os.Stderr, "probe child %d: notify err=%v\n", os.Getpid(), err)
		if f := os.Getenv("NOTIFY_PROBE_PIDFILE"); f != "" {
			_ = os.WriteFile(f, []byte(fmt.Sprintf("%d\n", os.Getpid())), 0644)
		}
		fmt.Println("notified")
		// Serve until stopped.
		time.Sleep(10 * time.Minute)
		os.Exit(0)
	default:
		t.Skip("NOTIFY_PROBE_RUNS unset: the probe needs a systemd manager and sudo (see the comment above)")
	}
}

// probeRun starts the disposable unit RUNS times and records, per run, whether systemd kept it
// active with the child as its main process; the test fails unless every run was kept.
func probeRun(t *testing.T, runs int, nobarrier bool) {
	if _, err := exec.LookPath("systemctl"); err != nil {
		t.Skip("no systemctl on this host")
	}
	work := os.Getenv("NOTIFY_PROBE_WORK")
	if work == "" {
		work = "/dev/shm/notify-probe"
	}
	if err := os.MkdirAll(work, 0755); err != nil {
		t.Fatal(err)
	}
	// Every privileged step runs as root; sudo here is passwordless and restricted to the
	// disposable unit's name by the caller's sudoers.
	sudo := func(args ...string) (string, error) {
		out, err := exec.Command("/usr/bin/sudo", append([]string{"-n"}, args...)...).CombinedOutput()
		return string(out), err
	}
	_, _ = sudo("systemctl", "reset-failed", notifyProbeUnit)
	mode, extra := "barrier", []string{}
	if nobarrier {
		mode, extra = "nobarrier", []string{"-E", "NOTIFY_PROBE_NOBARRIER=1"}
	}
	kept := 0
	for i := 1; i <= runs; i++ {
		pidfile := work + "/child.pid"
		_ = os.Remove(pidfile)
		args := []string{"systemd-run", "--quiet", "--unit=" + notifyProbeUnit,
			"-p", "Type=simple", "-p", "NotifyAccess=all",
			"-E", "NOTIFY_PROBE_ROLE=parent", "-E", "NOTIFY_PROBE_PIDFILE=" + pidfile}
		args = append(args, extra...)
		args = append(args, os.Args[0], "-test.run", "^TestNotifyProbe$")
		if out, err := sudo(args...); err != nil {
			t.Fatalf("run %d: systemd-run: %v: %s", i, err, out)
		}
		// The child writes its pid after notifying; the main process exits right after.
		child := ""
		for w := 0; w < 200 && child == ""; w++ {
			if b, err := os.ReadFile(pidfile); err == nil {
				child = string(bytes.TrimSpace(b))
			}
			if child == "" {
				time.Sleep(10 * time.Millisecond)
			}
		}
		time.Sleep(time.Second)
		out, _ := sudo("systemctl", "show", "-p", "MainPID", "-p", "ActiveState", "-p", "SubState", "--value", notifyProbeUnit)
		state := string(bytes.Join(bytes.Fields([]byte(out)), []byte(" ")))
		verdict := "lost"
		if child != "" && state == "active running "+child {
			verdict = "kept"
			kept++
		}
		t.Logf("run=%d mode=%s state=%q verdict=%s", i, mode, state, verdict)
		_, _ = sudo("systemctl", "stop", notifyProbeUnit)
		_, _ = sudo("systemctl", "reset-failed", notifyProbeUnit)
	}
	t.Logf("mode=%s total=%d kept=%d lost=%d", mode, runs, kept, runs-kept)
	if kept != runs {
		t.Fatalf("mode=%s: %d of %d runs lost the main pid (want the unit active with the child as its main process)", mode, runs-kept, runs)
	}
}

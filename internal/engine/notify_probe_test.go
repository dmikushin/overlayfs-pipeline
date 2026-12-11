package engine

// The main-pid handover probe on a real systemd manager (review F5). Its three roles, chosen by
// environment:
//
//   - the runner (NOTIFY_PROBE_RUNS=N): run RUNS disposable units of THIS test binary under
//     `systemd-run -p Type=simple -p NotifyAccess=all`, one per iteration, and require that
//     systemd keeps every one active with the child as its main process. sudo is passwordless
//     and limited to the one unit name below.
//   - the unit's main process (NOTIFY_PROBE_ROLE=parent), shaped like the daemon's handover end
//     (handover.go, startSuccessor): it starts a child in the same cgroup, writes the pid file
//     naming it, waits for the child's own "ready" (its first start succeeded), and exits at
//     once. It never reads the child's notify: the ordering of MAINPID= before that exit is the
//     child's sdNotify alone (MAINPID=, READY=1, then BARRIER=1, whose pipe comes back only after
//     systemd handled the earlier messages).
//   - the child (NOTIFY_PROBE_ROLE=child): sends that state with sdNotify, reports ready, writes
//     its pid for the runner, then serves until stopped. NOTIFY_PROBE_NOBARRIER=1 sends the state
//     without the barrier, as the code did between f1efa75 and the fix.
//
// Outside the runner role the test skips: it needs a systemd manager and sudo.
//
// Measured (2026-12-11, systemd 261 on this host, main-pid = a transient system unit):
// - with sdNotify's BARRIER=1: 20 runs, every unit kept active with the child as its main pid.
// - with the BARRIER=1 send replaced by an error in a scratch copy (the f1efa75 defect), same
//   test, same parent shape: 20 runs, every unit kept too.
// So on this systemd the probe does not observe BARRIER=1: systemd 261 settles a Type=simple
// unit's main process from cgroup membership, and every notify message — BARRIER-less included —
// reaches systemd before the unit's main process is reaped. What the probe does catch is a main
// process that exits (or whose child notifies) before systemd has understood the unit: runs whose
// child was killed or whose MAINPID= never arrived are LOST on every attempt. The probe keeps the
// finding it was built for (a unit losing its main pid across a handover) and the daemon's parent
// shape; it is not a witness that removing BARRIER breaks a real deployment on this kernel.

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

package engine

// The main-pid handover probe for a real systemd manager (review F5): run as
// the ExecStart of a disposable unit (Type=simple, NotifyAccess=all), the
// parent starts a child in the same cgroup; the child announces itself with
// sdNotify("MAINPID=<child>\nREADY=1") (MAINPID, READY, then BARRIER=1) and
// tells the parent, which exits at once. systemd must then keep the unit
// active with the child as its main process. NOTIFY_PROBE_NOBARRIER=1 makes
// the child send the same state without BARRIER, as the code did between
// f1efa75 and the fix. deploy/notify-probe.sh drives it; skipped otherwise.

import (
	"bufio"
	"fmt"
	"os"
	"os/exec"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

func TestNotifyProbe(t *testing.T) {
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
		t.Skip("NOTIFY_PROBE_ROLE unset: run through deploy/notify-probe.sh")
	}
}

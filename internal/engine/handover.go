package engine

// Release activation without cutting requests (engine goal I1).
//
// The serving daemon takes SIGUSR2 (the unit's ExecReload; `handover PREFIX`,
// which install.sh --activate runs) as "hand over to the release that
// PREFIX/current names now". It starts os.Args[0] again (the unit execs
// PREFIX/current/workspaced, so that path now names the new release)
// and passes it, by descriptor, the listening control socket, the control
// lock, the listening plugin socket and the plugin lock. Both daemons then
// hold the same sockets and locks, so no third daemon can start, no client
// connecting meanwhile is refused (the kernel queues it on the one socket)
// and the socket files are never removed. Once the new daemon accepts, it
// tells systemd it is the main process (MAINPID=, READY=1, then BARRIER=1,
// so the change is processed before the old process can exit) and writes
// one line to the old daemon's pipe; the old daemon then stops accepting,
// finishes every request it has (its commands run unchanged), stops its
// plugin server (graceful: running calls finish; clients reconnect to the
// same socket) and exits 0. The new daemon's plugin server waits for the
// metadata store the old one holds (bolt's file lock) before it accepts, so
// until then the old one serves every plugin call. A new daemon that fails
// to start, or does not report within handoverReadyTimeout, is killed and the
// old one keeps serving: a bad release cannot take the service down.
//
// Why descriptors and not systemd socket activation: systemd runs one
// process tree per service and `systemctl restart` stops it (and waits for
// it) before starting the new one, so with an activated socket clients would
// queue but nothing would serve them until the slowest landing ended; a
// handover needs both daemons at once, which only passing the sockets
// between them gives. `systemctl restart` stays a stop: it terminates
// requests as before.

import (
	"bufio"
	"bytes"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

const (
	// handoverEnv tells a daemon that its descriptors 3..7 are, in order: the
	// control listener, the control lock, the plugin listener, the plugin
	// lock and the pipe to report readiness on.
	handoverEnv          = "OVERLAYFS_PIPELINE_HANDOVER"
	handoverReadyTimeout = 120 * time.Second
)

// inherited holds what a daemon started by a handover received.
type inherited struct {
	control     *net.UnixListener
	controlLock *os.File
	plugin      *net.UnixListener
	pluginLock  *os.File
	ready       *os.File
}

// inheritedFiles returns the descriptors of a handover, or nil when this
// daemon was started fresh. The variable is removed from the environment so
// no request command inherits it.
func inheritedFiles() (*inherited, error) {
	if os.Getenv(handoverEnv) == "" {
		return nil, nil
	}
	os.Unsetenv(handoverEnv)
	listener := func(fd uintptr, name string) (*net.UnixListener, error) {
		file := os.NewFile(fd, name)
		defer file.Close()
		l, err := net.FileListener(file)
		if err != nil {
			return nil, fmt.Errorf("daemon: handover: descriptor %d (%s): %w", fd, name, err)
		}
		unixL, ok := l.(*net.UnixListener)
		if !ok {
			l.Close()
			return nil, fmt.Errorf("daemon: handover: descriptor %d (%s) is not a unix listener", fd, name)
		}
		// Closing never removes the socket file: it is shared.
		unixL.SetUnlinkOnClose(false)
		return unixL, nil
	}
	control, err := listener(3, "control")
	if err != nil {
		return nil, err
	}
	plugin, err := listener(5, "plugin")
	if err != nil {
		control.Close()
		return nil, err
	}
	for fd := 3; fd <= 7; fd++ {
		unix.CloseOnExec(fd)
	}
	return &inherited{control: control, controlLock: os.NewFile(4, "control-lock"), plugin: plugin,
		pluginLock: os.NewFile(6, "plugin-lock"), ready: os.NewFile(7, "handover-ready")}, nil
}

// sdNotify sends state to systemd's notify socket ($NOTIFY_SOCKET; nothing
// when unset) and waits until systemd has processed it: BARRIER=1 carries a
// pipe's write end, which systemd closes after handling every earlier
// message, so a MAINPID= is in effect before the old main process exits.
// The messages go out of an unconnected datagram socket with sendmsg to the
// address: Go's WriteMsgUnix refuses a destination on a connected socket and
// on a connected one without one ("use of WriteTo with pre-connected
// connection", net/unixsock_posix.go), which made every BARRIER fail
// (activation rehearsal N1).
//
// systemd 261 did not need it in the measurements (30/30 runs kept the
// successor as main on a user unit, reviews/independent-small:98-104; 20/20
// on a system unit, f1b1621). What it guards is a MAINPID= that is not yet
// processed when the old main process exits: a KillMode=mixed teardown, a
// loaded manager, another systemd. Ruling R3 keeps it until a probe loses the
// unit without it; TestNotifyProbe documents the measured shapes.
func sdNotify(state string) error {
	path := os.Getenv("NOTIFY_SOCKET")
	if path == "" {
		return nil
	}
	// x/sys/unix maps a leading "@" to the abstract namespace.
	addr := &unix.SockaddrUnix{Name: path}
	fd, err := unix.Socket(unix.AF_UNIX, unix.SOCK_DGRAM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return fmt.Errorf("notify %s: socket: %w", path, err)
	}
	defer unix.Close(fd)
	if err := unix.Sendmsg(fd, []byte(state), nil, addr, 0); err != nil {
		return fmt.Errorf("notify %s %q: %w", path, state, err)
	}
	var pipe [2]int
	// Non-blocking, so the deadline below applies (the runtime poller).
	if err := unix.Pipe2(pipe[:], unix.O_CLOEXEC|unix.O_NONBLOCK); err != nil {
		return err
	}
	r := os.NewFile(uintptr(pipe[0]), "barrier-r")
	defer r.Close()
	err = unix.Sendmsg(fd, []byte("BARRIER=1"), unix.UnixRights(pipe[1]), addr, 0)
	unix.Close(pipe[1])
	if err != nil {
		return fmt.Errorf("notify %s BARRIER=1: %w", path, err)
	}
	_ = r.SetReadDeadline(time.Now().Add(30 * time.Second))
	var one [1]byte
	// EOF: systemd closed its copy of the write end.
	if _, err := r.Read(one[:]); errors.Is(err, os.ErrDeadlineExceeded) {
		return fmt.Errorf("notify: systemd did not confirm %q within 30s", state)
	}
	return nil
}

// handoverRecord is what the old daemon writes to CONTROL.handover when a
// handover ends, for `handover PREFIX` (and the operator) to read.
type handoverRecord struct {
	OldPID   int    `json:"old_pid"`
	NewPID   int    `json:"new_pid,omitempty"`
	NewExe   string `json:"new_exe,omitempty"`
	InFlight int64  `json:"in_flight"`
	Outcome  string `json:"outcome"` // "handed over" or "failed: CAUSE"
	Time     string `json:"time"`
}

// startSuccessor starts the daemon of the release os.Args[0] names now, hands
// it the sockets and locks, and waits until it accepts. It returns the
// successor's pid and executable, or why it was not started; a successor
// that did not report is killed.
func startSuccessor(control *net.UnixListener, controlLock *os.File, plugin *net.UnixListener, pluginLock *os.File) (int, string, error) {
	path := os.Args[0]
	if !filepath.IsAbs(path) {
		return 0, "", fmt.Errorf("the daemon was started as %q, not by an absolute path (PREFIX/current/workspaced), so the new release cannot be found", path)
	}
	if err := checkRelease(path); err != nil {
		return 0, "", err
	}
	controlFile, err := dupListener(control, "control")
	if err != nil {
		return 0, "", err
	}
	defer controlFile.Close()
	pluginFile, err := dupListener(plugin, "plugin")
	if err != nil {
		return 0, "", err
	}
	defer pluginFile.Close()
	r, w, err := os.Pipe()
	if err != nil {
		return 0, "", err
	}
	defer r.Close()
	cmd := exec.Command(path, os.Args[1:]...)
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true} // see TestSpawnsLeadSessions
	cmd.Env = append(os.Environ(), handoverEnv+"=1")
	cmd.Stdin, cmd.Stdout, cmd.Stderr = nil, os.Stdout, os.Stderr
	cmd.ExtraFiles = []*os.File{controlFile, controlLock, pluginFile, pluginLock, w}
	err = cmd.Start()
	w.Close()
	if err != nil {
		return 0, "", fmt.Errorf("start %s: %w", path, err)
	}
	pid := cmd.Process.Pid
	exe, _ := os.Readlink(fmt.Sprintf("/proc/%d/exe", pid))
	exited := make(chan error, 1)
	go func() { exited <- cmd.Wait() }()
	line := make(chan string, 1)
	go func() {
		s, _ := bufio.NewReader(r).ReadString('\n')
		line <- strings.TrimSpace(s)
	}()
	select {
	case s := <-line:
		if s == "ready" {
			// The successor is not this daemon's to wait for any more; it
			// outlives it (reparented to the service manager).
			go func() { <-exited }()
			return pid, exe, nil
		}
		err := <-exited
		return 0, exe, fmt.Errorf("new daemon pid %d (%s) exited before it accepted: %v (its log is above)", pid, exe, err)
	case <-time.After(handoverReadyTimeout):
		_ = cmd.Process.Kill()
		<-exited
		return 0, exe, fmt.Errorf("new daemon pid %d (%s) did not accept within %s; killed", pid, exe, handoverReadyTimeout)
	}
}

// dupListener duplicates a listener's descriptor for a successor. Not
// (*UnixListener).File: that switches the shared socket to blocking mode,
// after which this daemon's accept is a blocking system call that Close
// cannot interrupt (it waits for the next client, which this daemon then
// takes instead of the successor).
func dupListener(l *net.UnixListener, name string) (*os.File, error) {
	raw, err := l.SyscallConn()
	if err != nil {
		return nil, err
	}
	fd, derr := -1, error(nil)
	if err := raw.Control(func(s uintptr) { fd, derr = unix.FcntlInt(s, unix.F_DUPFD_CLOEXEC, 0) }); err != nil {
		return nil, err
	}
	if derr != nil {
		return nil, fmt.Errorf("dup %s listener: %w", name, derr)
	}
	return os.NewFile(uintptr(fd), name), nil
}

// handoverCommand is `workspaced handover PREFIX`: it asks the serving
// daemon of every pipeline that runs PREFIX/current/workspaced to hand
// over to the release PREFIX/current names now, and prints what happened.
func handoverCommand(args []string) error {
	name := programNameForSelf(ProgramWorkspaced)
	if len(args) != 1 || !filepath.IsAbs(args[0]) {
		return usageError{fmt.Errorf("usage: %s handover PREFIX (absolute; the daemons run PREFIX/current/%s)", name, name)}
	}
	prefix := filepath.Clean(args[0])
	entry := filepath.Join(prefix, "current", name)
	target, err := filepath.EvalSymlinks(entry)
	if err != nil {
		return fmt.Errorf("handover: %s: %w", entry, err)
	}
	// Every daemon process started as PREFIX/current/workspaced, by
	// the control socket of its config.
	daemons := map[string][]int{}
	procs, _ := os.ReadDir("/proc")
	for _, p := range procs {
		pid, err := strconv.Atoi(p.Name())
		if err != nil {
			continue
		}
		raw, err := os.ReadFile(fmt.Sprintf("/proc/%d/cmdline", pid))
		if err != nil {
			continue
		}
		argv := strings.Split(strings.TrimSuffix(string(raw), "\x00"), "\x00")
		if len(argv) < 2 || argv[0] != entry || argv[1] != "daemon" {
			continue
		}
		config := ""
		for i := 2; i < len(argv); i++ {
			if (argv[i] == "-config" || argv[i] == "--config") && i+1 < len(argv) {
				config = argv[i+1]
			} else if v, ok := strings.CutPrefix(strings.TrimLeft(argv[i], "-"), "config="); ok && strings.HasPrefix(argv[i], "-") {
				config = v
			}
		}
		if config == "" {
			config = processEnv(pid, configEnv)
		}
		cfg, err := loadConfig(config)
		if err != nil {
			fmt.Fprintf(os.Stderr, "handover: daemon pid %d: config %q: %v; not signalled\n", pid, config, err)
			daemons["?"] = append(daemons["?"], pid)
			continue
		}
		daemons[cfg.Control] = append(daemons[cfg.Control], pid)
	}
	if len(daemons) == 0 {
		fmt.Fprintf(os.Stderr, "handover: no daemon runs %s; nothing handed over (the next start runs %s)\n", entry, target)
		return nil
	}
	failed := false
	for control, pids := range daemons {
		if control == "?" {
			failed = true
			continue
		}
		if err := handOver(control, pids, target); err != nil {
			fmt.Fprintf(os.Stderr, "handover %s: %v\n", control, err)
			failed = true
		}
	}
	if failed {
		return exitStatus(exitFailure)
	}
	return nil
}

// handOver signals the daemon serving control and waits for its record of
// the outcome. The pid file can still name a daemon that has handed over
// already (a second activation right after the first, before the successor
// wrote the file): such a daemon accepts nothing and ignores SIGUSR2, so the
// request follows its record to the successor. The outcome counts only when
// the successor runs target.
func handOver(control string, pids []int, target string) error {
	raw, err := os.ReadFile(control + ".pid")
	serving, perr := strconv.Atoi(strings.TrimSpace(string(raw)))
	if err != nil || perr != nil || !containsPID(pids, serving) {
		return fmt.Errorf("daemon pids %v have not recorded a serving pid in %s.pid (%v): this release of the running daemon has no handover; use install.sh --activate after one `systemctl restart` (which terminates its requests in flight), or restart", pids, control, errors.Join(err, perr))
	}
	for hop := 0; ; hop++ {
		rec, ok := readHandover(control)
		if !ok || rec.OldPID != serving || rec.Outcome != "handed over" {
			break
		}
		if hop > 16 || !containsPID(pids, rec.NewPID) && !processAlive(rec.NewPID) {
			return fmt.Errorf("pid %d handed over to pid %d, which no longer runs; nothing signalled", serving, rec.NewPID)
		}
		fmt.Fprintf(os.Stderr, "handover %s: pid %d is draining (handed over to pid %d); asking pid %d\n", control, serving, rec.NewPID, rec.NewPID)
		serving = rec.NewPID
	}
	if exe, _ := os.Readlink(fmt.Sprintf("/proc/%d/exe", serving)); exe == target {
		fmt.Fprintf(os.Stderr, "handover %s: pid %d already runs %s; nothing to do\n", control, serving, target)
		return nil
	}
	started := time.Now()
	if err := syscall.Kill(serving, syscall.SIGUSR2); err != nil {
		return fmt.Errorf("signal pid %d: %w", serving, err)
	}
	deadline := started.Add(handoverReadyTimeout + 30*time.Second)
	for time.Now().Before(deadline) {
		if rec, ok := readHandover(control); ok && rec.OldPID == serving {
			if t, err := time.Parse(time.RFC3339Nano, rec.Time); err == nil && !t.Before(started) {
				if rec.Outcome != "handed over" {
					return fmt.Errorf("pid %d keeps serving: %s", serving, rec.Outcome)
				}
				if rec.NewExe != target {
					return fmt.Errorf("pid %d handed over to pid %d running %s, not %s (PREFIX/current changed meanwhile?); run the handover again", serving, rec.NewPID, rec.NewExe, target)
				}
				fmt.Fprintf(os.Stderr, "handover %s: pid %d finishes its %d requests in flight, then exits; pid %d (%s) serving\n",
					control, serving, rec.InFlight, rec.NewPID, rec.NewExe)
				return nil
			}
		}
		time.Sleep(50 * time.Millisecond)
	}
	return fmt.Errorf("pid %d recorded no outcome in %s.handover within %s", serving, control, handoverReadyTimeout+30*time.Second)
}

func readHandover(control string) (handoverRecord, bool) {
	var rec handoverRecord
	data, err := os.ReadFile(control + ".handover")
	return rec, err == nil && json.Unmarshal(data, &rec) == nil
}

func processAlive(pid int) bool {
	return pid > 0 && syscall.Kill(pid, 0) == nil
}

// verifyManifest checks every file DIR/SHA256SUMS lists (lines "HASH  NAME",
// NAME without "/") and returns the names.
func verifyManifest(dir string) ([]string, error) {
	sums, err := os.ReadFile(filepath.Join(dir, "SHA256SUMS"))
	if err != nil {
		return nil, fmt.Errorf("release %s has no SHA256SUMS (%v); refusing to start it", dir, err)
	}
	var names []string
	for _, line := range strings.Split(strings.TrimSpace(string(sums)), "\n") {
		want, name, ok := strings.Cut(line, "  ")
		if !ok || strings.Contains(name, "/") {
			return nil, fmt.Errorf("release %s: SHA256SUMS line %q is not `HASH  NAME`; refusing to start it", dir, line)
		}
		data, err := os.ReadFile(filepath.Join(dir, name))
		if err != nil {
			return nil, fmt.Errorf("release %s: %v; refusing to start it", dir, err)
		}
		if got := fmt.Sprintf("%x", sha256.Sum256(data)); got != want {
			return nil, fmt.Errorf("release %s: %s does not match its SHA256SUMS; refusing to start it", dir, name)
		}
		names = append(names, name)
	}
	return names, nil
}

// checkRelease refuses a successor binary whose release directory does not
// match its SHA256SUMS (the check the unit's start would do), or that has no
// socket handover (a release from before it would find the control lock held
// and exit; a rollback to it needs a restart).
func checkRelease(path string) error {
	exe, err := filepath.EvalSymlinks(path)
	if err != nil {
		return fmt.Errorf("resolve %s: %w", path, err)
	}
	dir := filepath.Dir(exe)
	names, err := verifyManifest(dir)
	if err != nil {
		return err
	}
	if !slices.Contains(names, filepath.Base(exe)) {
		return fmt.Errorf("release %s: SHA256SUMS does not list %s; refusing to start it", dir, filepath.Base(exe))
	}
	// The fork's FUSE binary (bin/, its own manifest: the top-level names have
	// no "/", which daemons of older releases require). A release from before
	// bin/ has none.
	if _, err := os.Lstat(filepath.Join(dir, "bin")); err == nil {
		if _, err := verifyManifest(filepath.Join(dir, "bin")); err != nil {
			return err
		}
	} else if !errors.Is(err, os.ErrNotExist) {
		return fmt.Errorf("release %s: %v; refusing to start it", dir, err)
	}
	// `handover` without arguments answers with its usage line in every
	// release that has it.
	out, _ := sessionCommand(exe, "handover").CombinedOutput()
	if !bytes.Contains(out, []byte(programNameForSelf(ProgramWorkspaced)+" handover PREFIX")) {
		return fmt.Errorf("release %s has no socket handover (a release from before it); a switch to it needs a restart, which terminates requests in flight", dir)
	}
	return nil
}

func containsPID(pids []int, pid int) bool {
	for _, p := range pids {
		if p == pid {
			return true
		}
	}
	return false
}

// processEnv reads one variable of another process's environment.
func processEnv(pid int, name string) string {
	raw, err := os.ReadFile(fmt.Sprintf("/proc/%d/environ", pid))
	if err != nil {
		return ""
	}
	for _, kv := range bytes.Split(raw, []byte{0}) {
		if v, ok := strings.CutPrefix(string(kv), name+"="); ok {
			return v
		}
	}
	return ""
}

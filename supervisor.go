package main

import (
	"errors"
	"fmt"
	"os"
	"os/exec"
	"os/signal"
	"runtime"
	"strconv"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// superviseRequest is the parent of one client request's command
// (`request-supervisor SECONDS EXTRA COMMAND...`, started by the daemon).
//
// It runs itself again as the init process of a new PID namespace (inside a
// user namespace mapping the service's uid and gid to themselves) with
// parent-death SIGKILL; that inner supervisor starts the command. The kernel
// ends every process of a PID namespace when its init dies, so the request
// ends entirely when the inner supervisor exits or is killed, and the inner
// supervisor dies with the outer one. (The init must be this program, not
// the command: measured, a command that re-executes from a Go thread, as
// `build-snapshotter exec` does, lost its parent-death signal and survived.)
//
// The inner supervisor sends SIGTERM to the command when it gets SIGTERM
// (client hang-up, daemon stop) and kills the whole namespace after SECONDS;
// when the command exits, every other process of the namespace is killed.
// Both exit with the command's status (128+signal when it was killed).
func superviseRequest(args []string) error {
	if len(args) < 3 {
		return usageError{errors.New("request-supervisor SECONDS EXTRA COMMAND...")}
	}
	seconds, err1 := strconv.Atoi(args[0])
	extra, err2 := strconv.Atoi(args[1])
	if err := errors.Join(err1, err2); err != nil || seconds < 1 || extra < 0 {
		return usageError{fmt.Errorf("request-supervisor: bad SECONDS or EXTRA: %v", err)}
	}
	terminate := make(chan os.Signal, 1)
	signal.Notify(terminate, syscall.SIGTERM, syscall.SIGINT, syscall.SIGHUP)
	var files []*os.File
	for fd := 3; fd < 3+extra; fd++ {
		files = append(files, os.NewFile(uintptr(fd), fmt.Sprintf("extra-%d", fd)))
	}
	if os.Getenv(supervisorInitEnv) == "" {
		self, err := os.Executable()
		if err != nil {
			return err
		}
		inner := exec.Command(self, append([]string{"request-supervisor"}, args...)...)
		inner.Stdin, inner.Stdout, inner.Stderr = os.Stdin, os.Stdout, os.Stderr
		inner.ExtraFiles = files
		inner.Env = append(os.Environ(), supervisorInitEnv+"=1")
		uid, gid := os.Getuid(), os.Getgid()
		inner.SysProcAttr = &syscall.SysProcAttr{
			Cloneflags:  syscall.CLONE_NEWUSER | syscall.CLONE_NEWPID,
			UidMappings: []syscall.SysProcIDMap{{ContainerID: uid, HostID: uid, Size: 1}},
			GidMappings: []syscall.SysProcIDMap{{ContainerID: gid, HostID: gid, Size: 1}},
			Pdeathsig:   syscall.SIGKILL,
		}
		// Pdeathsig fires when the creating OS thread exits; keep it.
		runtime.LockOSThread()
		if err := inner.Start(); err != nil {
			return fmt.Errorf("request-supervisor: start the request's namespace: %w", err)
		}
		for _, f := range files {
			f.Close()
		}
		done := make(chan struct{})
		go func() { _ = inner.Wait(); close(done) }()
		for {
			select {
			case sig := <-terminate:
				_ = inner.Process.Signal(sig)
				continue
			case <-done:
			}
			break
		}
		clientStderr.flush()
		os.Exit(exitStatusOf(inner.ProcessState))
	}
	// Init of the request's PID namespace: every orphan of the request
	// becomes this process's child, so one reaper accounts for all of them.
	// Outside a PID namespace of its own, kill(-1) below would reach every
	// process of the user: refuse instead.
	if os.Getpid() != 1 {
		return fmt.Errorf("request-supervisor: inner supervisor is pid %d, not the init of its own PID namespace; refusing to run", os.Getpid())
	}
	os.Unsetenv(supervisorInitEnv)
	command, err := os.StartProcess(lookPath(args[2]), args[2:], &os.ProcAttr{Files: append([]*os.File{os.Stdin, os.Stdout, os.Stderr}, files...)})
	if err != nil {
		return fmt.Errorf("request-supervisor: start %s: %w", args[2], err)
	}
	for _, f := range files {
		f.Close()
	}
	exited := make(chan int, 1)
	go func() {
		for {
			var status unix.WaitStatus
			pid, err := unix.Wait4(-1, &status, 0, nil)
			if errors.Is(err, unix.EINTR) {
				continue
			}
			if err != nil {
				return // ECHILD
			}
			if pid == command.Pid {
				code := status.ExitStatus()
				if status.Signaled() {
					code = 128 + int(status.Signal())
				}
				exited <- code
			}
		}
	}()
	var code int
	select {
	case code = <-exited:
	case <-terminate:
		_ = command.Signal(syscall.SIGTERM)
		select {
		case code = <-exited:
		case <-time.After(time.Duration(seconds) * time.Second):
			code = 128 + int(syscall.SIGKILL)
		}
	}
	// Whatever is left of the request dies with this process (the
	// namespace's init); kill it first so nothing outlives the reply.
	_ = unix.Kill(-1, unix.SIGKILL)
	clientStderr.flush()
	os.Exit(code)
	return nil
}

// supervisorInitEnv marks the inner supervisor started by the outer one.
const supervisorInitEnv = "BUILD_SNAPSHOTTER_SUPERVISOR_INIT"

func lookPath(name string) string {
	if path, err := exec.LookPath(name); err == nil {
		return path
	}
	return name
}

func exitStatusOf(state *os.ProcessState) int {
	if status, ok := state.Sys().(syscall.WaitStatus); ok && status.Signaled() {
		return 128 + int(status.Signal())
	}
	return state.ExitCode()
}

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
)

// superviseRequest is the parent of one client request's command
// (`request-supervisor SECONDS EXTRA COMMAND...`, started by the daemon). The
// command runs as the init process of its own PID namespace (in a user
// namespace mapping the service's uid and gid to themselves), so the kernel
// ends every process of the request when the command ends, however they
// detached (setsid, double fork) or how fast they fork. The command dies with
// the supervisor (parent-death SIGKILL), so killing the supervisor, too, ends
// the whole request. On SIGTERM (client hang-up, daemon stop) the command
// gets SIGTERM, and SIGKILL after SECONDS. The supervisor exits with the
// command's status (128+signal when it was killed).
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
	cmd := exec.Command(args[2], args[3:]...)
	cmd.Stdin, cmd.Stdout, cmd.Stderr = os.Stdin, os.Stdout, os.Stderr
	for fd := 3; fd < 3+extra; fd++ {
		cmd.ExtraFiles = append(cmd.ExtraFiles, os.NewFile(uintptr(fd), fmt.Sprintf("extra-%d", fd)))
	}
	uid, gid := os.Getuid(), os.Getgid()
	cmd.SysProcAttr = &syscall.SysProcAttr{
		Cloneflags:  syscall.CLONE_NEWUSER | syscall.CLONE_NEWPID,
		UidMappings: []syscall.SysProcIDMap{{ContainerID: uid, HostID: uid, Size: 1}},
		GidMappings: []syscall.SysProcIDMap{{ContainerID: gid, HostID: gid, Size: 1}},
		Pdeathsig:   syscall.SIGKILL,
	}
	// Pdeathsig fires when the creating OS thread exits; keep it.
	runtime.LockOSThread()
	if err := cmd.Start(); err != nil {
		return fmt.Errorf("request-supervisor: start %s: %w", args[2], err)
	}
	for _, f := range cmd.ExtraFiles {
		f.Close()
	}
	done := make(chan struct{})
	go func() { _ = cmd.Wait(); close(done) }()
	select {
	case <-done:
	case <-terminate:
		_ = cmd.Process.Signal(syscall.SIGTERM)
		select {
		case <-done:
		case <-time.After(time.Duration(seconds) * time.Second):
			_ = cmd.Process.Kill()
			<-done
		}
	}
	code := cmd.ProcessState.ExitCode()
	if status, ok := cmd.ProcessState.Sys().(syscall.WaitStatus); ok && status.Signaled() {
		code = 128 + int(status.Signal())
	}
	os.Exit(code)
	return nil
}

package main

import (
	"errors"
	"fmt"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// superviseRequest is the parent of one client request's command
// (`request-supervisor SECONDS EXTRA COMMAND...`, started by the daemon). It
// is a child subreaper, so every descendant that is orphaned (a daemonizing
// or setsid'd process included) is re-parented to it and stays countable.
// When the command exits, or the supervisor gets SIGTERM (client hang-up,
// daemon stop), every remaining descendant gets SIGTERM, then SIGKILL after
// SECONDS; the supervisor exits only when it has no descendants left, with the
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
	if err := unix.Prctl(unix.PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0); err != nil {
		return fmt.Errorf("request-supervisor: become a child subreaper: %w", err)
	}
	terminate := make(chan os.Signal, 1)
	signal.Notify(terminate, syscall.SIGTERM, syscall.SIGINT, syscall.SIGHUP)
	files := []*os.File{os.Stdin, os.Stdout, os.Stderr}
	for fd := 3; fd < 3+extra; fd++ {
		files = append(files, os.NewFile(uintptr(fd), fmt.Sprintf("extra-%d", fd)))
	}
	path, err := exec.LookPath(args[2])
	if err != nil {
		return fmt.Errorf("request-supervisor: %w", err)
	}
	command, err := os.StartProcess(path, args[2:], &os.ProcAttr{Files: files})
	if err != nil {
		return fmt.Errorf("request-supervisor: start %s: %w", args[2], err)
	}
	for _, f := range files[3:] {
		f.Close()
	}
	// One reaper for everything: the command and every orphan adopted.
	exited := make(chan int, 1)
	reaped := make(chan struct{}, 1)
	go func() {
		for {
			var status unix.WaitStatus
			pid, err := unix.Wait4(-1, &status, 0, nil)
			if errors.Is(err, unix.EINTR) {
				continue
			}
			if err != nil {
				return // ECHILD: nothing left
			}
			if pid == command.Pid {
				code := status.ExitStatus()
				if status.Signaled() {
					code = 128 + int(status.Signal())
				}
				exited <- code
			}
			select {
			case reaped <- struct{}{}:
			default:
			}
		}
	}()
	code := -1
	select {
	case code = <-exited:
	case <-terminate:
	}
	// Whatever is left of the request: SIGTERM, then SIGKILL after SECONDS.
	for _, pid := range descendants() {
		_ = unix.Kill(pid, unix.SIGTERM)
	}
	deadline := time.Now().Add(time.Duration(seconds) * time.Second)
	for len(descendants()) > 0 && time.Now().Before(deadline) {
		select {
		case <-reaped:
		case <-time.After(20 * time.Millisecond):
		}
	}
	for left := descendants(); len(left) > 0; left = descendants() {
		for _, pid := range left {
			_ = unix.Kill(pid, unix.SIGKILL)
		}
		time.Sleep(10 * time.Millisecond)
	}
	if code < 0 {
		select {
		case code = <-exited:
		default:
			code = 128 + int(syscall.SIGTERM)
		}
	}
	os.Exit(code)
	return nil
}

// descendants lists the live (not yet reaped) descendants of this process.
func descendants() []int {
	var all []int
	queue := []int{os.Getpid()}
	for len(queue) > 0 {
		pid := queue[0]
		queue = queue[1:]
		tasks, _ := filepath.Glob(fmt.Sprintf("/proc/%d/task/*/children", pid))
		for _, task := range tasks {
			data, err := os.ReadFile(task)
			if err != nil {
				continue
			}
			for _, field := range strings.Fields(string(data)) {
				if child, err := strconv.Atoi(field); err == nil && !zombie(child) {
					all = append(all, child)
					queue = append(queue, child)
				}
			}
		}
	}
	return all
}

func zombie(pid int) bool {
	data, err := os.ReadFile(fmt.Sprintf("/proc/%d/stat", pid))
	if err != nil {
		return true
	}
	// The state follows the parenthesized command name.
	if i := strings.LastIndexByte(string(data), ')'); i >= 0 && i+2 < len(data) {
		return data[i+2] == 'Z'
	}
	return false
}

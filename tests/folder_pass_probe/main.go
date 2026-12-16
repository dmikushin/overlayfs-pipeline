// Command folder_pass_probe records the Go folder pass child's exec
// observations for the folder pass golden: the cancellation error of a child
// stopped during its pass, and whether the child runs in its own session
// with stdin on /dev/null.
//
// It applies the same exec settings as Go's daemon folder pass:
// sessionCommandContext (internal/engine/ops.go:48-52: SysProcAttr Setsid,
// stdin nil -> /dev/null) with roundCancel (internal/engine/folder.go:
// 1516-1524: Cancel SIGTERM, WaitDelay folderJobCancelBound + 10 s, where
// folderJobCancelBound is folderJobGrace 3 s + folderJobKillWait 2 s).
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"os"
	"os/exec"
	"strconv"
	"strings"
	"syscall"
	"time"
)

// roundCancel: folderJobCancelBound (3 s + 2 s) + 10 s.
const waitDelay = 15 * time.Second

// sessionOf reads the session id (field 6, index 3 after the comm field) of
// /proc/PID/stat.
func sessionOf(pid int) (int, error) {
	data, err := os.ReadFile(fmt.Sprintf("/proc/%d/stat", pid))
	if err != nil {
		return 0, err
	}
	text := string(data)
	rest := text[strings.LastIndex(text, ")")+1:]
	fields := strings.Fields(rest)
	return strconv.Atoi(fields[3])
}

func main() {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	cmd := exec.CommandContext(ctx, "/bin/sh", "-c", "exec sleep 60")
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	cmd.Cancel = func() error { return cmd.Process.Signal(syscall.SIGTERM) }
	cmd.WaitDelay = waitDelay
	var out bytes.Buffer
	cmd.Stdout = &out
	cmd.Stderr = &out
	if err := cmd.Start(); err != nil {
		fmt.Fprintln(os.Stderr, "folder_pass_probe: start:", err)
		os.Exit(1)
	}
	pid := cmd.Process.Pid
	var sid int
	var stdin string
	deadline := time.Now().Add(5 * time.Second)
	for {
		cmdline, cerr := os.ReadFile(fmt.Sprintf("/proc/%d/cmdline", pid))
		executed := cerr == nil && strings.Contains(string(cmdline), "sleep")
		if executed {
			if s, err := sessionOf(pid); err == nil {
				if link, lerr := os.Readlink(fmt.Sprintf("/proc/%d/fd/0", pid)); lerr == nil {
					sid, stdin = s, link
					break
				}
			}
		}
		if time.Now().After(deadline) {
			fmt.Fprintf(os.Stderr, "folder_pass_probe: child %d was not observable as exec sleep\n", pid)
			os.Exit(1)
		}
		time.Sleep(time.Millisecond)
	}
	// Let the child run in its pass before the stop cancels it.
	time.Sleep(100 * time.Millisecond)
	cancel()
	waitErr := cmd.Wait()
	errorText := ""
	if waitErr != nil {
		errorText = waitErr.Error()
	}
	result := map[string]any{
		"stop_cancel": map[string]any{"error": errorText},
		"child":       map[string]any{"setsid": sid == pid, "stdin": stdin},
	}
	data, err := json.Marshal(result)
	if err != nil {
		fmt.Fprintln(os.Stderr, "folder_pass_probe: marshal:", err)
		os.Exit(1)
	}
	fmt.Println(string(data))
}

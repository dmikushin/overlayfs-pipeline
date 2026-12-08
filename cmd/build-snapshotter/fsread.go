package main

// The fs-read helper: a read-only command must answer and exit, and a
// goroutine cannot give that guarantee. A thread stuck in uninterruptible
// I/O (D state: a suspended or failing disk, a frozen filesystem) cannot be
// abandoned; the process keeps its descriptors (the caller's stdout, the
// daemon connection) until the I/O returns, measured 8-26 s past the bound
// by the independent review of slice-hygiene3. So no thread of such a command
// touches a possibly hung path: every risky read runs in a helper process
// (`build-snapshotter fs-read GROUP`), whose stdout this process reads with a
// deadline. On timeout the helper's process group is killed (it dies when
// its I/O returns) and the group is reported unavailable; this process does
// not wait for it and exits normally.
//
// The helper gets its configuration on stdin (it reads no config file) and
// answers one JSON object on its own stdout pipe (never the caller's
// descriptors). At most one helper per group and state is in flight on the
// host: the parent binds an abstract unix socket named after them and the
// helper inherits it, so it stays bound until the helper has really exited;
// a parent that finds the name bound refuses the group at once instead of
// starting one more helper into the same hang.

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"os"
	"os/exec"
	"path/filepath"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// fsReadRequest is the helper's stdin.
type fsReadRequest struct {
	Group      string          `json:"group"`
	ConfigPath string          `json:"config_path"`
	Config     json.RawMessage `json:"config,omitempty"` // absent for the group "config"
}

// fsReadReply is the helper's stdout.
type fsReadReply struct {
	Value   json.RawMessage `json:"value"`
	Error   string          `json:"error,omitempty"`
	Refusal bool            `json:"refusal,omitempty"` // the error is a refusal (exit 75)
	Usage   bool            `json:"usage,omitempty"`   // the error is a usage error (exit 2)
}

// fsReadGroups are the helper's reads, by group. Each returns a value that
// round-trips through JSON.
var fsReadGroups = map[string]func(cfg *Config, path string) (any, error){
	// The config file, as bytes (the parent parses and validates it).
	"config": func(_ *Config, path string) (any, error) {
		data, err := readConfigFile(path)
		return string(data), err
	},
	"format":    func(cfg *Config, _ string) (any, error) { return checkStateFormat(cfg) },
	"state":     func(cfg *Config, _ string) (any, error) { return readStatusState(cfg), nil },
	"dirs":      func(cfg *Config, _ string) (any, error) { return readStatusDirs(cfg), nil },
	"projects":  func(cfg *Config, _ string) (any, error) { return readStatusProjects(cfg), nil },
	"breakdown": func(cfg *Config, _ string) (any, error) { return spaceBreakdown(cfg), nil },
	"quota":     func(cfg *Config, _ string) (any, error) { return quotaState(cfg), nil },
	"space":     func(cfg *Config, _ string) (any, error) { return readStatusSpace(cfg), nil },
}

// fsReadMain is the helper (`build-snapshotter fs-read`): one request on
// stdin, one reply on stdout, exit 0 (the reply carries the read's error).
func fsReadMain() int {
	var req fsReadRequest
	if err := json.NewDecoder(os.Stdin).Decode(&req); err != nil {
		fmt.Fprintln(os.Stderr, "fs-read: read the request on stdin:", err)
		return exitUsage
	}
	read := fsReadGroups[req.Group]
	if read == nil {
		fmt.Fprintf(os.Stderr, "fs-read: unknown group %q\n", req.Group)
		return exitUsage
	}
	var cfg *Config
	if req.Config != nil {
		cfg = &Config{}
		if err := json.Unmarshal(req.Config, cfg); err != nil {
			fmt.Fprintln(os.Stderr, "fs-read: parse the config on stdin:", err)
			return exitUsage
		}
		cfg.path = req.ConfigPath
	}
	logger = slog.New(slog.DiscardHandler)
	if testHook("FS_READ_WRITE_PROBE") == req.Group && cfg != nil {
		// Test hook (selftest-fsread-dstate.sh): open a file for writing
		// first, which on a frozen filesystem sleeps uninterruptibly
		// (mnt_want_write): a helper that SIGKILL cannot end.
		if f, err := os.Create(filepath.Join(cfg.State, ".fs-read-write-probe")); err == nil {
			f.Close()
		}
	}
	value, err := read(cfg, req.ConfigPath)
	var reply fsReadReply
	reply.Value, _ = json.Marshal(value)
	if err != nil {
		var refused refusal
		var use usageError
		reply.Error, reply.Refusal, reply.Usage = err.Error(), errors.As(err, &refused), errors.As(err, &use)
	}
	data, _ := json.Marshal(reply)
	os.Stdout.Write(append(data, '\n'))
	return 0
}

// fsReadName is the abstract socket that marks a helper of GROUP for the
// state (or config) KEY in flight, per uid.
func fsReadName(group, key string) string {
	sum := sha256.Sum256([]byte(key))
	return fmt.Sprintf("@overlayfs-pipeline-fs-read/%d/%x/%s", os.Getuid(), sum[:8], group)
}

// fsReadSelf is the helper's executable; tests point it at their own binary.
var fsReadSelf = os.Executable

// fsRead runs GROUP's reads in a helper and decodes its value into OUT. CFG
// is nil for the group "config" (PATH is the config file then). The helper
// is waited for at most BOUND from its start; past it, or when a helper of
// the same group is still in flight, the error wraps errFSUnresponsive and
// names the real time waited.
func fsRead(cfg *Config, path, group string, bound time.Duration, out any) error {
	key := path
	var cfgJSON json.RawMessage
	if cfg != nil {
		key = cfg.State
		data, err := json.Marshal(cfg)
		if err != nil {
			return fmt.Errorf("fs-read %s: encode the config: %w", group, err)
		}
		cfgJSON = data
	}
	op := fmt.Sprintf("fs-read %s (%s)", group, key)
	// The in-flight mark: bound here, inherited by the helper.
	mark, err := unix.Socket(unix.AF_UNIX, unix.SOCK_STREAM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return fmt.Errorf("%s: socket for the in-flight mark: %w", op, err)
	}
	markFile := os.NewFile(uintptr(mark), "fs-read-mark")
	defer markFile.Close()
	if err := unix.Bind(mark, &unix.SockaddrUnix{Name: fsReadName(group, key)}); err != nil {
		if errors.Is(err, unix.EADDRINUSE) {
			return fmt.Errorf("%w: %s: the helper of an earlier command has not returned yet (one in flight per group)", errFSUnresponsive, op)
		}
		return fmt.Errorf("%s: bind the in-flight mark: %w", op, err)
	}
	request, _ := json.Marshal(fsReadRequest{Group: group, ConfigPath: path, Config: cfgJSON})
	stdinR, stdinW, err := os.Pipe()
	if err != nil {
		return err
	}
	defer stdinR.Close()
	if _, err := stdinW.Write(request); err != nil { // far below the pipe's capacity
		stdinW.Close()
		return err
	}
	stdinW.Close()
	stdoutR, stdoutW, err := os.Pipe()
	if err != nil {
		return err
	}
	defer stdoutR.Close()
	stderrR, stderrW, err := os.Pipe()
	if err != nil {
		stdoutW.Close()
		return err
	}
	defer stderrR.Close()
	self, err := fsReadSelf()
	if err != nil {
		stdoutW.Close()
		stderrW.Close()
		return err
	}
	cmd := exec.Command(self, "fs-read")
	cmd.Stdin, cmd.Stdout, cmd.Stderr = stdinR, stdoutW, stderrW
	cmd.ExtraFiles = []*os.File{markFile}
	cmd.Env = append(os.Environ(), fsReadHelperEnv+"=1")
	// A session (and so a process group) of its own, killed as one (a group
	// may run git or wtchain); a kill(0) in it cannot reach this process;
	// it dies with this process too.
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true, Pdeathsig: syscall.SIGKILL}
	start := time.Now()
	if err := cmd.Start(); err != nil {
		stdoutW.Close()
		stderrW.Close()
		return fmt.Errorf("%s: start the helper: %w", op, err)
	}
	stdoutW.Close()
	stderrW.Close()
	markFile.Close()
	exited := make(chan struct{})
	go func() { _ = cmd.Wait(); close(exited) }()
	ctx, cancel := context.WithTimeout(context.Background(), bound)
	defer cancel()
	got := make(chan []byte, 1)
	go func() {
		data, _ := io.ReadAll(stdoutR)
		got <- data
	}()
	diag := make(chan []byte, 1)
	go func() {
		data, _ := io.ReadAll(io.LimitReader(stderrR, 4096))
		diag <- data
	}()
	var data []byte
	select {
	case data = <-got:
	case <-ctx.Done():
		_ = unix.Kill(-cmd.Process.Pid, unix.SIGKILL)
		return fmt.Errorf("%w: %s has not returned for %s (bound %s); its helper pid %d is killed and left to die when its I/O returns",
			errFSUnresponsive, op, time.Since(start).Round(100*time.Millisecond), bound, cmd.Process.Pid)
	}
	var reply fsReadReply
	if err := json.Unmarshal(data, &reply); err != nil {
		// The helper ended without a reply: wait briefly for its status and
		// stderr to name why.
		var why []byte
		select {
		case why = <-diag:
		case <-ctx.Done():
		}
		select {
		case <-exited:
		case <-ctx.Done():
		}
		return fmt.Errorf("%s: the helper gave no reply (%v; exit %v): %s", op, err, cmd.ProcessState, bytes.TrimSpace(why))
	}
	if reply.Value != nil && out != nil {
		if err := json.Unmarshal(reply.Value, out); err != nil {
			return fmt.Errorf("%s: decode the helper's value: %w", op, err)
		}
	}
	if reply.Error != "" {
		err := errors.New(reply.Error)
		switch {
		case reply.Refusal:
			return refusal{err}
		case reply.Usage:
			return usageError{err}
		}
		return err
	}
	return nil
}

// fsReadHelperEnv marks the helper's environment (diagnostics only).
const fsReadHelperEnv = "BUILD_SNAPSHOTTER_FS_READ_HELPER"

// configReadBound bounds the read of the config file of a command that must
// answer: its own bound (request_timeout_seconds) is in the file, so the
// default of that setting applies.
const configReadBound = 10 * time.Second

// loadConfigBounded is loadConfig with the file read by an fs-read helper.
func loadConfigBounded(path string) (*Config, error) {
	if path == "" {
		path = os.Getenv(configEnv)
	}
	if path == "" {
		return loadConfig(path) // the usage error
	}
	var text string
	if err := fsRead(nil, path, "config", configReadBound, &text); err != nil {
		return nil, fmt.Errorf("config loader: %w", err)
	}
	return parseConfig(path, []byte(text))
}

// checkStateFormatBounded is checkStateFormat run by an fs-read helper. A
// format that cannot be read in time is a refusal (75) naming the hang.
func checkStateFormatBounded(cfg *Config) (int, error) {
	var found int
	err := fsRead(cfg, cfg.path, "format", cfg.fsTimeout(), &found)
	if errors.Is(err, errFSUnresponsive) {
		return 0, refusal{fmt.Errorf("state format: %w", err)}
	}
	return found, err
}

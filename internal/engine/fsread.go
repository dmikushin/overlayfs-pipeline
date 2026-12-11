package engine

// The fs-read helper: a read-only command must answer and exit, and a
// goroutine cannot give that guarantee. A thread stuck in uninterruptible
// I/O (D state: a suspended or failing disk, a frozen filesystem) cannot be
// abandoned; the process keeps its descriptors (the caller's stdout, the
// daemon connection) until the I/O returns, measured 8-26 s past the bound
// by the independent review of slice-hygiene3. So no thread of such a command
// touches a possibly hung path: every risky read runs in a helper process
// (`workspaced fs-read GROUP`), whose stdout this process reads with a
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
	"crypto/sha256"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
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
	"records":   func(cfg *Config, _ string) (any, error) { return readStatusRecords(cfg) },
}

// fsReadMain is the helper (`workspaced fs-read`): one request on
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
	if fsWriteProbe(req.Group) && cfg != nil {
		// Test hook (integration_test.py auditbound_dstate_selftest): open a
		// file for writing first, which on a frozen filesystem sleeps
		// uninterruptibly (mnt_want_write): a helper SIGKILL cannot end.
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
	request, _ := json.Marshal(fsReadRequest{Group: group, ConfigPath: path, Config: cfgJSON})
	op := fmt.Sprintf("fs-read %s (%s)", group, key)
	stdout, stderr, code, err := runHelper(op, fsReadName(group, key), []string{"fs-read"}, request, bound)
	if err != nil {
		return err
	}
	var reply fsReadReply
	if err := json.Unmarshal(stdout, &reply); err != nil {
		return fmt.Errorf("%s: the helper gave no reply (%v; exit %d): %s", op, err, code, bytes.TrimSpace(stderr))
	}
	if reply.Value != nil && out != nil {
		if err := decodeHelperValue(reply.Value, out); err != nil {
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

// decodeHelperValue decodes a helper's value into OUT with UseNumber. The helper answers in JSON,
// and a plain decode turns every number of an untyped map (statusStateFacts.Daemon) into a
// float64, which the plain-text status printer (%v) then renders as 1.702805e+06 for a pid
// (measured 2026-12-11); json.Number keeps an integer an integer, and it still marshals as one.
func decodeHelperValue(data []byte, out any) error {
	dec := json.NewDecoder(bytes.NewReader(data))
	dec.UseNumber()
	return dec.Decode(out)
}

// runHelper starts this program with ARGV in a session of its own, STDIN on
// its stdin, and its stdout and stderr on pipes of its own (never this
// process's descriptors), marked in flight under the abstract socket NAME.
// It returns the helper's output and exit status once both pipes are closed
// and it has exited, all within BOUND from its start. Past BOUND the
// helper's session is SIGKILLed and not waited for, and the error wraps
// errFSUnresponsive naming OP and the time waited; a helper still in flight
// under NAME (an earlier command's) refuses at once.
func runHelper(op, name string, argv []string, stdin []byte, bound time.Duration) (stdout, stderr []byte, code int, err error) {
	start := time.Now()
	// A helper of this group that an earlier command abandoned (past its
	// bound) is still stuck: refuse at once, start none into the same hang.
	abandoned := func() error {
		if !abstractListening(name + "/abandoned") {
			return nil
		}
		return fmt.Errorf("%w: %s: the helper of an earlier command has not returned yet (abandoned past its bound; one in flight per group)", errFSUnresponsive, op)
	}
	if err := abandoned(); err != nil {
		return nil, nil, 0, err
	}
	mark, err := unix.Socket(unix.AF_UNIX, unix.SOCK_STREAM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return nil, nil, 0, fmt.Errorf("%s: socket for the in-flight mark: %w", op, err)
	}
	markFile := os.NewFile(uintptr(mark), "fs-read-mark")
	defer markFile.Close()
	// A helper of another command in flight within its bound: wait for it
	// (healthy commands of one group run one after another), within ours.
	for {
		err := unix.Bind(mark, &unix.SockaddrUnix{Name: name})
		if err == nil {
			break
		}
		if !errors.Is(err, unix.EADDRINUSE) {
			return nil, nil, 0, fmt.Errorf("%s: bind the in-flight mark: %w", op, err)
		}
		if err := abandoned(); err != nil {
			return nil, nil, 0, err
		}
		if time.Since(start) >= bound {
			return nil, nil, 0, fmt.Errorf("%w: %s: the helper of an earlier command has not returned for %s (bound %s; one in flight per group)",
				errFSUnresponsive, op, time.Since(start).Round(100*time.Millisecond), bound)
		}
		time.Sleep(20 * time.Millisecond)
	}
	// The abandonment mark: the helper holds it too; bound and listening
	// only once this process gives the helper up, it stays so until the
	// helper has really exited.
	abandon, err := unix.Socket(unix.AF_UNIX, unix.SOCK_STREAM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return nil, nil, 0, fmt.Errorf("%s: socket for the abandonment mark: %w", op, err)
	}
	abandonFile := os.NewFile(uintptr(abandon), "fs-read-abandon")
	defer abandonFile.Close()
	var files []*os.File
	defer func() {
		for _, f := range files {
			f.Close()
		}
	}()
	pipe := func() (*os.File, *os.File, error) {
		r, w, err := os.Pipe()
		if err == nil {
			files = append(files, r, w)
		}
		return r, w, err
	}
	stdinR, stdinW, err := pipe()
	if err != nil {
		return nil, nil, 0, err
	}
	stdoutR, stdoutW, err := pipe()
	if err != nil {
		return nil, nil, 0, err
	}
	stderrR, stderrW, err := pipe()
	if err != nil {
		return nil, nil, 0, err
	}
	self, err := fsReadSelf()
	if err != nil {
		return nil, nil, 0, err
	}
	cmd := exec.Command(self, argv...)
	cmd.Stdin, cmd.Stdout, cmd.Stderr = stdinR, stdoutW, stderrW
	cmd.ExtraFiles = []*os.File{markFile, abandonFile}
	cmd.Env = append(os.Environ(), fsReadHelperEnv+"=1")
	// A session (and so a process group) of its own, killed as one (a group
	// may run git or wtchain); a kill(0) in it cannot reach this process;
	// it dies with this process too.
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true, Pdeathsig: syscall.SIGKILL}
	if err := cmd.Start(); err != nil {
		return nil, nil, 0, fmt.Errorf("%s: start the helper: %w", op, err)
	}
	stdinR.Close()
	stdoutW.Close()
	stderrW.Close()
	markFile.Close()
	// STDIN is fed after the start, inside the bound: an audit batch can
	// exceed the pipe's capacity, and written before the helper exists it
	// would block this process forever with the in-flight mark held
	// (review_z5_sweep_unread_stderr: a sweep's 400-record batch). A killed
	// helper closes the pipe and the write ends with EPIPE.
	go func() { _, _ = stdinW.Write(stdin); stdinW.Close() }()
	exited := make(chan struct{})
	go func() { _ = cmd.Wait(); close(exited) }()
	outCh, errCh := make(chan []byte, 1), make(chan []byte, 1)
	go func() { data, _ := io.ReadAll(stdoutR); outCh <- data }()
	go func() { data, _ := io.ReadAll(stderrR); errCh <- data }()
	deadline := time.NewTimer(time.Until(start.Add(bound)))
	defer deadline.Stop()
	for outCh != nil || errCh != nil || exited != nil {
		select {
		case stdout = <-outCh:
			outCh = nil
		case stderr = <-errCh:
			errCh = nil
		case <-exited:
			exited = nil
		case <-deadline.C:
			_ = unix.Kill(-cmd.Process.Pid, unix.SIGKILL)
			if unix.Bind(abandon, &unix.SockaddrUnix{Name: name + "/abandoned"}) == nil {
				_ = unix.Listen(abandon, 1)
			}
			return nil, nil, 0, fmt.Errorf("%w: %s has not returned for %s (bound %s); its helper pid %d is killed and left to die when its I/O returns",
				errFSUnresponsive, op, time.Since(start).Round(100*time.Millisecond), bound, cmd.Process.Pid)
		}
	}
	// Reap the helper now: cmd.Wait already returned (exited), so its
	// SIGKILLed remains cannot linger as zombies, and its exit status is the
	// real one. A helper killed at a test kill point (exit 137) must not be
	// mistaken for a hung one.
	_ = cmd.Wait()
	return stdout, stderr, exitStatusOf(cmd.ProcessState), nil
}

// readOnlyHelped are the read-only commands that must answer on a hung
// filesystem besides status (which reads by groups): each runs whole in a
// helper (`workspaced COMMAND ...` with fsReadHelperEnv set), one in
// flight per command and state.
var readOnlyHelped = map[string]bool{"list": true, "ps": true, "head": true, "logs": true, "explain": true, "config": true}

// helperRelayed marks a dispatch whose command ran in a helper: the helper
// already reported its error on the stderr relayed to the caller.
var helperRelayed bool

// runCommandHelper runs COMMAND ARGS in a helper and relays its stdout,
// stderr and exit status. Its bound is request_timeout_seconds, plus
// readonly_plugin_timeout_seconds for the commands that call the plugin
// (each plugin call has that deadline of its own).
func runCommandHelper(cfg *Config, command string, args []string) error {
	bound := cfg.fsTimeout()
	if command == "list" || command == "ps" {
		bound += cfg.readonlyPluginTimeout()
	}
	op := fmt.Sprintf("%s (%s)", command, cfg.State)
	stdout, stderr, code, err := runHelper(op, fsReadName("cmd-"+command, cfg.State), append([]string{command}, args...), nil, bound)
	if errors.Is(err, errFSUnresponsive) {
		return refusal{fmt.Errorf("%s: %w", command, err)}
	}
	if err != nil {
		return err
	}
	clientStdout.Write(stdout)
	clientStderr.Write(stderr)
	if code != 0 {
		helperRelayed = true
		return exitStatus(code)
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

// fsWriteProbe reports whether the test hook FS_READ_WRITE_PROBE (a comma
// list of groups, "cmd-COMMAND" for a command's helper) names GROUP.
func fsWriteProbe(group string) bool {
	for _, g := range strings.Split(testHook("FS_READ_WRITE_PROBE"), ",") {
		if g == group {
			return true
		}
	}
	return false
}

// abstractListening reports whether a socket listens on the abstract NAME.
func abstractListening(name string) bool {
	fd, err := unix.Socket(unix.AF_UNIX, unix.SOCK_STREAM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return false
	}
	defer unix.Close(fd)
	return unix.Connect(fd, &unix.SockaddrUnix{Name: name}) == nil
}

package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"os/exec"
	"slices"
	"strings"
	"sync"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// The daemon is the pipeline running as its own system user. Clients (the
// same binary without a config) connect to its control socket, send one
// request line {"argv": [...]} together with their stdin, stdout and stderr
// (and, for land, one more descriptor carrying the change's objects) by
// SCM_RIGHTS, and receive one reply line {"exit": N}. The daemon executes
// `build-snapshotter ARGV[0] -config CONFIG ARGV[1:]...` as itself on those
// descriptors, so every existing command runs unchanged but always as one uid
// that clients cannot impersonate: clients cannot write the store, the state,
// the warm tree or the canonical repositories, by kernel permissions.
const (
	controlEnv     = "BUILD_SNAPSHOTTER_CONTROL"
	defaultControl = "/run/overlayfs-pipeline/control.sock"
	maxRequest     = 1 << 20
)

// clientCommands are the commands a client may ask the daemon to run.
// Operator-only (run as the service user with sudo -u): serve, init, run,
// pin, train, restore, remove, archive (writes as the service to a path the
// client names), and sweep -everything.
var clientCommands = []string{"land", "exec", "seed", "project", "status", "list", "head", "sweep", "root", "pause", "resume"}

type controlRequest struct {
	Argv []string `json:"argv"`
}

type controlReply struct {
	Exit  int    `json:"exit"`
	Error string `json:"error,omitempty"`
}

// exitStatus is the relayed exit status of a command the daemon ran; the
// command already reported its own errors on the client's stderr.
type exitStatus int

func (e exitStatus) Error() string { return fmt.Sprintf("exit status %d", int(e)) }

// flagBefore reports whether args, up to a "--", set flag name.
func flagBefore(args []string, name string) bool {
	for _, arg := range args {
		if arg == "--" {
			return false
		}
		if bare := strings.TrimLeft(arg, "-"); arg != bare && (bare == name || strings.HasPrefix(bare, name+"=")) {
			return true
		}
	}
	return false
}

// checkRequest is the daemon's allow-list.
func checkRequest(argv []string, extra int) error {
	if len(argv) == 0 {
		return errors.New("empty request")
	}
	if !slices.Contains(clientCommands, argv[0]) {
		return fmt.Errorf("command %q is not allowed through the control socket (allowed: %s); operators run it as the service user", argv[0], strings.Join(clientCommands, " "))
	}
	if flagBefore(argv[1:], "config") {
		return errors.New("-config is not allowed through the control socket: the daemon runs its own config")
	}
	if argv[0] == "sweep" && flagBefore(argv[1:], "everything") {
		return errors.New("sweep -everything is not allowed through the control socket")
	}
	if extra > 1 || (extra == 1 && argv[0] != "land") {
		return fmt.Errorf("%s accepts %d extra descriptors, got %d", argv[0], map[bool]int{true: 1}[argv[0] == "land"], extra)
	}
	return nil
}

func daemon(ctx context.Context, cfg *Config, control string) error {
	if !absolute(control) {
		return usageError{fmt.Errorf("daemon requires an absolute -control socket path, got %q", control)}
	}
	lock, err := os.OpenFile(control+".lock", os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return fmt.Errorf("daemon: open control lock: %w", err)
	}
	defer lock.Close()
	if err := unix.Flock(int(lock.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
		return fmt.Errorf("daemon: another daemon holds %s (pids %s): %w", lock.Name(), lockHolders(lock), err)
	}
	if err := os.Remove(control); err != nil && !errors.Is(err, os.ErrNotExist) {
		return fmt.Errorf("daemon: remove stale control socket: %w", err)
	}
	listener, err := net.ListenUnix("unix", &net.UnixAddr{Name: control, Net: "unix"})
	if err != nil {
		return fmt.Errorf("daemon: listen on %s: %w", control, err)
	}
	defer listener.Close()
	// Clients are the members of the service's group.
	if err := os.Chmod(control, 0660); err != nil {
		return fmt.Errorf("daemon: chmod control socket: %w", err)
	}

	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	served := make(chan error, 1)
	go func() { served <- serve(ctx, cfg) }()
	if err := waitServing(ctx, cfg, served); err != nil {
		return err
	}
	self, err := os.Executable()
	if err != nil {
		return err
	}
	logger.Info("daemon listening", "control", control, "socket", cfg.Socket)
	go func() { <-ctx.Done(); listener.Close() }()
	var running sync.WaitGroup
	defer running.Wait()
	for {
		conn, err := listener.AcceptUnix()
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			select {
			case err := <-served:
				return fmt.Errorf("daemon: plugin server stopped: %v", err)
			default:
			}
			return fmt.Errorf("daemon: accept: %w", err)
		}
		running.Add(1)
		go func() {
			defer running.Done()
			handle(ctx, cfg, self, conn)
		}()
	}
}

// waitServing returns once the in-process plugin server accepts connections.
func waitServing(ctx context.Context, cfg *Config, served chan error) error {
	for {
		if conn, err := net.Dial("unix", cfg.Socket); err == nil {
			conn.Close()
			return nil
		}
		select {
		case err := <-served:
			return fmt.Errorf("daemon: plugin server did not start: %v", err)
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(10 * time.Millisecond):
		}
	}
}

// readRequest reads the request line and the descriptors sent with it.
func readRequest(conn *net.UnixConn) (controlRequest, []*os.File, error) {
	var req controlRequest
	var files []*os.File
	var data []byte
	buf := make([]byte, 64<<10)
	oob := make([]byte, unix.CmsgSpace(16*4))
	for !bytes.Contains(data, []byte{'\n'}) {
		n, oobn, _, _, err := conn.ReadMsgUnix(buf, oob)
		if oobn > 0 {
			messages, perr := unix.ParseSocketControlMessage(oob[:oobn])
			if perr != nil {
				return req, files, perr
			}
			for _, m := range messages {
				fds, perr := unix.ParseUnixRights(&m)
				if perr != nil {
					return req, files, perr
				}
				for _, fd := range fds {
					unix.CloseOnExec(fd)
					files = append(files, os.NewFile(uintptr(fd), fmt.Sprintf("client-fd-%d", len(files))))
				}
			}
		}
		data = append(data, buf[:n]...)
		if err != nil {
			return req, files, fmt.Errorf("read request: %w", err)
		}
		if n == 0 || len(data) > maxRequest {
			return req, files, errors.New("request line missing or too long")
		}
	}
	line, _, _ := bytes.Cut(data, []byte{'\n'})
	if err := json.Unmarshal(line, &req); err != nil {
		return req, files, fmt.Errorf("parse request: %w", err)
	}
	if len(files) < 3 {
		return req, files, fmt.Errorf("request carries %d descriptors; stdin, stdout and stderr are required", len(files))
	}
	return req, files, nil
}

func handle(ctx context.Context, cfg *Config, self string, conn *net.UnixConn) {
	defer conn.Close()
	var cred *unix.Ucred
	if raw, err := conn.SyscallConn(); err == nil {
		raw.Control(func(fd uintptr) { cred, _ = unix.GetsockoptUcred(int(fd), unix.SOL_SOCKET, unix.SO_PEERCRED) })
	}
	if cred == nil {
		logger.Error("client request refused: no peer credentials")
		return
	}
	log := logger.With("peer_uid", cred.Uid, "peer_pid", cred.Pid, "request", newID()[:12])
	reply := func(r controlReply) {
		data, _ := json.Marshal(r)
		_, _ = conn.Write(append(data, '\n'))
	}
	req, files, err := readRequest(conn)
	defer func() {
		for _, f := range files {
			f.Close()
		}
	}()
	if err == nil {
		err = checkRequest(req.Argv, len(files)-3)
	}
	if err != nil {
		log.Warn("client request refused", "argv", req.Argv, "error", err)
		reply(controlReply{Exit: exitUsage, Error: err.Error()})
		return
	}
	cmd := exec.Command(self, append([]string{req.Argv[0], "-config", cfg.path}, req.Argv[1:]...)...)
	cmd.Dir = "/"
	cmd.Env = slices.DeleteFunc(os.Environ(), func(kv string) bool { return strings.HasPrefix(kv, configEnv+"=") })
	cmd.Stdin, cmd.Stdout, cmd.Stderr = files[0], files[1], files[2]
	cmd.ExtraFiles = files[3:]
	// Its own process group: a hangup signals the whole command tree.
	cmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}
	if err := cmd.Start(); err != nil {
		log.Error("client request failed to start", "argv", req.Argv, "error", err)
		reply(controlReply{Exit: exitFailure, Error: err.Error()})
		return
	}
	log.Info("client request started", "argv", req.Argv, "child", cmd.Process.Pid)
	for _, f := range files {
		f.Close()
	}
	files = nil
	done := make(chan struct{})
	go func() { _ = cmd.Wait(); close(done) }()
	// The client sends nothing after its request: any read result is the
	// client going away.
	hangup := make(chan struct{})
	go func() {
		var one [1]byte
		for {
			if _, err := conn.Read(one[:]); err != nil {
				close(hangup)
				return
			}
		}
	}()
	select {
	case <-done:
	case <-hangup:
		log.Warn("client hung up; terminating its command", "argv", req.Argv, "child", cmd.Process.Pid)
		terminate(cfg, cmd, done)
	case <-ctx.Done():
		log.Warn("daemon stopping; terminating client command", "argv", req.Argv, "child", cmd.Process.Pid)
		terminate(cfg, cmd, done)
	}
	code := cmd.ProcessState.ExitCode()
	if status, ok := cmd.ProcessState.Sys().(syscall.WaitStatus); ok && status.Signaled() {
		code = 128 + int(status.Signal())
	}
	log.Info("client request finished", "argv", req.Argv, "exit", code)
	reply(controlReply{Exit: code})
}

// terminate sends SIGTERM to the command's process group (the existing
// cancellation path: pin and run remove their active snapshot, the train
// discards its candidate), and SIGKILL after cleanup_timeout_seconds.
func terminate(cfg *Config, cmd *exec.Cmd, done chan struct{}) {
	_ = unix.Kill(-cmd.Process.Pid, unix.SIGTERM)
	select {
	case <-done:
	case <-time.After(cfg.cleanupTimeout()):
		logger.Warn("client command ignored SIGTERM; killing its process group", "child", cmd.Process.Pid)
		_ = unix.Kill(-cmd.Process.Pid, unix.SIGKILL)
		<-done
	}
}

// controlPath is where clients find the daemon.
func controlPath() string {
	if path := os.Getenv(controlEnv); path != "" {
		return path
	}
	return defaultControl
}

// call sends one request with the given descriptors and returns the relayed
// exit status. Cancelling ctx closes the connection, which the daemon treats
// as a hangup.
func call(ctx context.Context, argv []string, stdin, stdout, stderr *os.File, extra ...*os.File) (int, error) {
	path := controlPath()
	conn, err := net.DialUnix("unix", nil, &net.UnixAddr{Name: path, Net: "unix"})
	if err != nil {
		return 0, fmt.Errorf("client: connect to the pipeline daemon at %s (set $%s, or pass -config to run locally): %w", path, controlEnv, err)
	}
	defer conn.Close()
	data, err := json.Marshal(controlRequest{Argv: argv})
	if err != nil {
		return 0, err
	}
	fds := []int{int(stdin.Fd()), int(stdout.Fd()), int(stderr.Fd())}
	for _, f := range extra {
		fds = append(fds, int(f.Fd()))
	}
	if _, _, err := conn.WriteMsgUnix(append(data, '\n'), unix.UnixRights(fds...), nil); err != nil {
		return 0, fmt.Errorf("client: send request to %s: %w", path, err)
	}
	stop := context.AfterFunc(ctx, func() { conn.Close() })
	defer stop()
	line, err := bufio.NewReader(conn).ReadBytes('\n')
	if ctx.Err() != nil {
		return 0, ctx.Err()
	}
	if err != nil {
		return 0, fmt.Errorf("client: the daemon at %s closed the connection without an exit status: %w", path, err)
	}
	var reply controlReply
	if err := json.Unmarshal(line, &reply); err != nil {
		return 0, fmt.Errorf("client: parse reply %q: %w", line, err)
	}
	if reply.Error != "" {
		fmt.Fprintf(os.Stderr, "build-snapshotter: daemon refused %s: %s\n", argv[0], reply.Error)
	}
	return reply.Exit, nil
}

func statusError(code int) error {
	if code == 0 {
		return nil
	}
	return exitStatus(code)
}

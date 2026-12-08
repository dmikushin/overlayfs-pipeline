package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"os/signal"
	"regexp"
	"runtime"
	"slices"
	"strconv"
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
	maxRequest     = 64 << 10
	maxDescriptors = 6 // stdin, stdout, stderr, and up's project file, pack and submodule packs
)

// clientCommands are the commands a client may ask the daemon to run; each
// request is a typed operation checked field by field against its schema
// before anything runs. Operator-only (sudo -u the service user, with
// -config): serve, init, run, pin, train, restore, remove, archive, pause,
// resume, root NAME SNAPSHOT and sweep -apply/-everything.
var clientCommands = []string{"land", "exec", "up", "down", "ps", "config", "logs", "project", "status", "list", "head", "sweep", "wtchain"}

var (
	oidPattern = regexp.MustCompile(`^([0-9a-f]{40}|[0-9a-f]{64})$`)
	fdPattern  = regexp.MustCompile(`^3$`)
)

// requestSchema describes one client operation.
type requestSchema struct {
	bools  []string                  // flags without a value
	values map[string]*regexp.Regexp // flags with a value, and the value's pattern
	needs  []string                  // flags that must be present
	// positional checks the arguments after the flags; nil allows none.
	positional func([]string) error
	command    bool  // "--" and a command follow the flags (exec)
	extra      []int // allowed numbers of descriptors after stdin, stdout and stderr (none: 0)
	// requires: a flag present needs these flags too.
	requires map[string][]string
	// fdFlags: when set, the number of these flags present must equal the
	// number of descriptors sent after stdio.
	fdFlags []string
}

func onlyNames(kind string, min, max int) func([]string) error {
	return func(args []string) error {
		if len(args) < min || len(args) > max {
			return fmt.Errorf("expects %d to %d %s arguments, got %d", min, max, kind, len(args))
		}
		for _, arg := range args {
			if !snapshotName.MatchString(arg) {
				return fmt.Errorf("%s %q must match %s", kind, arg, snapshotName)
			}
		}
		return nil
	}
}

var requestSchemas = map[string]requestSchema{
	// land: a full commit id, then the landing's own arguments, passed to
	// the project's verify script verbatim (opaque to the pipeline; the
	// adapter's mode is fixed by the daemon, so no argument can select one).
	"land": {values: map[string]*regexp.Regexp{"project": projectName, "objects-fd": fdPattern, "modules-fd": regexp.MustCompile(`^4$`)},
		needs: []string{"project", "objects-fd"}, extra: []int{1, 2},
		positional: func(args []string) error {
			if len(args) < 1 || !oidPattern.MatchString(args[0]) {
				return errors.New("expects a full commit id (40 or 64 hex digits), then the landing's arguments")
			}
			return nil
		}},
	// exec -commit OID: an unpublished candidate, its objects as a pack on
	// descriptor 3 and its submodule packs on 4, built and discarded.
	"exec": {bools: []string{"tar-out"}, values: map[string]*regexp.Regexp{"project": projectName, "commit": oidPattern,
		"objects-fd": regexp.MustCompile(`^3$`), "modules-fd": regexp.MustCompile(`^4$`)},
		needs: []string{"project"}, command: true, extra: []int{0, 1, 2},
		requires: map[string][]string{"commit": {"objects-fd"}, "objects-fd": {"commit"}, "modules-fd": {"objects-fd"}},
		fdFlags:  []string{"objects-fd", "modules-fd"}},
	"project": {values: map[string]*regexp.Regexp{"project": projectName}, needs: []string{"project"}},
	// up: the project file on descriptor 3; a new project's first commit as
	// a pack on descriptor 4 with its id.
	"up": {values: map[string]*regexp.Regexp{"file-fd": fdPattern, "objects-fd": regexp.MustCompile(`^4$`), "modules-fd": regexp.MustCompile(`^5$`), "tip": oidPattern},
		needs: []string{"file-fd"}, extra: []int{1, 2, 3}},
	// down: any client (reversible by up); --purge is the operator's.
	"down":   {values: map[string]*regexp.Regexp{"project": projectName}, needs: []string{"project"}},
	"ps":     {},
	"config": {values: map[string]*regexp.Regexp{"project": projectName}},
	"logs":   {values: map[string]*regexp.Regexp{"project": projectName}},
	"status": {bools: []string{"json"}},
	"list":   {bools: []string{"usage"}},
	"head":   {},
	// A sweep plan only.
	"sweep": {positional: onlyNames("root", 0, 64)},
	// wtchain: the service side of worktree mode (worktree.go). gc and
	// compact through the socket are plans only; -apply is the operator's.
	"wtchain": {values: map[string]*regexp.Regexp{"project": projectName, "op": wtchainClientOps, "base": oidPattern,
		"name": worktreeName, "chain": chainID, "event": clientEvent, "bytes": regexp.MustCompile(`^[0-9]{1,20}$`),
		"entry": trashEntry}, needs: []string{"project", "op"}},
}

// checkRequest validates a client request against its schema.
func checkRequest(argv []string, extra int) error {
	if len(argv) == 0 {
		return errors.New("empty request")
	}
	schema, ok := requestSchemas[argv[0]]
	if !ok {
		return fmt.Errorf("command %q is not allowed through the control socket (allowed: %s); operators run it as the service user with -config", argv[0], strings.Join(clientCommands, " "))
	}
	if allowed := append([]int{}, schema.extra...); !slices.Contains(allowed, extra) && !(len(allowed) == 0 && extra == 0) {
		return fmt.Errorf("%s through the control socket takes %v descriptors after stdio, got %d (not allowed)", argv[0], allowed, extra)
	}
	seen := map[string]bool{}
	args := argv[1:]
	for len(args) > 0 && strings.HasPrefix(args[0], "-") {
		arg := args[0]
		args = args[1:]
		if arg == "--" {
			if !schema.command || len(args) == 0 {
				return fmt.Errorf("%s: \"--\" is not allowed here through the control socket", argv[0])
			}
			args = nil
			seen["--"] = true
			break
		}
		name := strings.TrimPrefix(strings.TrimPrefix(arg, "-"), "-")
		switch pattern, isValue := schema.values[name]; {
		case slices.Contains(schema.bools, name):
		case isValue:
			if len(args) == 0 || !pattern.MatchString(args[0]) {
				return fmt.Errorf("%s: -%s needs a value matching %s (not allowed otherwise)", argv[0], name, pattern)
			}
			args = args[1:]
		default:
			return fmt.Errorf("%s: flag %q is not allowed through the control socket", argv[0], arg)
		}
		if seen[name] {
			return fmt.Errorf("%s: -%s given twice (not allowed)", argv[0], name)
		}
		seen[name] = true
	}
	for _, name := range schema.needs {
		if !seen[name] {
			return fmt.Errorf("%s requires -%s (not allowed without it)", argv[0], name)
		}
	}
	for name, others := range schema.requires {
		for _, other := range others {
			if seen[name] && !seen[other] {
				return fmt.Errorf("%s: -%s requires -%s (not allowed without it)", argv[0], name, other)
			}
		}
	}
	if schema.fdFlags != nil {
		n := 0
		for _, name := range schema.fdFlags {
			if seen[name] {
				n++
			}
		}
		if n != extra {
			return fmt.Errorf("%s: %d descriptors sent for %d descriptor flags (not allowed)", argv[0], extra, n)
		}
	}
	if schema.command {
		if !seen["--"] {
			return fmt.Errorf("%s requires -- COMMAND (not allowed without it)", argv[0])
		}
		return nil
	}
	if schema.positional == nil {
		if len(args) != 0 {
			return fmt.Errorf("%s takes no arguments through the control socket (not allowed)", argv[0])
		}
		return nil
	}
	if err := schema.positional(args); err != nil {
		return fmt.Errorf("%s: %w (not allowed through the control socket)", argv[0], err)
	}
	return nil
}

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

func daemon(ctx context.Context, cfg *Config, control string) (err error) {
	// Every way out says why: a stop by signal, a failure, or a plain return.
	defer func() {
		if err != nil {
			logger.Error("daemon stopped by an error", "error", err)
		} else {
			logger.Info("daemon stopped")
		}
	}()
	// SIGHUP (a terminal or session that went away) does not stop the
	// service; SIGTERM and SIGINT stop it, logged with their name.
	signals := make(chan os.Signal, 4)
	signal.Notify(signals, syscall.SIGHUP, syscall.SIGTERM, syscall.SIGINT)
	defer signal.Stop(signals)
	go func() {
		for sig := range signals {
			if sig == syscall.SIGHUP {
				logger.Warn("SIGHUP ignored: the daemon keeps running (stop it with SIGTERM)")
				continue
			}
			logger.Info("daemon stopping", "signal", sig.String())
		}
	}()
	// Only operator-placed material may ever be mounted into builds.
	for _, prefix := range cfg.AllowedMounts {
		if err := rootOnly(prefix); err != nil {
			return usageError{fmt.Errorf("daemon: allowed_mounts entry %s: %v", prefix, err)}
		}
	}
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
	// B3 (a): the daemon moves into <its cgroup>/daemon before it starts any
	// child, so every landing and exec can run in a bounded cgroup of its own.
	theCgroups = setupJobCgroups()
	if theCgroups.err != nil {
		logger.Error("cgroup delegation missing: landings and execs are refused with exit 78 until the unit has Delegate=yes; worktrees are served", "error", theCgroups.err)
	}
	// R7: a lost store is recovered before any client is served.
	if err := recoverStore(cfg); err != nil {
		return fmt.Errorf("daemon: store recovery: %w", err)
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
	// At start and every maintenance period, what a project's runtime lacks
	// is restored under its restart policy (R7), or shown.
	restorer.self = self
	checkRuntimes(ctx, cfg)
	go func() {
		ticker := time.NewTicker(time.Duration(cfg.ReapIntervalSeconds) * time.Second)
		defer ticker.Stop()
		for {
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
				checkRuntimes(ctx, cfg)
			}
		}
	}()
	reap := startReaper(ctx, cfg)
	// Worktree chains catch up even when a post-landing run was refused (no
	// space, a crash): the same maintenance, every reap interval.
	startWorktreeMaintenance(ctx, cfg, self)
	// B1-B4: the sampler, the reservation ledger and reclaim until HIGH.
	theLedger = startSpaceLoop(ctx, cfg, self, theCgroups)
	// Private directories of exec -commit requests killed outright: swept at
	// start and every reap interval (and by the next exec -commit).
	sweepExecDirs(cfg)
	go func() {
		ticker := time.NewTicker(time.Duration(cfg.ReapIntervalSeconds) * time.Second)
		defer ticker.Stop()
		for {
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
				sweepExecDirs(cfg)
			}
		}
	}()
	logger.Info("daemon listening", "control", control, "socket", cfg.Socket, "max_clients", cfg.MaxClients)
	// Shutdown closes the listener and every connection, idle or not, so no
	// peer keeps a stopped daemon alive.
	var mu sync.Mutex
	conns := map[*net.UnixConn]struct{}{}
	go func() {
		<-ctx.Done()
		listener.Close()
		mu.Lock()
		for conn := range conns {
			conn.Close()
		}
		mu.Unlock()
	}()
	slots := make(chan struct{}, cfg.MaxClients)
	var running sync.WaitGroup
	defer running.Wait()
	backoff := 5 * time.Millisecond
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
			if errors.Is(err, net.ErrClosed) {
				return fmt.Errorf("daemon: accept: %w", err)
			}
			// EMFILE and the like: the connection stays queued; retry.
			logger.Warn("accept failed; retrying", "error", err, "backoff", backoff)
			select {
			case <-ctx.Done():
				return nil
			case <-time.After(backoff):
			}
			backoff = min(2*backoff, time.Second)
			continue
		}
		backoff = 5 * time.Millisecond
		select {
		case slots <- struct{}{}:
		default:
			logger.Warn("client refused: max_clients connections are open", "max_clients", cfg.MaxClients)
			_ = conn.SetWriteDeadline(time.Now().Add(time.Second))
			_, _ = conn.Write([]byte(fmt.Sprintf(`{"exit":%d,"error":"busy: %d clients are connected (max_clients); retry"}`+"\n", exitTempfail, cfg.MaxClients)))
			conn.Close()
			continue
		}
		mu.Lock()
		conns[conn] = struct{}{}
		mu.Unlock()
		if ctx.Err() != nil {
			conn.Close()
		}
		running.Add(1)
		go func() {
			defer running.Done()
			defer func() {
				mu.Lock()
				delete(conns, conn)
				mu.Unlock()
				<-slots
			}()
			handle(ctx, cfg, self, conn, reap)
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
	// Received descriptors are close-on-exec (Go reads with MSG_CMSG_CLOEXEC),
	// so no other request's command inherits this client's pipes.
	// CmsgLen, not CmsgSpace: the alignment padding of CmsgSpace would admit
	// one more descriptor without truncation.
	oob := make([]byte, unix.CmsgLen(maxDescriptors*4))
	for !bytes.Contains(data, []byte{'\n'}) {
		n, oobn, flags, _, err := conn.ReadMsgUnix(buf, oob)
		// Every delivered descriptor is taken over (and closed by the caller)
		// before any refusal below.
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
					files = append(files, os.NewFile(uintptr(fd), fmt.Sprintf("client-fd-%d", len(files))))
				}
			}
		}
		// The kernel drops descriptors that do not fit the control buffer
		// and flags the message; such a request is refused, not accepted
		// with what remained.
		if err == nil && flags&unix.MSG_CTRUNC != 0 {
			return req, files, fmt.Errorf("request carries more than %d descriptors in one message (not allowed)", maxDescriptors)
		}
		// The cap holds for the whole request, not per message: a request
		// split into fragments cannot collect more.
		if len(files) > maxDescriptors {
			return req, files, fmt.Errorf("request carries more than %d descriptors (not allowed)", maxDescriptors)
		}
		if err != nil {
			return req, files, fmt.Errorf("read request: %w", err)
		}
		data = append(data, buf[:n]...)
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

func handle(ctx context.Context, cfg *Config, self string, conn *net.UnixConn, reap *reaper) {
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
	// Written within a deadline, so a client that never reads its reply
	// (which may quote the client's own oversized request) cannot hold this
	// handler and its slot.
	reply := func(r controlReply) {
		data, _ := json.Marshal(r)
		_ = conn.SetWriteDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))
		_, _ = conn.Write(append(data, '\n'))
	}
	// An idle or slow peer holds a client slot for at most this long.
	_ = conn.SetReadDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))
	req, files, err := readRequest(conn)
	_ = conn.SetReadDeadline(time.Time{})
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
	// R7: while a project's lost store is being re-seeded (or its re-seed
	// failed), every request to it is refused here, before anything of it
	// runs: no landing enters the train, no verify runs, no rejection log.
	// `up` stays allowed: it is the operator's remedy.
	if name := flagValue(req.Argv[1:], "project"); name != "" && req.Argv[0] == "down" {
		// down would wait for the up lock the re-seed holds (up to
		// publication_wait_seconds): refused at once instead.
		if reason := reseedingReason(name); reason != "" {
			reply(controlReply{Exit: exitTempfail, Error: reason})
			return
		}
	}
	if name := flagValue(req.Argv[1:], "project"); name != "" && gatedRequest(req.Argv) {
		if reason := runtimeGate(ctx, cfg, name); reason != "" {
			log.Warn("client request refused: store lost", "argv", req.Argv, "project", name)
			reply(controlReply{Exit: exitTempfail, Error: reason})
			return
		}
	}
	// An up request's declared mounts are checked here, outside any request
	// namespace, where root's ownership is visible as uid 0 (inside, every
	// unmapped owner looks the same): the child then reads the same bytes.
	if req.Argv[0] == "up" && len(files) > 3 {
		if err := strictMountOwners(cfg, files); err != nil {
			log.Warn("client request refused", "argv", req.Argv, "error", err)
			code := exitUsage
			var later refusal
			if errors.As(err, &later) {
				code = exitTempfail
			}
			reply(controlReply{Exit: code, Error: err.Error()})
			return
		}
	}
	// A client's report of its worktree's trash and upper bytes (it alone can
	// read its upper) goes into the ledger, shown by status.
	// (Flags read pairwise: flagValue would take the value "event" of -op
	// for the flag -event.)
	flags := flagPairs(req.Argv[1:])
	worktreeKey := fmt.Sprintf("%d/%s", cred.Uid, flags["name"])
	if req.Argv[0] == "wtchain" && flags["op"] == "event" && theLedger != nil {
		if n, err := strconv.ParseUint(flags["bytes"], 10, 64); err == nil {
			var err error
			switch flags["event"] {
			case "trash-bytes":
				err = theLedger.noteTrash(flags["project"], worktreeKey, n)
			case "upper-bytes":
				err = theLedger.noteUpper(flags["project"], worktreeKey, n)
			}
			if err != nil {
				log.Warn("client report refused", "argv", req.Argv, "error", err)
				reply(controlReply{Exit: exitUsage, Error: err.Error()})
				return
			}
		}
	}
	// B3: landings, execs and worktree creates are admitted against the
	// ledger. A landing or exec runs in its own cgroup bounded by Q x its
	// reservation and is measured by that cgroup's shmem + anon; a worktree
	// stays booked from its create until it is unregistered. Without cgroup
	// delegation a landing or exec is a configuration error (78), never a
	// "retry later" (75).
	if k := admissionKind(req.Argv); (k == "land" || k == "exec") && theCgroups != nil && theCgroups.err != nil {
		err := fmt.Errorf("%s: %v", delegationMissing, theCgroups.err)
		log.Error("client request refused: cgroup delegation missing", "argv", req.Argv, "error", err)
		reply(controlReply{Exit: exitConfig, Error: err.Error()})
		return
	}
	kind := admissionKind(req.Argv)
	var job *spaceJob
	var jobCg *jobCgroup
	if kind != "" && theLedger != nil {
		var err error
		job, err = theLedger.admit(ctx, kind, flags["project"], worktreeKey)
		if err == nil && kind != "worktree" {
			jobCg, err = theCgroups.create(job.id, reservationFactor*job.reserve)
			if err != nil {
				theLedger.finish(job, 0)
				err = refusal{fmt.Errorf("admission refused (enforcement): %w", err)}
			}
		}
		if err != nil {
			log.Warn("client request refused: space", "argv", req.Argv, "error", err)
			reply(controlReply{Exit: exitTempfail, Error: err.Error()})
			return
		}
	}
	// The request runs under its own supervisor (a child subreaper), which
	// accounts for every descendant and leaves none behind; it gets
	// SIGTERM when this daemon thread dies.
	argv := append([]string{"request-supervisor", strconv.Itoa(cfg.CleanupTimeoutSeconds), strconv.Itoa(len(files) - 3),
		self, req.Argv[0], "-config", cfg.path}, req.Argv[1:]...)
	cmd := exec.Command(self, argv...)
	// The worktree registry records who registered a worktree; the peer's
	// uid comes from the kernel (SO_PEERCRED), never from the request.
	cmd.Env = append(os.Environ(), peerUIDEnv+"="+strconv.Itoa(int(cred.Uid)))
	cmd.Stdin, cmd.Stdout, cmd.Stderr = files[0], files[1], files[2]
	cmd.ExtraFiles = files[3:]
	cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGTERM}
	if jobCg != nil {
		cmd.SysProcAttr.UseCgroupFD, cmd.SysProcAttr.CgroupFD = true, jobCg.fd
	}
	// The job's reservation ends with the request, measured by its cgroup.
	jobEnded := func(ok bool) (written, ooms, kills uint64) {
		switch {
		case job == nil:
		case jobCg != nil:
			written, ooms, kills = jobCg.finish()
			theLedger.finish(job, written)
		default:
			theLedger.worktreeCreated(job, ok)
		}
		job = nil
		return written, ooms, kills
	}
	defer jobEnded(false)
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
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
	limit := uint64(0)
	if jobCg != nil {
		limit = jobCg.limit
	}
	if written, ooms, kills := jobEnded(code == 0); exceeded(code, ooms, kills) {
		// B3 (a): the job failed at its cgroup's memory.max (a write that
		// could not be charged, or the OOM killer: memory.oom.group ends all
		// of it). Not retried automatically; the next reservation of this
		// kind is what it had written, so a retry gets Q times more.
		msg := fmt.Sprintf("exceeded its space reservation %d (memory.max=%d of its cgroup: what it wrote to tmpfs and its processes' memory; %d charges failed, %d processes OOM-killed)",
			limit/reservationFactor, limit, ooms, kills)
		log.Warn("client request exceeded its space reservation", "argv", req.Argv, "memory_max", limit, "written", written, "ooms", ooms, "oom_kills", kills)
		reply(controlReply{Exit: max(code, 1), Error: msg})
	} else {
		log.Info("client request finished", "argv", req.Argv, "exit", code, "memory_max", limit, "written", written)
		reply(controlReply{Exit: code})
	}
	if req.Argv[0] == "wtchain" && flags["op"] == "unregister" && code == 0 && theLedger != nil {
		theLedger.dropWorktree(flags["project"], worktreeKey)
	}
	if req.Argv[0] == "up" && code == 0 {
		// An operator's up may have re-seeded a project whose automatic
		// re-seed failed: its gate goes once its generation exists.
		recheckAfterUp(ctx, cfg)
	}
	if req.Argv[0] == "land" && code == 0 {
		// A publication appends the published commit's delta layer to the
		// project's worktree source chain (and compacts it), in the background.
		go extendWorktreeChain(ctx, cfg, self, flagValue(req.Argv[1:], "project"))
	}
	// The request's processes are gone (its PID namespace ended): let the
	// reaper remove what it left, without waiting here.
	reap.trigger()
}

// terminate sends SIGTERM to the request's supervisor, which passes it to
// every descendant (the existing cancellation path: pin and run remove their
// active snapshot, the train discards its candidate) and kills what is left
// after cleanup_timeout_seconds. Should the supervisor itself not finish in
// that time plus a margin, it is killed.
func terminate(cfg *Config, cmd *exec.Cmd, done chan struct{}) {
	_ = cmd.Process.Signal(syscall.SIGTERM)
	select {
	case <-done:
	case <-time.After(cfg.cleanupTimeout() + 5*time.Second):
		logger.Error("request supervisor did not finish; killing it", "supervisor", cmd.Process.Pid)
		_ = cmd.Process.Kill()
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

// strictMountOwners reads the project file an up request carries (its first
// extra descriptor), refuses it when a declared mount or any of its ancestors
// is not owned by root, and replaces the descriptor with a memory file
// holding the same bytes for the command.
func strictMountOwners(cfg *Config, files []*os.File) error {
	data, err := readClientFile(cfg, files[3])
	if err != nil {
		return err
	}
	fd, err := unix.MemfdCreate("project-file", unix.MFD_CLOEXEC)
	if err != nil {
		return err
	}
	copied := os.NewFile(uintptr(fd), "project-file")
	if _, err := copied.Write(data); err != nil {
		copied.Close()
		return err
	}
	if _, err := copied.Seek(0, io.SeekStart); err != nil {
		copied.Close()
		return err
	}
	files[3].Close()
	files[3] = copied
	spec, err := parseProjectFile(cfg, data)
	if err != nil || spec.Landing == nil {
		return nil // the command reports what is wrong with the file
	}
	for _, dir := range spec.Landing.Mounts {
		if err := rootOnly(dir); err != nil {
			return fmt.Errorf("up: landing.mounts %s: %v", dir, err)
		}
	}
	return nil
}

// readClientFile reads a client's project file like every client stream
// (readIdle: the client's descriptor flags untouched): at most maxRequest
// bytes, with an idle deadline of request_timeout_seconds (then exit 75), so
// a writer that never finishes holds no slot.
func readClientFile(cfg *Config, f *os.File) ([]byte, error) {
	idle := time.Duration(cfg.RequestTimeoutSeconds) * time.Second
	var data bytes.Buffer
	err := readIdle(int(f.Fd()), idle, maxRequest, &data)
	var over errTooLarge
	switch {
	case errors.As(err, &over):
		return nil, usageError{fmt.Errorf("up: project file larger than %d bytes", maxRequest)}
	case errors.Is(err, errIdle):
		return nil, refusal{fmt.Errorf("up: the client sent no project file bytes for %s (request_timeout_seconds); cut off", idle)}
	case err != nil:
		return nil, fmt.Errorf("up: read the project file: %w", err)
	}
	return data.Bytes(), nil
}

package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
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
	"sync/atomic"
	"syscall"
	"time"

	api "github.com/containerd/containerd/api/services/snapshots/v1"
	"golang.org/x/sys/unix"
	"google.golang.org/grpc"
	"google.golang.org/grpc/codes"
	"google.golang.org/grpc/credentials/insecure"
	grpcstatus "google.golang.org/grpc/status"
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
var clientCommands = []string{"land", "exec", "up", "down", "ps", "config", "logs", "explain", "project", "status", "list", "head", "sweep", "wtchain", "folder"}

var (
	oidPattern = regexp.MustCompile(`^([0-9a-f]{40}|[0-9a-f]{64})$`)
	fdPattern  = regexp.MustCompile(`^3$`)
)

// requestSchema describes one client operation.
type requestSchema struct {
	bools  []string                  // flags without a value
	values map[string]*regexp.Regexp // flags with a value, and the value's pattern
	// check: rules across the parsed flag values (VALS) beyond their patterns.
	check func(vals map[string]string, seen map[string]bool) error
	needs []string // flags that must be present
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
	"logs": {bools: []string{"full-argv"}, values: map[string]*regexp.Regexp{"project": projectName},
		positional: func(args []string) error {
			if len(args) > 1 || len(args) == 1 && !requestIDPattern.MatchString(args[0]) {
				return errors.New("takes at most one request id (12 hex digits)")
			}
			return nil
		}},
	"explain": {bools: []string{"full-argv"}, positional: func(args []string) error {
		if len(args) != 1 || !explainKey(args[0]) {
			return errors.New("takes one request id (12 hex digits), one full commit id or one ticket TRAIN:N")
		}
		return nil
	}},
	"status": {bools: []string{"json"}},
	"list":   {bools: []string{"usage"}},
	"head":   {},
	// A sweep plan only.
	"sweep": {positional: onlyNames("root", 0, 64)},
	// folder: agent folders (folder.go); the owner is the peer's uid. A
	// create with -base sends the base's objects as a pack on descriptor 3; an adopt
	// sends its git state on 3 and the old upper on 4 (folder_adopt.go).
	"folder": {bools: []string{"json"}, values: map[string]*regexp.Regexp{"op": folderOps, "project": projectName,
		"id": folderID, "base": oidPattern, "objects-fd": fdPattern, "upper-fd": regexp.MustCompile(`^4$`),
		"pid": regexp.MustCompile(`^[1-9][0-9]{0,9}$`), "label": regexp.MustCompile(`^[A-Za-z0-9._:@/-]{1,128}$`)}, needs: []string{"op"}, extra: []int{0, 1, 2},
		requires: map[string][]string{"upper-fd": {"objects-fd"}},
		fdFlags: []string{"objects-fd", "upper-fd"}, positional: folderPaths},
	// wtchain: the service side of worktree mode (worktree.go). gc and
	// compact through the socket are plans only; -apply is the operator's.
	"wtchain": {values: map[string]*regexp.Regexp{"project": projectName, "op": wtchainClientOps, "base": oidPattern,
		"name": worktreeName, "chain": chainID, "event": clientEvent, "bytes": regexp.MustCompile(`^[0-9]{1,20}$`),
		"entry": eventEntry, "uppers": uppersPath, "names": seenNames, "failed": seenFailure, "at": regexp.MustCompile(`^[0-9]{1,12}$`)}, bools: []string{"legacy-name"}, check: checkWtchainRequest, needs: []string{"project", "op"}},
}

// checkRequest validates a client request against its schema.
func checkRequest(argv []string, extra int) error {
	if len(argv) == 0 {
		return errors.New("empty request")
	}
	schema, ok := requestSchemas[argv[0]]
	if !ok {
		return fmt.Errorf("command %q is not allowed through the control socket (allowed: %s); operators run it as the service user with -config", clipClient(argv[0]), strings.Join(clientCommands, " "))
	}
	if allowed := append([]int{}, schema.extra...); !slices.Contains(allowed, extra) && !(len(allowed) == 0 && extra == 0) {
		return fmt.Errorf("%s through the control socket takes %v descriptors after stdio, got %d (not allowed)", argv[0], allowed, extra)
	}
	seen, vals := map[string]bool{}, map[string]string{}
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
			vals[name] = args[0]
			args = args[1:]
		default:
			return fmt.Errorf("%s: flag %q is not allowed through the control socket", argv[0], clipClient(arg))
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
	if schema.check != nil {
		if err := schema.check(vals, seen); err != nil {
			return fmt.Errorf("%s: %w", argv[0], err)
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
	// Quiet: the request's first process does not print the request id to
	// the client (the client's own internal queries, whose output it reads).
	Quiet bool `json:"quiet,omitempty"`
	// Tips: on the agent channel, the commits whose objects the request's pack
	// completes (agentClient: the folder's refs and reflogs); the service keeps
	// those it then holds as the folder's head (controlReply.FolderHead).
	Tips []string `json:"tips,omitempty"`
}

type controlReply struct {
	Exit    int    `json:"exit"`
	Error   string `json:"error,omitempty"`
	Request string `json:"request,omitempty"`
	// FolderHead: on the agent channel, after every request, the commits of the
	// folder whose objects the service holds; the client's next pack leaves out
	// what they reach (`--not`), so a delivery is incremental.
	FolderHead []string `json:"folder_head,omitempty"`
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
	// SIGUSR2 asks for a handover to the release os.Args[0] names now
	// (handover.go).
	handoverRequests := make(chan struct{}, 1)
	signals := make(chan os.Signal, 4)
	signal.Notify(signals, syscall.SIGHUP, syscall.SIGTERM, syscall.SIGINT, syscall.SIGUSR2)
	defer signal.Stop(signals)
	go func() {
		for sig := range signals {
			if sig == syscall.SIGUSR2 {
				select {
				case handoverRequests <- struct{}{}:
				default:
				}
				continue
			}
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
	// A daemon started by a handover gets its predecessor's sockets and
	// locks (the same open files: the locks stay held throughout).
	inh, err := inheritedFiles()
	if err != nil {
		return err
	}
	lock := (*os.File)(nil)
	if inh != nil {
		lock = inh.controlLock
	} else if lock, err = os.OpenFile(control+".lock", os.O_CREATE|os.O_RDWR, 0600); err != nil {
		return fmt.Errorf("daemon: open control lock: %w", err)
	}
	defer lock.Close()
	if err := unix.Flock(int(lock.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
		return fmt.Errorf("daemon: another daemon holds %s (pids %s): %w", lock.Name(), lockHolders(lock), err)
	}
	// B3 (a): the daemon moves into <its cgroup>/daemon before it starts any
	// child, so every landing and exec can run in a bounded cgroup of its own.
	// The daemon's own memory.max (its leaf, the unit's backstop) must be
	// able to kill it: started from an OOM-protected session (oom_score_adj
	// -1000, inherited) it would livelock at the limit instead (measured on
	// main 3ff76a77f8a7: a daemon allocating 4 GiB under 512M stayed alive at
	// 550 MB RSS for 60 s).
	killableByOOM()
	theCgroups = setupJobCgroups()
	if theCgroups.err != nil {
		logger.Error("cgroup delegation missing: landings and execs are refused with exit 78 until the unit has Delegate=yes; worktrees are served", "error", theCgroups.err)
	} else if err := limitDaemonLeaf(theCgroups.service, cfg.serviceMemoryMax()); err != nil {
		logger.Error("daemon memory limit not applied", "error", err)
	}
	// An older state is migrated before anything reads it. A state this
	// release cannot read (newer, damaged, a failed step) is left untouched
	// and the daemon stays up answering every request with 75 and the
	// reason, instead of exiting into a restart loop.
	// The format is first read within request_timeout_seconds: a state
	// whose format does not answer (a hung filesystem) is refused like an
	// unreadable one, never a daemon that hangs before it listens.
	_, _, formatErr := readStateFormatBounded(cfg)
	if formatErr == nil {
		formatErr = migrateState(cfg)
	}
	if formatErr != nil {
		// Nothing more is written into a state this release cannot read.
		logger.Error("daemon: state not usable by this release; every request is refused", "error", formatErr)
	} else {
		if err := writeDaemonRecord(cfg); err != nil {
			return fmt.Errorf("daemon: write %s: %w", daemonRecordPath(cfg), err)
		}
		// The store recovery runs in the start attempts (runStart), which
		// refuse requests with the cause until it succeeds.
	}
	var listener, plugin *net.UnixListener
	var pluginLock *os.File
	if inh != nil {
		listener, plugin, pluginLock = inh.control, inh.plugin, inh.pluginLock
	} else {
		if err := os.Remove(control); err != nil && !errors.Is(err, os.ErrNotExist) {
			return fmt.Errorf("daemon: remove stale control socket: %w", err)
		}
		killPoint("control-removed")
		if listener, err = net.ListenUnix("unix", &net.UnixAddr{Name: control, Net: "unix"}); err != nil {
			return fmt.Errorf("daemon: listen on %s: %w", control, err)
		}
		// Clients are the members of the service's group.
		if err := os.Chmod(control, 0660); err != nil {
			listener.Close()
			return fmt.Errorf("daemon: chmod control socket: %w", err)
		}
		// The socket file may be shared with a successor: closing never
		// removes it (a later start replaces a stale one). The plugin
		// server's socket is made by the first start attempt.
		listener.SetUnlinkOnClose(false)
	}
	defer listener.Close()
	if formatErr != nil {
		return refuseAll(ctx, cfg, listener, formatErr)
	}
	plugins := &pluginSlot{lock: pluginLock, listener: plugin}
	defer plugins.close()

	self, err := os.Executable()
	if err != nil {
		return err
	}
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	// The plugin server stops after the last request (its own context), the
	// start attempts and the background work at a handover.
	pluginCtx, stopPlugin := context.WithCancel(ctx)
	defer stopPlugin()
	background, stopBackground := context.WithCancel(ctx)
	defer stopBackground()
	// This daemon serves once its first start attempt succeeded: CONTROL.pid
	// names it (for `handover`), systemd learns it is the main process, and a
	// predecessor that handed over learns it may stop accepting. A successor
	// whose start never succeeds is never ready: its predecessor kills it
	// after the handover's bound and keeps serving.
	pidFile := control + ".pid"
	ready := func() {
		if err := writeAtomic(pidFile, []byte(strconv.Itoa(os.Getpid())+"\n")); err != nil {
			logger.Error("daemon: pid file not written: a handover cannot find this daemon", "path", pidFile, "error", err)
		}
		state := "READY=1"
		if inh != nil {
			state = fmt.Sprintf("MAINPID=%d\nREADY=1", os.Getpid())
		}
		if err := sdNotify(state); err != nil {
			logger.Warn("systemd notification failed", "state", state, "error", err)
		}
		if inh != nil {
			_, err := inh.ready.WriteString("ready\n")
			inh.ready.Close()
			if err != nil {
				logger.Error("daemon: handover: readiness not reported; the predecessor keeps serving and stops this daemon", "error", err)
			}
		}
	}
	// From here on the daemon never exits by a failure of its own start: the
	// control socket stays open and every request is refused with 75 and the
	// cause until a start attempt (store recovery, plugin server, first
	// runtime check) succeeds; it is retried every reap interval, and a
	// plugin server that stops later re-arms the refusal.
	startGate.arm(fmt.Sprintf("build-snapshotter daemon: starting since %s; retry when it is done", time.Now().UTC().Format(time.RFC3339)))
	logger.Info("control socket open; refusing requests until the start completes", "control", control, "pid", os.Getpid())
	go runStart(background, pluginCtx, cfg, self, control, plugins, ready)
	var handedOver atomic.Bool
	var inFlight atomic.Int64
	go func() {
		for {
			select {
			case <-ctx.Done():
				return
			case <-handoverRequests:
			}
			logger.Info("handover requested: starting the daemon of the release os.Args[0] names now", "path", os.Args[0])
			var pid int
			var exe string
			plugins.Lock()
			if plugins.listener == nil {
				err = errors.New("this daemon's plugin server is not running (its start has not succeeded); nothing to hand over")
			} else {
				pid, exe, err = startSuccessor(listener, lock, plugins.listener, plugins.lock)
			}
			plugins.Unlock()
			rec := handoverRecord{OldPID: os.Getpid(), NewPID: pid, NewExe: exe}
			if err != nil {
				logger.Error("handover failed; this daemon keeps serving", "error", err)
				rec.Outcome = "failed: " + err.Error()
				if err := writeAtomic(pidFile, []byte(strconv.Itoa(os.Getpid())+"\n")); err != nil {
					logger.Error("handover: restore pid file", "path", pidFile, "error", err)
				}
			} else {
				rec.Outcome = "handed over"
			}
			rec.InFlight = inFlight.Load()
			rec.Time = time.Now().UTC().Format(time.RFC3339Nano)
			// The record is written before the listener closes: a daemon
			// without requests exits right after, and `handover` waits for it.
			data, _ := json.Marshal(rec)
			if err := writeAtomic(control+".handover", append(data, '\n')); err != nil {
				logger.Error("handover: write record", "error", err)
			}
			if rec.Outcome == "handed over" {
				logger.Info("handed over: no longer accepting; finishing the requests in flight, then exiting",
					"new_pid", pid, "new_exe", exe, "in_flight", rec.InFlight)
				handedOver.Store(true)
				listener.Close()
			}
			if handedOver.Load() {
				// Later SIGUSR2s: `handover` follows the record to the successor.
				for {
					select {
					case <-ctx.Done():
						return
					case <-handoverRequests:
						logger.Warn("handover requested of a daemon that has handed over already; ignored (the successor serves)", "new_pid", pid)
					}
				}
			}
		}
	}()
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
	adm := newAdmission(cfg)
	agentChannelsPtr.Store(newAgentChannels(ctx, cfg, self, adm))
	defer agentChannelsPtr.Load().closeAll()
	var running sync.WaitGroup
	defer running.Wait()
	backoff := 5 * time.Millisecond
	for {
		conn, err := listener.AcceptUnix()
		if err != nil {
			if handedOver.Load() && ctx.Err() == nil {
				// Requests in flight finish; then the plugin server stops
				// (running calls finish, clients reconnect to the successor).
				stopBackground()
				running.Wait()
				stopPlugin()
				plugins.running.Wait()
				logger.Info("handover complete: the last request finished; exiting")
				return nil
			}
			if ctx.Err() != nil {
				return nil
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
		cred := peerCred(conn)
		if cred == nil {
			logger.Error("client refused: no peer credentials")
			conn.Close()
			continue
		}
		unread, why := adm.connect(cred.Uid)
		if why != "" {
			logger.Warn("client refused", "peer_uid", cred.Uid, "reason", why)
			_ = conn.SetWriteDeadline(time.Now().Add(time.Second))
			data, _ := json.Marshal(controlReply{Exit: exitTempfail, Error: why})
			_, _ = conn.Write(append(data, '\n'))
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
		inFlight.Add(1)
		go func() {
			defer running.Done()
			defer inFlight.Add(-1)
			defer func() {
				mu.Lock()
				delete(conns, conn)
				mu.Unlock()
				unread()
			}()
			handle(ctx, cfg, self, conn, cred, adm, unread)
		}()
	}
}

// refuseAll answers every client with exit 75 and reason until the daemon
// is stopped: the service stays reachable and says why it does no work.
// The refusal is written as soon as a connection is accepted. At most
// max_clients connections stay open (each until its request is read or
// request_timeout_seconds pass, so the client's send cannot fail before it
// reads the answer); beyond them a connection is answered and closed at
// once. When the process is out of descriptors (EMFILE, ENFILE) a reserved
// one is freed to accept, answer and close the next connection, so the
// daemon keeps answering; that state is logged at most once a second.
func refuseAll(ctx context.Context, cfg *Config, listener *net.UnixListener, reason error) error {
	logger.Info("daemon listening (refusing every request)", "control", listener.Addr().String(), "reason", reason.Error(),
		"max_clients", cfg.MaxClients)
	go func() {
		<-ctx.Done()
		listener.Close()
	}()
	data, _ := json.Marshal(controlReply{Exit: exitTempfail, Error: reason.Error()})
	data = append(data, '\n')
	refuseNow := func(conn *net.UnixConn) {
		_ = conn.SetWriteDeadline(time.Now().Add(time.Second))
		_, _ = conn.Write(data)
		conn.Close()
	}
	spare, _ := os.Open("/dev/null")
	var lastLog time.Time
	slots := make(chan struct{}, cfg.MaxClients)
	for {
		conn, err := listener.AcceptUnix()
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			if errors.Is(err, net.ErrClosed) {
				return fmt.Errorf("daemon: accept: %w", err)
			}
			if errors.Is(err, syscall.EMFILE) || errors.Is(err, syscall.ENFILE) {
				if time.Since(lastLog) >= time.Second {
					logger.Warn("out of descriptors; answering with the reserved one", "error", err)
					lastLog = time.Now()
				}
				if spare != nil {
					spare.Close()
					if c, err := listener.AcceptUnix(); err == nil {
						refuseNow(c)
					}
					spare, _ = os.Open("/dev/null")
					continue
				}
			}
			time.Sleep(10 * time.Millisecond)
			continue
		}
		select {
		case slots <- struct{}{}:
		default:
			refuseNow(conn) // over max_clients: answered and closed at once
			continue
		}
		go func() {
			defer func() { conn.Close(); <-slots }()
			_ = conn.SetDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))
			_, _ = conn.Write(data)
			req, files, _ := readRequest(conn)
			for _, f := range files {
				f.Close()
			}
			logger.Warn("client request refused: state format", "argv", req.Argv)
		}()
	}
}

// startGate refuses every request while the daemon's start has not
// succeeded (or its plugin server stopped), with the cause; it also hands the
// reaper to the request handlers once the start succeeded.
type daemonGate struct {
	sync.Mutex
	reason string
	reap   *reaper
}

var startGate daemonGate

func (g *daemonGate) arm(reason string) {
	g.Lock()
	g.reason = reason
	g.Unlock()
}

// startDeadline bounds one start attempt (a hung statfs or probe): past it
// the refusal names the timeout while the attempt still runs; the next
// attempt waits for it. A test shortens it with
// BUILD_SNAPSHOTTER_TEST_START_DEADLINE_SECONDS.
func startDeadline() time.Duration {
	if v, err := strconv.Atoi(testHook("START_DEADLINE_SECONDS")); err == nil && v > 0 {
		return time.Duration(v) * time.Second
	}
	return 30 * time.Second
}

var restoresLoaded sync.Once

// pluginSlot holds the plugin server's lock and listener while it serves.
// A daemon's first ones are made before its start (or inherited from the
// predecessor of a handover); a plugin server that stopped closed its
// listener, so the next start attempt makes new ones.
type pluginSlot struct {
	sync.Mutex
	lock     *os.File
	listener *net.UnixListener
	running  sync.WaitGroup // the plugin server goroutine
	// stopServe ends the serving attempt's plugin server (its context is
	// a child of pluginCtx).
	stopServe context.CancelFunc
}

func (ps *pluginSlot) close() {
	ps.Lock()
	defer ps.Unlock()
	if ps.lock != nil {
		ps.lock.Close()
		ps.lock = nil
	}
}

// startAttempt is one start: the store recovery, the plugin server, the first
// runtime check. It returns the plugin server's end channel. The plugin
// server runs on pluginCtx (a handover stops it after the last request).
func startAttempt(ctx, pluginCtx context.Context, cfg *Config, self string, plugins *pluginSlot) (chan error, error) {
	// R7: a lost store is recovered before any request runs.
	if err := recoverStore(cfg); err != nil {
		return nil, fmt.Errorf("store recovery: %w", err)
	}
	restoresLoaded.Do(func() { loadRestores(cfg) })
	// Never a second plugin server beside a live one: an earlier attempt's
	// server has ended (or was stopped and waited for) before this one starts.
	plugins.running.Wait()
	storeHandles.Wait()
	plugins.Lock()
	if plugins.listener == nil {
		if plugins.lock != nil {
			plugins.lock.Close()
			plugins.lock = nil
		}
		lock, listener, err := pluginListen(cfg)
		if err != nil {
			plugins.Unlock()
			return nil, fmt.Errorf("plugin server: %w", err)
		}
		// Shared with a successor at a handover: closing never removes it.
		listener.SetUnlinkOnClose(false)
		plugins.lock, plugins.listener = lock, listener
	}
	listener := plugins.listener
	serveCtx, stopServe := context.WithCancel(pluginCtx)
	plugins.stopServe = stopServe
	plugins.running.Add(1)
	plugins.Unlock()
	served := make(chan error, 1)
	ended := make(chan struct{})
	go func() {
		defer plugins.running.Done()
		defer close(ended)
		err := serveOn(serveCtx, cfg, listener)
		plugins.Lock()
		if plugins.listener == listener {
			plugins.listener = nil
		}
		plugins.Unlock()
		served <- err
	}()
	if err := waitServing(ctx, cfg, served); err != nil {
		// A server that did not answer in time (a slow store open) is
		// stopped and waited for before the attempt counts as failed: it
		// must neither serve behind the refusals nor meet the next
		// attempt's server on the same listener (serveOn closes it).
		stopServe()
		<-ended
		return nil, fmt.Errorf("plugin server: %w", err)
	}
	// At start and every maintenance period, what a project's runtime lacks
	// is restored under its restart policy (R7), or shown.
	restorer.self = self
	checkRuntimes(ctx, cfg)
	return served, nil
}

// runStart runs start attempts until one succeeds, then opens the gate and
// starts the maintenance; a plugin server that stops later closes the gate
// again and the attempts resume.
// ready runs once, after the first successful attempt. ctx ends the
// attempts and the maintenance (at shutdown and at a handover).
func runStart(ctx, pluginCtx context.Context, cfg *Config, self, control string, plugins *pluginSlot, ready func()) {
	type result struct {
		served chan error
		err    error
	}
	var inflight chan result
	var maintenance, readyOnce sync.Once
	since := time.Now().UTC().Format(time.RFC3339)
	period := time.Duration(cfg.ReapIntervalSeconds) * time.Second
	for {
		if inflight == nil {
			inflight = make(chan result, 1)
			go func(ch chan result) {
				served, err := startAttempt(ctx, pluginCtx, cfg, self, plugins)
				ch <- result{served, err}
			}(inflight)
		}
		var res result
		select {
		case <-ctx.Done():
			return
		case res = <-inflight:
			inflight = nil
		case <-time.After(startDeadline()):
			res.err = fmt.Errorf("the start attempt timed out after %s and still runs (a hung filesystem or probe); the next attempt waits for it", startDeadline())
		}
		if res.err == nil {
			maintenance.Do(func() { startMaintenance(ctx, cfg, self) })
			startGate.Lock()
			startGate.reason = ""
			startGate.Unlock()
			logger.Info("daemon listening", "control", control, "socket", cfg.Socket, "max_clients", cfg.MaxClients, "pid", os.Getpid())
			if n, err := strconv.ParseUint(testHook("ALLOCATE"), 10, 64); err == nil {
				go testAllocate(n)
			}
			readyOnce.Do(ready)
			select {
			case <-ctx.Done():
				return
			case err := <-res.served:
				if ctx.Err() != nil {
					return
				}
				res.err = fmt.Errorf("plugin server stopped: %v", err)
				since = time.Now().UTC().Format(time.RFC3339)
			}
		}
		if ctx.Err() != nil {
			return
		}
		startGate.arm(fmt.Sprintf("build-snapshotter daemon: not serving since %s: %v; every request is refused until a start attempt succeeds (retried every %s)",
			since, res.err, period))
		logger.Error("daemon listening (refusing: start failed; retried every reap interval)", "control", control, "error", res.err)
		select {
		case <-ctx.Done():
			return
		case <-time.After(period):
		}
	}
}

// startMaintenance starts the daemon's periodic work, once, after its first
// successful start.
func startMaintenance(ctx context.Context, cfg *Config, self string) {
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
	startGate.Lock()
	startGate.reap = reap
	startGate.Unlock()
	// Worktree chains catch up even when a post-landing run was refused (no
	// space, a crash): the same maintenance, every reap interval.
	startWorktreeMaintenance(ctx, cfg, self)
	// S5: folders' shadows, lost-store restore, reaper and ledger charges.
	defer startFolderPass(ctx, cfg, self)
	startRegistrationWatch(ctx, cfg)
	// B1-B4: the sampler, the reservation ledger and reclaim until HIGH.
	theLedger = startSpaceLoop(ctx, cfg, self, theCgroups)
	// Private directories of exec -commit requests killed outright: swept at
	// start and every reap interval (and by the next exec -commit).
	// Journals of destructive actions killed midway (R4) and writeAtomic
	// temporaries: finished or swept at start and every reap interval.
	sweepExecDirs(cfg)
	recoveryPass(ctx, cfg)
	agentChannelsPtr.Load().sync()
	go func() {
		ticker := time.NewTicker(time.Duration(cfg.ReapIntervalSeconds) * time.Second)
		defer ticker.Stop()
		for {
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
				sweepExecDirs(cfg)
				recoveryPass(ctx, cfg)
				agentChannelsPtr.Load().sync()
			}
		}
	}()
}

// peerCred is the connecting client's credentials from the kernel
// (SO_PEERCRED), nil when they cannot be read.
func peerCred(conn *net.UnixConn) *unix.Ucred {
	var cred *unix.Ucred
	if raw, err := conn.SyscallConn(); err == nil {
		raw.Control(func(fd uintptr) { cred, _ = unix.GetsockoptUcred(int(fd), unix.SOL_SOCKET, unix.SO_PEERCRED) })
	}
	return cred
}

// readOnlyCommands change nothing; they run in the read_only_clients pool
// first, so status and the like answer while every other slot is taken.
var readOnlyCommands = map[string]bool{"status": true, "ps": true, "logs": true, "config": true, "list": true, "head": true, "project": true}

// admission bounds the daemon's client connections. A connection whose
// request is not yet read counts against its uid (max_clients_per_uid) and
// against max_clients + read_only_clients in total. A read request takes a
// read-only slot (read-only commands, while that pool has room) or a general
// slot, of which one uid holds at most max_clients_per_uid. Every slot is
// released when its handler ends, which a client hang-up causes.
type admission struct {
	mu                        sync.Mutex
	maxGeneral, maxRO, perUID int
	general, readOnly, unread int
	generalByUID, unreadByUID map[uint32]int
}

func newAdmission(cfg *Config) *admission {
	return &admission{maxGeneral: cfg.MaxClients, maxRO: cfg.readOnlyClients(), perUID: cfg.maxClientsPerUID(),
		generalByUID: map[uint32]int{}, unreadByUID: map[uint32]int{}}
}

// once makes a release idempotent.
func once(fn func()) func() {
	var o sync.Once
	return func() { o.Do(fn) }
}

// connect admits a connection whose request is not read yet.
func (a *admission) connect(uid uint32) (func(), string) {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.unreadByUID[uid] >= a.perUID {
		return nil, fmt.Sprintf("busy: uid %d has %d connections whose request is not read yet (max_clients_per_uid=%d per uid); retry", uid, a.unreadByUID[uid], a.perUID)
	}
	if a.unread >= a.maxGeneral+a.maxRO {
		return nil, fmt.Sprintf("busy: %d connections whose request is not read yet (max_clients + read_only_clients); retry", a.unread)
	}
	a.unread++
	a.unreadByUID[uid]++
	return once(func() {
		a.mu.Lock()
		defer a.mu.Unlock()
		a.unread--
		if a.unreadByUID[uid]--; a.unreadByUID[uid] == 0 {
			delete(a.unreadByUID, uid)
		}
	}), ""
}

// admit gives a read request its slot.
func (a *admission) admit(uid uint32, readOnly bool) (func(), string) {
	a.mu.Lock()
	defer a.mu.Unlock()
	if readOnly && a.readOnly < a.maxRO {
		a.readOnly++
		return once(func() {
			a.mu.Lock()
			defer a.mu.Unlock()
			a.readOnly--
		}), ""
	}
	if a.generalByUID[uid] >= a.perUID {
		return nil, fmt.Sprintf("busy: uid %d runs %d requests (max_clients_per_uid=%d per uid); retry", uid, a.generalByUID[uid], a.perUID)
	}
	if a.general >= a.maxGeneral {
		return nil, fmt.Sprintf("busy: %d requests are running (max_clients); retry", a.general)
	}
	a.general++
	a.generalByUID[uid]++
	return once(func() {
		a.mu.Lock()
		defer a.mu.Unlock()
		a.general--
		if a.generalByUID[uid]--; a.generalByUID[uid] == 0 {
			delete(a.generalByUID, uid)
		}
	}), ""
}

// waitServing returns once the plugin server answers a request that needs
// its metadata store open: a Stat of a key no snapshot has, answered NotFound
// by the store, within request_timeout_seconds. A connect alone proves
// nothing: the socket listens (pluginListen) before the server has opened
// the store, or when it never will, so a dial succeeded for a server that
// then failed and the daemon reported serving. No answer or another error
// fails the start attempt like a server that did not start: the daemon
// keeps the control socket and refuses with the cause (75) and retries.
// During a handover the predecessor's server shares the socket and may be
// the one that answers; it is ready, so the answer is still a proof.
func waitServing(ctx context.Context, cfg *Config, served chan error) error {
	ready := make(chan error, 1)
	go func() { ready <- pluginAnswers(ctx, cfg) }()
	select {
	case err := <-served:
		return fmt.Errorf("daemon: plugin server did not start: %v", err)
	case err := <-ready:
		return err
	case <-ctx.Done():
		return ctx.Err()
	}
}

// readinessKey is a snapshot key no snapshot has (keys the engine makes never
// start with a dot).
const readinessKey = ".readiness-probe"

func pluginAnswers(ctx context.Context, cfg *Config) error {
	conn, err := grpc.NewClient("unix://"+cfg.Socket, grpc.WithTransportCredentials(insecure.NewCredentials()))
	if err != nil {
		return fmt.Errorf("daemon: plugin server %s: connect: %w", cfg.Socket, err)
	}
	defer conn.Close()
	bound := time.Duration(cfg.RequestTimeoutSeconds) * time.Second
	callCtx, cancel := context.WithTimeout(ctx, bound)
	defer cancel()
	_, err = api.NewSnapshotsClient(conn).Stat(callCtx, &api.StatSnapshotRequest{Snapshotter: "build-overlay", Key: readinessKey},
		grpc.WaitForReady(true))
	if err == nil || grpcstatus.Code(err) == codes.NotFound {
		return nil
	}
	if errors.Is(callCtx.Err(), context.DeadlineExceeded) && ctx.Err() == nil {
		return fmt.Errorf("daemon: plugin server %s did not answer a Stat within request_timeout_seconds=%d (it accepts but its store is not serving)", cfg.Socket, cfg.RequestTimeoutSeconds)
	}
	return fmt.Errorf("daemon: plugin server %s: readiness Stat failed: %v", cfg.Socket, err)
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
			// A closed connection is its own cause (I2), with the bytes read
			// before it, not a bare EOF wrapped as a read error.
			if errors.Is(err, io.EOF) || errors.Is(err, syscall.ECONNRESET) {
				return req, files, fmt.Errorf("request line closed after %d bytes without a newline (limit %d): %w", len(data), maxRequest, err)
			}
			return req, files, fmt.Errorf("read request: %w", err)
		}
		data = append(data, buf[:n]...)
		// Two different causes, told apart (I2): the connection closed before
		// the line was complete (n == 0 with no newline seen) and a line
		// longer than the limit. Both log the byte count received.
		if n == 0 {
			return req, files, fmt.Errorf("request line closed after %d bytes without a newline (limit %d)", len(data), maxRequest)
		}
		if len(data) > maxRequest {
			return req, files, fmt.Errorf("request line too long: %d bytes without a newline (limit %d)", len(data), maxRequest)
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

const (
	peerPIDEnv     = "BUILD_SNAPSHOTTER_PEER_PID"
	peerCmdlineEnv = "BUILD_SNAPSHOTTER_PEER_CMDLINE"
)

// peerCmdline is the command line of a peer process, arguments joined by
// spaces, read from /proc when the request arrives (a peer that already
// exited, or one in a PID namespace the daemon cannot see, is named so).
func peerCmdline(pid int32) string {
	data, err := os.ReadFile(fmt.Sprintf("/proc/%d/cmdline", pid))
	if err != nil {
		return "unreadable: " + err.Error()
	}
	return strings.TrimSpace(strings.ReplaceAll(string(data), "\x00", " "))
}

// caller is the process a request came from: the daemon's peer (passed to the
// request by the daemon) or, for an operator's direct call, this process.
func caller() (pid, uid int, cmdline string) {
	if p, err := strconv.Atoi(os.Getenv(peerPIDEnv)); err == nil {
		uid, _ = strconv.Atoi(os.Getenv(peerUIDEnv))
		return p, uid, os.Getenv(peerCmdlineEnv)
	}
	return os.Getpid(), os.Getuid(), peerCmdline(int32(os.Getpid()))
}

func handle(ctx context.Context, cfg *Config, self string, conn *net.UnixConn, cred *unix.Ucred, adm *admission, unread func()) {
	defer conn.Close()
	// R8: no request is authenticated beyond its uid (one uid serves owner and
	// agents alike), so every request is audited with who sent it.
	cmdline := peerCmdline(cred.Pid)
	// The request's one id: in every record about it, in every refusal, and
	// (through $requestEnv) in the records of every process it starts.
	request := newID()[:12]
	log := logger.With("peer_uid", cred.Uid, "peer_pid", cred.Pid, "peer_cmdline", cmdline, "request", request, "daemon_pid", os.Getpid())
	// Written within a deadline, so a client that never reads its reply
	// (which may quote the client's own oversized request) cannot hold this
	// handler and its slot.
	var req controlRequest
	reply := func(r controlReply) {
		r.Request = request
		if r.Error != "" {
			// Every refusal is in the audit log once, under the request's id,
			// and flushed to it before the client gets its reply: the audit
			// write is bounded (auditbound.go), so this waits at most one
			// bound; the record is counted as dropped past it.
			log.Warn("client request refused", "argv", req.Argv, "exit", r.Exit, "error", argRedactor(req.Argv).Replace(r.Error))
			flushAudit()
		}
		data, _ := json.Marshal(r)
		_ = conn.SetWriteDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))
		_, _ = conn.Write(append(data, '\n'))
	}
	// An idle or slow peer holds a client slot for at most this long.
	_ = conn.SetReadDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))
	read, files, err := readRequest(conn)
	req = read
	_ = conn.SetReadDeadline(time.Time{})
	defer func() {
		for _, f := range files {
			f.Close()
		}
	}()
	startGate.Lock()
	gated := startGate.reason
	startGate.Unlock()
	if gated != "" {
		log.Warn("client request refused: the daemon is not serving", "argv", req.Argv, "reason", gated)
		reply(controlReply{Exit: exitTempfail, Error: gated})
		return
	}
	if err == nil {
		err = checkRequest(req.Argv, len(files)-3)
	}
	if err != nil {
		reply(controlReply{Exit: exitUsage, Error: err.Error()})
		return
	}
	runRequest(ctx, cfg, self, conn, cred, cmdline, request, req, files, log, adm, unread, reply)
}

// runRequest runs a checked request: admission, the runtime gate, the
// ledger, the request supervisor. CRED is whom it runs for: the control
// socket's peer, or the owner of the folder whose agent channel forwarded it
// (folder_agent.go).
func runRequest(ctx context.Context, cfg *Config, self string, conn *net.UnixConn, cred *unix.Ucred, cmdline, request string, req controlRequest, files []*os.File, log *slog.Logger, adm *admission, unread func(), reply func(controlReply)) {
	startGate.Lock()
	reap := startGate.reap
	startGate.Unlock()
	// The request is read: it leaves the unread stage and takes a slot of
	// its kind, or is refused naming the cap it hit.
	unread()
	release, why := adm.admit(cred.Uid, readOnlyCommands[req.Argv[0]])
	if why != "" {
		log.Warn("client request refused", "argv", req.Argv, "reason", why)
		reply(controlReply{Exit: exitTempfail, Error: why})
		return
	}
	defer release()
	// The client sends nothing after its request: any read result is the
	// client going away. Watched from here on, so a hang-up also ends a
	// request still in its runtime gate.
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
	// R7: while a project's lost store is being re-seeded (or its re-seed
	// failed), every request to it is refused here, before anything of it
	// runs: no landing enters the train, no verify runs, no rejection log.
	// `up` stays allowed: it is the operator's remedy.
	if name := flagValue(req.Argv[1:], "project"); name != "" && gatedRequest(req.Argv) {
		// The gate runs within gate_timeout (request_timeout_seconds) and
		// ends with the client: a gated request holds its slot no longer.
		gateCtx, cancel := context.WithTimeout(ctx, time.Duration(cfg.RequestTimeoutSeconds)*time.Second)
		verdict := make(chan string, 1)
		go func() { verdict <- runtimeGate(ctx, gateCtx, cfg, name) }()
		var reason string
		select {
		case reason = <-verdict:
		case <-hangup:
			cancel()
			log.Warn("client hung up during its runtime gate", "argv", req.Argv, "project", name)
			return
		case <-gateCtx.Done():
			// The gate did not finish (a step stuck on the filesystem): the
			// client is answered and the slot released; the gate's
			// goroutine is abandoned (its steps are bounded and coalesced).
			// A gate that ends at its own deadline names the step; it is
			// given gateGrace to say so.
			select {
			case reason = <-verdict:
			case <-time.After(gateGrace):
				reason = fmt.Sprintf("runtime gate of project %s did not finish within %ds (request_timeout_seconds); nothing was built", name, cfg.RequestTimeoutSeconds)
				log.Warn("runtime gate abandoned at its deadline", "argv", req.Argv, "project", name)
			}
		}
		cancel()
		if reason != "" {
			log.Warn("client request refused: store lost", "argv", req.Argv, "project", name)
			reply(controlReply{Exit: exitTempfail, Error: reason})
			return
		}
	}
	// An up request's declared mounts are checked here, outside any request
	// namespace, where root's ownership is visible as uid 0 (inside, every
	// unmapped owner looks the same): the child then reads the same bytes.
	if req.Argv[0] == "up" && len(files) > 3 {
		name, err := strictMountOwners(cfg, files)
		if err != nil {
			code := exitUsage
			var later refusal
			if errors.As(err, &later) {
				code = exitTempfail
			}
			reply(controlReply{Exit: code, Error: err.Error()})
			return
		}
		// R7: an operator's up takes over the project's restore: a running
		// restore of that project (only) is cancelled and waited for, and
		// none starts until the up has ended.
		if name != "" {
			takeOverRestore(name)
			defer releaseTakeOver(name)
		}
	}
	// A client's report of its worktree's trash and upper bytes (it alone can
	// read its upper) goes into the ledger, shown by status.
	flags := parseFlags(req.Argv[1:])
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
		key := worktreeKey
		if kind == "folder" {
			key = flags["id"]
		}
		job, err = theLedger.admit(ctx, kind, flags["project"], key)
		if err == nil && kind != "worktree" && kind != "folder" {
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
	cmd.Env = append(scrubEnv(os.Environ()), peerUIDEnv+"="+strconv.Itoa(int(cred.Uid)),
		peerPIDEnv+"="+strconv.Itoa(int(cred.Pid)), peerCmdlineEnv+"="+cmdline,
		// status inside the request's PID namespace cannot see the daemon's
		// pid; the daemon names itself.
		daemonPIDEnv+"="+strconv.Itoa(os.Getpid()), requestEnv+"="+request)
	if req.Quiet {
		cmd.Env = append(cmd.Env, requestQuietEnv+"=1")
	}
	if req.Argv[0] == "folder" {
		cmd.Env = append(cmd.Env, hostProcsEnv+"="+folderHostProcs(cfg, req.Argv))
	}
	cmd.Stdin, cmd.Stdout, cmd.Stderr = files[0], files[1], files[2]
	// The supervisor reports the command's exit status on its own pipe as
	// soon as the command has ended (supervisor.go): the daemon answers
	// the client then, without waiting for leftovers stuck in the kernel.
	reportR, reportW, err := os.Pipe()
	if err != nil {
		reply(controlReply{Exit: exitFailure, Error: err.Error()})
		return
	}
	defer reportR.Close()
	cmd.ExtraFiles = append(append([]*os.File{}, files[3:]...), reportW)
	cmd.Env = append(cmd.Env, supervisorReportEnv+"="+strconv.Itoa(3+len(files)-3))
	// A session of its own (and so a process group of its own): a signal a
	// project's code sends to its group (kill(0)) never reaches the daemon.
	cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGTERM, Setsid: true}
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
		reportW.Close()
		log.Error("client request failed to start", "argv", req.Argv, "error", err)
		reply(controlReply{Exit: exitFailure, Error: err.Error()})
		return
	}
	reportW.Close()
	log.Info("client request started", "argv", req.Argv, "child", cmd.Process.Pid)
	for _, f := range files {
		f.Close()
	}
	files = nil
	done := make(chan struct{})
	go func() { _ = cmd.Wait(); close(done) }()
	reported := make(chan int, 1)
	go func() {
		var buf [16]byte
		n, _ := io.ReadFull(reportR, buf[:])
		if code, err := strconv.Atoi(strings.TrimSpace(string(buf[:n]))); err == nil && n > 0 {
			reported <- code
		}
	}()
	// H9: once the command's status is known the supervisor's own exit is
	// waited for until only processes stuck in the kernel are left
	// (awaitSupervisor; at most request_timeout_seconds after a
	// termination's SIGKILL): a leftover stuck in uninterruptible I/O keeps the
	// supervisor (the init of the request's PID namespace) from exiting,
	// and the client is answered and the slot released without it; the
	// supervisor is reaped whenever it ends.
	abandoned, code := false, 0
	select {
	case <-done:
	case <-hangup:
		log.Warn("client hung up; terminating its command", "event", "client_gone", "argv", req.Argv, "child", cmd.Process.Pid)
		abandoned = !terminate(cfg, cmd, done)
		code = 128 + int(syscall.SIGKILL)
	case <-ctx.Done():
		log.Warn("daemon stopping; terminating client command", "argv", req.Argv, "child", cmd.Process.Pid)
		abandoned = !terminate(cfg, cmd, done)
		code = 128 + int(syscall.SIGKILL)
	case code = <-reported:
		abandoned = !awaitSupervisor(cfg, cmd.Process.Pid, done)
	}
	signaled := ""
	if abandoned {
		log.Warn("request supervisor has not exited; answering the client without it (a leftover stuck in the kernel?)",
			"argv", req.Argv, "child", cmd.Process.Pid, "exit", code, "bound_s", cfg.RequestTimeoutSeconds)
	} else {
		code = cmd.ProcessState.ExitCode()
		if status, ok := cmd.ProcessState.Sys().(syscall.WaitStatus); ok && status.Signaled() {
			code = 128 + int(status.Signal())
			signaled = status.Signal().String()
		}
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
		msg := fmt.Sprintf("exceeded its memory limit %d (memory.max of its cgroup, %d x its reservation %d: what it wrote to tmpfs and its processes' memory; %d charges failed, %d processes OOM-killed)",
			limit, reservationFactor, limit/reservationFactor, ooms, kills)
		if theLedger != nil {
			theLedger.jobExceeded()
		}
		log.Warn("client request exceeded its memory limit", "argv", req.Argv, "memory_max", limit, "written", written, "ooms", ooms, "oom_kills", kills, "supervisor_signal", signaled)
		reply(controlReply{Exit: max(code, 1), Error: msg})
	} else {
		// supervisor_signal: the request's supervisor itself died by a signal
		// (empty: it exited and relayed its command's status).
		log.Info("client request finished", "argv", req.Argv, "exit", code, "supervisor_signal", signaled, "memory_max", limit, "written", written)
		reply(controlReply{Exit: code})
	}
	// The records this request produced (started/finished, the argv ref)
	// must be on disk before a reader can observe the reply's effect:
	// flush before the post-reply actions whose side effects are observable
	// (dropWorktree writes the ledger, extendWorktreeChain appends to the
	// project's chain).
	flushAudit()
	if req.Argv[0] == "wtchain" && flags["op"] == "unregister" && code == 0 && theLedger != nil {
		theLedger.dropWorktree(flags["project"], worktreeKey)
	}
	if req.Argv[0] == "folder" && flags["op"] == "release" && code == 0 && theLedger != nil {
		theLedger.dropFolder(flags["id"])
	}
	if req.Argv[0] == "folder" && code == 0 && flags["op"] != "ls" {
		// S5: the folder pass (shadows, ledger charges) catches up now.
		kickFolderPass()
	}
	if req.Argv[0] == "folder" && (flags["op"] == "create" || flags["op"] == "adopt" || flags["op"] == "release") && code == 0 {
		// The folder's agent channel opens with the folder and closes with it.
		agentChannelsPtr.Load().sync()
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
// awaitSupervisor waits for a request's supervisor once it has reported the
// command's status. Everything left of the request was SIGKILLed then, and
// the reply must not overtake its teardown ("nothing outlives the reply"),
// however slow; only what is stuck in the kernel is not waited for: the
// supervisor is abandoned when every process left in the request's PID
// namespace has been stuck (D) or dead (Z) for two polls in a row, or after
// cleanup_timeout_seconds + request_timeout_seconds in any case. Reports
// whether the supervisor exited.
func awaitSupervisor(cfg *Config, outer int, done chan struct{}) bool {
	limit := time.After(cfg.cleanupTimeout() + cfg.fsTimeout())
	poll := time.NewTicker(100 * time.Millisecond)
	defer poll.Stop()
	stuckPolls := 0
	for {
		select {
		case <-done:
			return true
		case <-limit:
			return false
		case <-poll.C:
		}
		if requestStuck(outer) {
			stuckPolls++
		} else {
			stuckPolls = 0
		}
		if stuckPolls >= 2 {
			return false
		}
	}
}

// requestStuck reports whether the request under the outer supervisor OUTER
// has processes left besides its init and every one of their threads is in
// uninterruptible sleep (D) or dead (Z, X).
func requestStuck(outer int) bool {
	procs, err := os.ReadDir("/proc")
	if err != nil {
		return false
	}
	pids := []int{}
	inner := 0
	for _, e := range procs {
		pid, err := strconv.Atoi(e.Name())
		if err != nil {
			continue
		}
		pids = append(pids, pid)
		if inner == 0 && procPPID(pid) == outer {
			inner = pid
		}
	}
	if inner == 0 {
		return false
	}
	ns, err := os.Readlink(fmt.Sprintf("/proc/%d/ns/pid", inner))
	if err != nil {
		return false
	}
	left := 0
	for _, pid := range pids {
		if pid == inner || pid == outer {
			continue
		}
		if other, err := os.Readlink(fmt.Sprintf("/proc/%d/ns/pid", pid)); err != nil || other != ns {
			continue
		}
		tasks, err := os.ReadDir(fmt.Sprintf("/proc/%d/task", pid))
		if err != nil {
			continue // gone meanwhile
		}
		for _, t := range tasks {
			switch procState(fmt.Sprintf("/proc/%d/task/%s/stat", pid, t.Name())) {
			case 'D', 'Z', 'X', 0:
			default:
				return false
			}
		}
		left++
	}
	return left > 0
}

// procStat returns the fields of a /proc stat file after the command name.
func procStat(path string) []string {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil
	}
	i := bytes.LastIndexByte(data, ')')
	if i < 0 {
		return nil
	}
	return strings.Fields(string(data[i+1:]))
}

func procState(path string) byte {
	if f := procStat(path); len(f) > 0 && len(f[0]) > 0 {
		return f[0][0]
	}
	return 0
}

func procPPID(pid int) int {
	if f := procStat(fmt.Sprintf("/proc/%d/stat", pid)); len(f) > 1 {
		ppid, _ := strconv.Atoi(f[1])
		return ppid
	}
	return 0
}

// gateGrace is how long past its deadline a runtime gate may take to report
// which of its steps did not finish, before the daemon answers without it.
const gateGrace = 500 * time.Millisecond

// terminate ends a request's supervisor: SIGTERM, then SIGKILL after the
// cleanup timeout, then at most request_timeout_seconds more. It reports
// whether the supervisor exited; one that did not (stuck in the kernel) is
// abandoned and reaped whenever it ends.
func terminate(cfg *Config, cmd *exec.Cmd, done chan struct{}) bool {
	_ = cmd.Process.Signal(syscall.SIGTERM)
	select {
	case <-done:
		return true
	case <-time.After(cfg.cleanupTimeout() + 5*time.Second):
		logger.Error("request supervisor did not finish; killing it", "supervisor", cmd.Process.Pid)
		_ = cmd.Process.Kill()
	}
	select {
	case <-done:
		return true
	case <-time.After(cfg.fsTimeout()):
		return false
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
	return callRequest(ctx, controlRequest{Argv: argv}, stdin, stdout, stderr, extra...)
}

func callRequest(ctx context.Context, request controlRequest, stdin, stdout, stderr *os.File, extra ...*os.File) (int, error) {
	reply, err := callRequestReply(ctx, request, stdin, stdout, stderr, extra...)
	return reply.Exit, err
}

// callRequestReply is callRequest returning the daemon's whole reply.
func callRequestReply(ctx context.Context, request controlRequest, stdin, stdout, stderr *os.File, extra ...*os.File) (controlReply, error) {
	argv := request.Argv
	path := controlPath()
	conn, err := net.DialUnix("unix", nil, &net.UnixAddr{Name: path, Net: "unix"})
	if err != nil {
		return controlReply{}, fmt.Errorf("client: connect to the pipeline daemon at %s (set $%s, or pass -config to run locally): %w", path, controlEnv, err)
	}
	defer conn.Close()
	data, err := json.Marshal(request)
	if err != nil {
		return controlReply{}, err
	}
	fds := []int{int(stdin.Fd()), int(stdout.Fd()), int(stderr.Fd())}
	for _, f := range extra {
		fds = append(fds, int(f.Fd()))
	}
	if _, _, err := conn.WriteMsgUnix(append(data, '\n'), unix.UnixRights(fds...), nil); err != nil &&
		!errors.Is(err, syscall.EPIPE) && !errors.Is(err, syscall.ECONNRESET) {
		return controlReply{}, fmt.Errorf("client: send request to %s: %w", path, err)
	}
	// EPIPE/ECONNRESET: a daemon at its connection cap answers and closes
	// before reading; its answer is still to be read below.
	stop := context.AfterFunc(ctx, func() { conn.Close() })
	defer stop()
	line, err := bufio.NewReader(conn).ReadBytes('\n')
	if ctx.Err() != nil {
		return controlReply{}, ctx.Err()
	}
	if err != nil {
		return controlReply{}, fmt.Errorf("client: the daemon at %s closed the connection without an exit status: %w", path, err)
	}
	var reply controlReply
	if err := json.Unmarshal(line, &reply); err != nil {
		return controlReply{}, fmt.Errorf("client: parse reply %q: %w", line, err)
	}
	if reply.Error != "" {
		fmt.Fprintf(os.Stderr, "build-snapshotter: daemon refused %s (request %s): %s\n", argv[0], reply.Request, reply.Error)
	}
	return reply, nil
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
func strictMountOwners(cfg *Config, files []*os.File) (string, error) {
	data, err := readClientFile(cfg, files[3])
	if err != nil {
		return "", err
	}
	fd, err := unix.MemfdCreate("project-file", unix.MFD_CLOEXEC)
	if err != nil {
		return "", err
	}
	copied := os.NewFile(uintptr(fd), "project-file")
	if _, err := copied.Write(data); err != nil {
		copied.Close()
		return "", err
	}
	if _, err := copied.Seek(0, io.SeekStart); err != nil {
		copied.Close()
		return "", err
	}
	files[3].Close()
	files[3] = copied
	spec, err := parseProjectFile(cfg, data)
	if err != nil {
		return "", nil // the command reports what is wrong with the file
	}
	if spec.Landing == nil {
		return spec.Project, nil
	}
	for _, dir := range spec.Landing.Mounts {
		if err := rootOnly(dir); err != nil {
			return "", fmt.Errorf("up: landing.mounts %s: %v", dir, err)
		}
	}
	return spec.Project, nil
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

// testAllocate, under BUILD_SNAPSHOTTER_TEST_ALLOCATE=BYTES (tests only), is
// a runaway allocation in the daemon itself: it touches BYTES of anonymous
// memory in 64 MiB steps and keeps them (scenario memory_runaway_capped: the
// daemon's memory ceiling must end it). Bounded, so a harness without the
// ceiling fails the scenario instead of exhausting the host.
var testAllocated [][]byte

func testAllocate(total uint64) {
	const step = 64 << 20
	for done := uint64(0); done < total; done += step {
		b := make([]byte, step)
		for i := 0; i < len(b); i += 4096 {
			b[i] = 1
		}
		testAllocated = append(testAllocated, b)
		time.Sleep(10 * time.Millisecond)
	}
	logger.Info("test allocation done", "bytes", total)
}

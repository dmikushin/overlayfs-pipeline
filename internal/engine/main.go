package engine

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"net"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"runtime"
	"slices"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

const usageTemplate = `usage: %s <command> [-config FILE] [flags]

  %s -version   print the release commit, build date, state format and whether test hooks are built in

Every command reads the config named by -config or $BUILD_SNAPSHOTTER_CONFIG.

  init      create a config and its private directories (provision.sh)
  journal-points  print the kill points of every destructive action (R4 tests)
  check-quota-mount PATH
            fail (exit 1, with the fstab line needed) unless the filesystem
            holding PATH is mounted with usrquota (provision.sh, the unit)
  serve     run the OverlayFS snapshot plugin on the configured socket
  status    show configuration, head, pause flag, space and inventory
  head      print the published generation
  list      list snapshots (-usage adds bytes and inodes)
  run       commit a command's result in a mounted snapshot as NAME (up starts it to
            materialize a git base's source): run -commit NAME [-generation G] [-protect R]... -- cmd...
  sweep     reclaim unprotected snapshots: sweep [-apply] [-everything] [ROOT...]
  remove    delete one unprotected committed leaf: remove [-apply] NAME
  archive   write a committed snapshot as tar: archive -o FILE NAME
  restore   create a snapshot from tar: restore -i FILE [-head [-expect OLD]] NAME
  pin       hold a lease on NAME (an existing snapshot) while a command runs: pin NAME -- cmd...
  pause     refuse new builds: pause -reason TEXT
  resume    admit builds again
  daemon    run the plugin and serve clients on the config's control socket
  check-state  exit 0 if this release accepts the state format on disk (its own or an older one), non-zero naming both formats if not
  handover  PREFIX: hand the serving daemons over to the release PREFIX/current names (install.sh --activate, systemctl reload)
  generation  print the generation snapshot of the project's published line: generation -project P

Projects (declared by overlayfs-pipeline.yml in the project's repository):
  up        converge a project to its file: up [-f FILE] [--source REPO] (--source: HEAD of REPO becomes the source of a new project
            or fast-forwards an existing one; its tree is checked out into a snapshot at path:,
            no project code runs)
  down      mark the project down: down PROJECT (operator: -project P -purge also deletes it)
  ps        one line per project
  config    print the stored project file: config [PROJECT]
  logs      audit records about a project: logs [-project P] (the last 200); logs [-full-argv] REQUEST (every record and the transcript of one request)
  explain   what happened to a request: explain [-full-argv] REQUEST|COMMIT (who, when, phase, outcome, cause, snapshot)
  project   print the project's canonical repository and published ref: project -project P
  folder    agent folders: folder create --project P [--name N] [--base REV] | release ID | ls | status ID |
            rechain ID [--base REV] | lease ID | unlease ID  [--json]
  agent     inside a folder's sandbox: one request to the folder's agent channel ($BUILD_SNAPSHOTTER_AGENT): agent OP ...

Without -config and $BUILD_SNAPSHOTTER_CONFIG, up, down, ps, config, logs,
explain, project, status, list, head, sweep (plan only) and folder
are sent to the daemon at $BUILD_SNAPSHOTTER_CONTROL (default
/run/overlayfs-pipeline/control.sock). Everything else is for operators, run
as the service user with -config.

Internal (started by the engine itself, not for users): folder-mount,
folder-job, mount-worker, mount-worker-wait, fork-mount-helper,
build-exec-gate, request-supervisor, fs-read, audit-append, restore-runtime
(a project's restore after a store loss).

Exit status: 0 success, 1 failure, 2 usage, 75 refused for now (paused, low
space, lock timeout); a failing build command keeps its own status.
`

// serviceUmask is the unit's UMask (deploy/overlayfs-pipeline.service).
const serviceUmask = 0o027

// The two command surfaces of the engine, each its own program: PROGRAM is
// the value Main's caller passes.
const (
	// ProgramWorkspaced is the service's program (cmd/workspaced): the daemon,
	// the service-side commands and the internal ones the engine re-executes.
	ProgramWorkspaced = "workspaced"
	// ProgramWorkspace is the user's program (cmd/workspace): commands run as
	// the caller, sent to the daemon over its control socket, and the hidden
	// per-container unit process.
	ProgramWorkspace = "workspace"
)

// Main is the entry point of both programs (cmd/workspaced, cmd/workspace):
// PROGRAM says which command surface to serve -- the daemon's and the
// service's for workspaced, the user's and the operator-through-socket's for
// workspace. The name is passed in, never read from argv[0]: the binary a
// caller installed it as no longer decides what it does.
// program is the surface this process serves (ProgramWorkspaced or
// ProgramWorkspace). The service-side paths below re-exec the ENGINE for their
// own work (a folder job, a deferred rechain, the request supervisor), and in
// the user's program that engine is a separate binary: they call engineBin.
var program string

func Main(prog string) {
	program = prog
	// The package's default logger names the program, and the program is only known now.
	logger = newLogger()
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	// A write to a stdout or stderr whose reader is gone returns EPIPE
	// instead of killing the process: what a client does with its
	// descriptors must not change an outcome or an exit status. Commands
	// started from here get the default disposition back at exec.
	signal.Notify(make(chan os.Signal, 1), syscall.SIGPIPE)
	err := dispatch(ctx, os.Args[1:])
	if err == nil {
		flushClient()
		return
	}
	code := exitCode(err)
	var status exitStatus
	switch {
	case finalLogged || errors.As(err, &status):
	case ctx.Err() != nil:
		// Stopped on purpose (SIGTERM/SIGINT): a request the client left,
		// a daemon stopping. Not a failure.
		logger.Info("cancelled", "after", err.Error(), "exit", code)
	default:
		logger.Error(err.Error(), "exit", code)
	}
	flushClient()
	os.Exit(code)
}

// workspaceProgramName is the installed name of the user's program: the
// engine looks for it beside itself when it must run the daemon's own work
// from the user's process.
const workspaceProgramName = "workspace"

// engineBin is the binary a service-side path re-executes to do the engine's
// own work: this process when it is workspaced, and the workspaced installed
// beside it when it is the user's workspace (the workerBinary under a minimal
// root, or a systemd unit, may start it too). Called from the daemon and the
// jobs; a user's command that would reach one of them is a bug, and the error
// says so instead of silently running the user's program as the engine.
func engineBin() (string, error) {
	self, err := os.Executable()
	if err != nil {
		return "", err
	}
	if program != ProgramWorkspace {
		return self, nil
	}
	sibling := filepath.Join(filepath.Dir(self), programNameForSelf(ProgramWorkspaced))
	if _, err := os.Stat(sibling); err != nil {
		return "", fmt.Errorf("workspace: this build has no workspaced beside it (%s): the service's work runs in the daemon, and a command that needs it must be sent through the control socket", sibling)
	}
	return sibling, nil
}

// programName is the name of the program this process runs as (workspaced or workspace): the
// name its messages carry, and the one a reader types for the same command.
func programName() string { return programNameForSelf(program) }

// usageText is the usage of the program this process runs as; usageTemplate names it twice.
func usageText() string { return fmt.Sprintf(usageTemplate, programName(), programName()) }

// programNameForSelf maps a program to the name its binary is installed as.
func programNameForSelf(p string) string {
	if p == ProgramWorkspace {
		return workspaceProgramName
	}
	return "workspaced"
}

// finalLogged reports that dispatch already wrote the final error to the
// audit log; main then only exits.
var finalLogged bool

func exitCode(err error) int {
	var exit *exec.ExitError
	var use usageError
	var refused refusal
	var status exitStatus
	switch {
	case errors.As(err, &status):
		return int(status)
	case errors.As(err, &use):
		return exitUsage
	case errors.As(err, &refused):
		return exitTempfail
	case errors.As(err, &exit) && exit.ExitCode() > 0:
		return exit.ExitCode()
	}
	return exitFailure
}

// versionAsked: ARGS ask for the release identity, a question no command of
// either name answers differently.
func versionAsked(args []string) bool {
	return len(args) > 0 && (args[0] == "-version" || args[0] == "--version" || args[0] == "version")
}

// unsplitClientCommands: client commands whose service form still has no name in `workspace` (its ps, down
// and logs are the container's). They keep the old route - this program answers them over the socket - until
// those names are settled; every other client command is workspace's alone.
var unsplitClientCommands = []string{"ps", "down", "logs"}

func dispatch(ctx context.Context, args []string) (err error) {
	// -version is answered first, by both programs: it is one build, so both
	// report the same identity (the harness refuses a binary that does not).
	if versionAsked(args) {
		printVersion()
		return nil
	}
	if program == ProgramWorkspace {
		setupLogging(nil, "workspace")
		return workspaceCommand(ctx, args)
	}
	if len(args) == 0 || args[0] == "-h" || args[0] == "help" || args[0] == "--help" {
		fmt.Fprint(os.Stderr, usageText())
		if len(args) == 0 {
			return usageError{errors.New("no command given")}
		}
		return nil
	}
	command, args := args[0], args[1:]
	rawArgs := args
	// Without a config a client command is the workspace program's: it is the
	// one that talks to the daemon (R3: `workspace` carries the user's and the
	// operator's commands), and this program says so instead of answering a
	// command whose home is the other binary.
	if slices.Contains(clientCommands, command) && !flagBefore(args, "config") && os.Getenv(configEnv) == "" {
		if slices.Contains(unsplitClientCommands, command) {
			// ps, down and logs are also this program's container words in `workspace`: the service's forms of
			// them have no name there yet, so they keep answering here until the R3 split names them.
			setupLogging(nil, command)
			return client(ctx, command, args)
		}
		return usageError{fmt.Errorf("%s is the workspace program's command: run `%s %s` as yourself, "+
			"or set the service's config (workspaced %s -config FILE) to run it here as the service user",
			command, programNameForSelf(ProgramWorkspace), command, command)}
	}
	if command == "daemon" || command == "serve" || command == "init" {
		// The unit's UMask=0027 (and for init, which makes the service's
		// directories), also when started directly: the modes of
		// what the service creates (0640 logs, 0750 directories) do not
		// depend on the caller's umask.
		unix.Umask(serviceUmask)
	}
	switch command {
	case "folder":
		return folderCommand(ctx, args)
	case "agent":
		setupLogging(nil, command)
		return agentClient(ctx, args)
	case "folder-mount", "folder-job":
		return folderUnitCommand(command, args)
	case "journal-points":
		return printJournalPoints(os.Stdout)
	case "mount-worker":
		return mounted(ctx, args)
	case "mount-worker-wait":
		return mountWorkerWait(args)
	case "fork-mount-helper":
		return forkMountHelper(args)
	case "build-exec-gate":
		return buildExecGate(args)
	case "request-supervisor":
		return superviseRequest(args)
	case "fs-read":
		if code := fsReadMain(); code != 0 {
			return exitStatus(code)
		}
		return nil
	case "audit-append":
		if code := auditAppendMain(); code != 0 {
			return exitStatus(code)
		}
		return nil
	case "init":
		return initPipeline(args)
	case "handover":
		setupLogging(nil, command)
		return handoverCommand(args)
	case "check-quota-mount":
		return checkQuotaMount(args)
	}
	flags := flag.NewFlagSet(command, flag.ContinueOnError)
	configPath := configFlag(flags)
	var generation, commit, reason, output, input, expect string
	var apply, everything, usageFlag, asJSON, setHead, purge, fullArgv bool
	var protect stringList
	var projectFlag, tip string
	objectsFD, fileFD, modulesFD := -1, -1, -1
	var kind, tarSHA string
	tarFD, tarBytes := -1, int64(0)
	switch command {
	case "daemon", "check-state":
	case "explain":
		flags.BoolVar(&fullArgv, "full-argv", false, "print the requests' full command lines (audited); default: command, project and argument count")
	case "project", "generation", "down", "config", "logs", "restore-runtime":
		flags.StringVar(&projectFlag, "project", "", "project name")
		switch command {
		case "logs":
			flags.BoolVar(&fullArgv, "full-argv", false, "logs REQUEST: keep the full command lines in the records (audited)")
		case "down":
			flags.BoolVar(&purge, "purge", false, "also delete the canonical repository and the stored file (operator only)")
		}
	case "up":
		flags.IntVar(&fileFD, "file-fd", -1, "descriptor carrying the project file (required)")
		flags.StringVar(&kind, "kind", "", "kind of base: git (default) or overlay")
		flags.IntVar(&tarFD, "tar-fd", -1, "descriptor carrying a tar of the base's directory (up -kind overlay)")
		flags.Int64Var(&tarBytes, "tar-bytes", 0, "the tar's byte count, as the client declares it (up -kind overlay)")
		flags.StringVar(&tarSHA, "tar-sha256", "", "the tar's sha256, as the client declares it (up -kind overlay)")
		flags.IntVar(&objectsFD, "objects-fd", -1, "descriptor carrying a pack with the first published commit of a new project")
		flags.StringVar(&tip, "tip", "", "the first published commit of a new project")
		flags.IntVar(&modulesFD, "modules-fd", -1, "descriptor carrying a tar of packs of the submodule commits of the published tip")
	case "serve", "head", "resume", "pin", "ps":
	case "status":
		flags.BoolVar(&asJSON, "json", false, "print one JSON object")
	case "list":
		flags.BoolVar(&usageFlag, "usage", false, "add size and inode columns (scans active uppers)")
	case "run":
		flags.StringVar(&generation, "generation", "", "committed parent; defaults to current head")
		flags.StringVar(&commit, "commit", "", "commit a named snapshot without updating head")
		flags.Var(&protect, "protect", "root kept by automatic maintenance (repeatable)")
	case "sweep", "remove":
		flags.BoolVar(&apply, "apply", false, "perform removals; without it only the plan is printed")
		if command == "sweep" {
			flags.BoolVar(&everything, "everything", false, "allow a sweep with no roots at all")
		}
	case "archive":
		flags.StringVar(&output, "o", "", "absolute path of the tar file to create")
	case "restore":
		flags.StringVar(&input, "i", "", "absolute path of a tar file written by archive")
		flags.BoolVar(&setHead, "head", false, "publish the restored snapshot as head (compare-and-swap)")
		flags.StringVar(&expect, "expect", "", "current head required by -head (empty: no head)")
	case "pause":
		flags.StringVar(&reason, "reason", "", "why builds are paused (required)")
	default:
		fmt.Fprint(os.Stderr, usageText())
		return usageError{fmt.Errorf("unknown command %q", command)}
	}
	if err := flags.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return usageError{err}
	}
	// The read-only commands must answer and exit on a hung filesystem:
	// their config and state format are read by fs-read helpers (fsread.go),
	// status reads the rest by groups in helpers, the others run whole in a
	// helper; none opens anything for writing (no audit log, no transcript;
	// the daemon records the request in its own log).
	readOnlyCmd := command == "status" || readOnlyHelped[command]
	// The helper itself (fsReadHelperEnv) reads directly: its caller bounds it.
	mustAnswer := readOnlyCmd && os.Getenv(fsReadHelperEnv) == ""
	var cfg *Config
	if mustAnswer {
		cfg, err = loadConfigBounded(*configPath)
	} else {
		cfg, err = loadConfig(*configPath)
	}
	if err != nil {
		return err
	}
	logCfg := cfg
	if command == "check-state" || readOnlyCmd {
		// Read-only: run as root by install.sh --rollback, it must not create
		// the audit log or its lock (root-owned files the service cannot open).
		// Exception: explain/logs with -full-argv disclose a request's command
		// line, and that disclosure is itself audited (event=full_argv), so
		// they open the audit log for that one record. Without -full-argv
		// nothing is written (the logger stays the discard logger).
		logCfg = nil
		if fullArgv && (command == "explain" || command == "logs") {
			logCfg = cfg
		}
	}
	audit := setupLogging(logCfg, command)
	// The daemon migrates an older state at its start, or serves refusals;
	// check-state reports whether this release accepts the state; every
	// other command needs the state in this release's format.
	if command != "daemon" && command != "check-state" {
		check := checkStateFormat
		if mustAnswer {
			check = checkStateFormatBounded
		}
		if found, ferr := check(cfg); ferr != nil {
			if command == "status" {
				commit, _ := releaseID()
				fmt.Fprintf(clientStdout, "release=%s\nstate_format_version=%d\nstate_format_supported=%d\nstate_format_error=%s\n",
					commit, found, stateFormatVersion, ferr)
			}
			audit.Close()
			return ferr
		}
	}
	defer func() {
		// The final error goes to the audit log before it is closed: refusals
		// (exit 75) and failures were otherwise visible only on the caller's
		// stderr.
		if err != nil && !helperRelayed {
			if ctx.Err() != nil {
				// Stopped on purpose (a cancelled speculative build, a
				// client that left, down): not a failure.
				logger.Info("cancelled", "after", err.Error(), "exit", exitCode(err))
			} else {
				logger.Error(err.Error(), "exit", exitCode(err))
			}
			finalLogged = true
		}
		audit.Close()
	}()
	positional := flags.Args()
	if !slices.Contains([]string{"run", "sweep", "remove", "archive", "restore", "pin", "logs", "explain"}, command) && len(positional) != 0 {
		return usageError{fmt.Errorf("%s takes no positional arguments", command)}
	}
	if mustAnswer && readOnlyHelped[command] {
		return runCommandHelper(cfg, command, rawArgs)
	}
	if readOnlyHelped[command] && os.Getenv(fsReadHelperEnv) != "" && fsWriteProbe("cmd-"+command) {
		// Test hook (integration_test.py auditbound_dstate_selftest): the
		// command's helper opens a file for writing first, which on a frozen
		// filesystem sleeps where SIGKILL does not reach.
		if f, err := os.Create(filepath.Join(cfg.State, ".fs-read-write-probe")); err == nil {
			f.Close()
		}
	}
	switch command {
	case "status":
		return status(ctx, cfg, asJSON)
	case "serve":
		return serve(ctx, cfg)
	case "daemon":
		return daemon(ctx, cfg, cfg.Control)
	case "check-state":
		return printCheckState(cfg)
	case "generation":
		return printGeneration(ctx, cfg, projectFlag)
	case "project":
		return projectCommand(cfg, projectFlag)
	case "up":
		if fileFD < 0 {
			return usageError{errors.New("up requires -file-fd (the client sends the project file)")}
		}
		if kind == overlayKindName {
			if tarFD < 0 {
				return usageError{errors.New("up -kind overlay requires -tar-fd, -tar-bytes and -tar-sha256 (the client sends its tar)")}
			}
			return overlayUp(ctx, cfg, fileFD, tarFD, tarBytes, tarSHA, overlaySeed)
		}
		if kind != "" && kind != "git" {
			return usageError{fmt.Errorf("up -kind %s: the kinds are git and overlay", kind)}
		}
		return up(ctx, cfg, fileFD, objectsFD, modulesFD, tip)
	case "down":
		if projectFlag == "" {
			return usageError{errors.New("down requires -project P")}
		}
		return down(ctx, cfg, projectFlag, purge)
	case "restore-runtime":
		if projectFlag == "" {
			return usageError{errors.New("restore-runtime: -project is required")}
		}
		return restoreRuntime(ctx, cfg, projectFlag)
	case "ps":
		return ps(ctx, cfg)
	case "config":
		return showConfig(cfg, projectFlag)
	case "logs":
		if len(positional) == 1 && projectFlag == "" && requestIDPattern.MatchString(positional[0]) {
			return logsOfRequest(cfg, positional[0], fullArgv)
		}
		if len(positional) != 0 {
			return usageError{errors.New("logs takes -project P (its last 200 records) or one request id (all its records and its transcript)")}
		}
		return logs(cfg, projectFlag)
	case "explain":
		return explain(cfg, positional, fullArgv)
	case "head":
		head, err := readHead(cfg.State)
		if err == nil {
			fmt.Fprintln(clientStdout, head)
		}
		return err
	case "pause":
		if strings.TrimSpace(reason) == "" {
			return usageError{errors.New("pause requires -reason")}
		}
		if err := writeAtomic(cfg.pausedFile(), []byte(reason+"\n")); err != nil {
			return fmt.Errorf("pause: %w", err)
		}
		logger.Info("admission paused", "reason", reason)
		return nil
	case "resume":
		if err := os.Remove(cfg.pausedFile()); err != nil && !errors.Is(err, os.ErrNotExist) {
			return fmt.Errorf("resume: %w", err)
		}
		logger.Info("admission resumed")
		return nil
	case "pin":
		if len(positional) < 3 || positional[1] != "--" {
			return usageError{errors.New("pin requires NAME -- command [args...]")}
		}
		if err := checkName("snapshot name", positional[0]); err != nil {
			return err
		}
		return pin(ctx, cfg, positional[0], positional[2:])
	case "run":
		if len(positional) == 0 || commit == "" {
			return usageError{errors.New("run requires -commit NAME -- command [args...]")}
		}
		for _, name := range append([]string{commit, generation}, protect...) {
			if name != "" {
				if err := checkName("snapshot name", name); err != nil {
					return err
				}
			}
		}
		return runBuild(ctx, cfg, buildOptions{parent: generation, name: commit, protect: protect, args: positional})
	}
	sn, closeConn, err := dial(cfg)
	if err != nil {
		return err
	}
	defer closeConn()
	switch command {
	case "list":
		return list(ctx, readOnly{sn, cfg.readonlyPluginTimeout()}, usageFlag)
	case "sweep":
		// Names are printed after the sweep has released the maintenance
		// lock: a caller that does not read them cannot hold everyone up.
		var names []string
		result, err := sweep(ctx, cfg, sn, positional, apply, everything, func(name string) { names = append(names, name) })
		for _, name := range names {
			fmt.Fprintln(clientStdout, name)
		}
		fmt.Fprintf(clientStdout, "kept=%d eligible=%d removed=%d failed=%d left=%d leases_removed=%d apply=%t\n", result.Kept, result.Eligible, result.Removed, result.Failed, result.Left, result.LeasesRemoved, apply)
		return err
	case "remove":
		if len(positional) != 1 {
			return usageError{errors.New("remove requires exactly one snapshot name")}
		}
		return safeRemove(ctx, cfg, sn, positional[0], apply)
	case "archive":
		if len(positional) != 1 {
			return usageError{errors.New("archive requires -o FILE and one snapshot name")}
		}
		return archiveSnapshot(ctx, cfg, sn, positional[0], output)
	case "restore":
		if len(positional) != 1 {
			return usageError{errors.New("restore requires -i FILE and one snapshot name")}
		}
		if err := checkName("snapshot name", positional[0]); err != nil {
			return err
		}
		if expect != "" && !setHead {
			return usageError{errors.New("-expect requires -head")}
		}
		return restoreSnapshot(ctx, cfg, sn, positional[0], input, setHead, expect)
	}
	return usageError{fmt.Errorf("unknown command %q", command)}
}

// pin holds a shared lease on name for the lifetime of command, so a
// committed-but-unpublished snapshot survives concurrent maintenance.
func pin(ctx context.Context, cfg *Config, name string, command []string) error {
	lease, err := acquireLease(cfg, name, unix.LOCK_SH)
	if err != nil {
		return err
	}
	defer lease.Close()
	cmd := sessionCommandContext(ctx, command[0], command[1:]...)
	cmd.Stdin, cmd.Stdout, cmd.Stderr = os.Stdin, os.Stdout, os.Stderr
	// A cancelled pin passes SIGTERM on, so a pinned `run` removes its active
	// snapshot itself instead of being SIGKILLed and leaving it to a sweep.
	cmd.Cancel = func() error { return cmd.Process.Signal(syscall.SIGTERM) }
	cmd.WaitDelay = cfg.cleanupTimeout()
	logger.Info("pinned", "snapshot", name)
	return cmd.Run()
}

func absolute(path string) bool {
	return filepath.IsAbs(path) && filepath.Clean(path) == path && path != "/"
}

// dial connects to the plugin and checks the socket exists first, so a
// stopped plugin is reported as such instead of as an RPC failure.
func dial(cfg *Config) (Snapshotter, func(), error) {
	info, err := os.Stat(cfg.Socket)
	if err != nil || info.Mode()&os.ModeSocket == 0 {
		return nil, nil, fmt.Errorf("plugin socket %s is missing or not a socket (is `serve` running?): %v", cfg.Socket, err)
	}
	// The socket only answers the readiness Stat. Snapshot calls open the store
	// here. The probe is bounded like the read-only plugin calls: a server that
	// accepts and never answers must not hang status, list or ps.
	probeCtx, cancel := context.WithTimeout(context.Background(), cfg.readonlyPluginTimeout())
	defer cancel()
	if err := probeSnapshotter(probeCtx, cfg.Socket); err != nil {
		if errors.Is(probeCtx.Err(), context.DeadlineExceeded) {
			return nil, nil, fmt.Errorf("plugin unresponsive: Stat timed out after %d s", int(cfg.readonlyPluginTimeout().Seconds()))
		}
		return nil, nil, fmt.Errorf("connect to plugin %s: %w", cfg.Socket, err)
	}
	sn, err := openStoreShared(cfg.Root)
	if err != nil {
		return nil, nil, fmt.Errorf("open snapshot store %s: %w", cfg.Root, err)
	}
	return backend{sn, cfg.Root}, func() { sn.Close() }, nil
}

// readOnly wraps the plugin client of a read-only command: Walk, Stat and
// Usage each run within readonly_plugin_timeout_seconds (a plugin that
// accepts and never answers must not hang the commands that must always
// answer) and, past it, fail naming the
// operation.
type readOnly struct {
	Snapshotter
	timeout time.Duration
}

func (r readOnly) bound(ctx context.Context, op string, call func(context.Context) error) error {
	ctx, cancel := context.WithTimeout(ctx, r.timeout)
	defer cancel()
	err := call(ctx)
	if err != nil && errors.Is(ctx.Err(), context.DeadlineExceeded) {
		return fmt.Errorf("plugin unresponsive: %s timed out after %d s", op, int(r.timeout.Seconds()))
	}
	return err
}

func (r readOnly) Walk(ctx context.Context, fn WalkFunc, filters ...string) error {
	return r.bound(ctx, "Walk", func(ctx context.Context) error { return r.Snapshotter.Walk(ctx, fn, filters...) })
}

func (r readOnly) Stat(ctx context.Context, key string) (info Info, err error) {
	err = r.bound(ctx, "Stat "+key, func(ctx context.Context) (e error) { info, e = r.Snapshotter.Stat(ctx, key); return })
	return
}

func (r readOnly) Usage(ctx context.Context, key string) (u Usage, err error) {
	err = r.bound(ctx, "Usage "+key, func(ctx context.Context) (e error) { u, e = r.Snapshotter.Usage(ctx, key); return })
	return
}

// backend wraps the upstream OverlayFS snapshotter. OverlayFS mounted in a
// user namespace leaves <id>/work/work with mode 000; upstream RemoveAll then
// fails with EACCES and leaves the directory behind without a record. The
// wrapper restores owner access before every Remove and Cleanup.
type backend struct {
	Snapshotter
	root string
}

func (b backend) repairWorkdirs() {
	dirs, _ := filepath.Glob(filepath.Join(b.root, "snapshots", "*", "work", "work"))
	for _, dir := range dirs {
		var st unix.Stat_t
		if unix.Lstat(dir, &st) == nil && st.Mode&0700 != 0700 && int(st.Uid) == os.Geteuid() {
			if err := unix.Chmod(dir, 0700); err != nil {
				logger.Warn("cannot restore owner access to overlay workdir", "path", dir, "error", err)
			}
		}
	}
}

// Remove restores owner access to the removed snapshot's own workdir only
// (an active snapshot's mounts name it; a build restores its own before
// Commit, see runBuild). Repairing every snapshot's workdir before
// each Remove made a sweep quadratic (measured: 1000 removals 13.5 s, 1.8 s
// without).
func (b backend) Remove(ctx context.Context, key string) error {
	if mounts, err := b.Snapshotter.Mounts(ctx, key); err == nil {
		restoreWorkdirs(mounts)
	}
	return b.Snapshotter.Remove(ctx, key)
}

// Walk treats a store that has never held a snapshot as empty; upstream
// reports its missing bucket as NotFound.
func (b backend) Walk(ctx context.Context, fn WalkFunc, filters ...string) error {
	if err := b.Snapshotter.Walk(ctx, fn, filters...); err != nil && !isNotFound(err) {
		return err
	}
	return nil
}

func (b backend) Cleanup(ctx context.Context) error {
	b.repairWorkdirs()
	if err := b.Snapshotter.(Cleaner).Cleanup(ctx); err != nil && !isNotFound(err) {
		return err
	}
	return nil
}

// checkMetadata refuses to open a backend whose metadata store is gone while
// snapshot directories remain. The upstream snapshotter would create an empty
// store whose ids start again at 1; measured: the first Prepare then collides
// with the existing directory 1 and its failure path deletes that directory,
// so one stray `rm` of metadata.db destroys published snapshots one by one.
func checkMetadata(root string) error {
	db := filepath.Join(root, "metadata.db")
	info, err := os.Stat(db)
	if err == nil && info.Size() > 0 {
		return nil
	}
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		return fmt.Errorf("serve: inspect %s: %w", db, err)
	}
	entries, err := os.ReadDir(filepath.Join(root, "snapshots"))
	if errors.Is(err, os.ErrNotExist) || (err == nil && len(entries) == 0) {
		return nil
	}
	if err != nil {
		return fmt.Errorf("serve: inspect %s/snapshots: %w", root, err)
	}
	return fmt.Errorf("serve: %s is missing or empty but %s/snapshots holds %d directories; refusing to start, because an empty metadata store reuses their ids and its failure paths delete them. Restore metadata.db, or move the snapshot directories away yourself", db, root, len(entries))
}

func serve(ctx context.Context, cfg *Config) error {
	lock, listener, err := pluginListen(cfg)
	if err != nil {
		return err
	}
	defer lock.Close()
	return serveOn(ctx, cfg, listener)
}

// pluginListen takes the plugin server's lock and listens on its socket.
func pluginListen(cfg *Config) (*os.File, *net.UnixListener, error) {
	socketDir := filepath.Dir(cfg.Socket)
	dir, err := os.Stat(socketDir)
	if err != nil {
		return nil, nil, fmt.Errorf("serve: inspect socket directory: %w", err)
	}
	if !dir.IsDir() || dir.Mode().Perm()&0077 != 0 || int(dir.Sys().(*syscall.Stat_t).Uid) != os.Geteuid() {
		return nil, nil, fmt.Errorf("serve: socket directory %s must be private (0700) and owned by uid %d", socketDir, os.Geteuid())
	}
	// One server per socket. Holding this lock proves a leftover socket file
	// is stale, so it can be replaced after a crash.
	lock, err := os.OpenFile(cfg.Socket+".lock", os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return nil, nil, fmt.Errorf("serve: open server lock: %w", err)
	}
	if err := unix.Flock(int(lock.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
		holders := lockHolders(lock)
		lock.Close()
		return nil, nil, fmt.Errorf("serve: another server holds %s (pids %s): %w", lock.Name(), holders, err)
	}
	if _, err := os.Lstat(cfg.Socket); err == nil {
		logger.Warn("replacing stale socket left by a dead server", "socket", cfg.Socket)
		if err := os.Remove(cfg.Socket); err != nil {
			lock.Close()
			return nil, nil, fmt.Errorf("serve: remove stale socket: %w", err)
		}
	}
	listener, err := net.ListenUnix("unix", &net.UnixAddr{Name: cfg.Socket, Net: "unix"})
	if err != nil {
		lock.Close()
		return nil, nil, fmt.Errorf("serve: listen on plugin socket: %w", err)
	}
	return lock, listener, nil
}

// storeHandles counts the metadata store handles serveOn has opened or is
// opening and not yet closed (see startAttempt: no second server starts
// while one is alive).
var storeHandles sync.WaitGroup

// serveOn serves the plugin on listener until ctx ends (graceful: running
// calls finish). The metadata store is opened before the first accept; a
// daemon that took the socket over waits there until its predecessor has
// closed the store (the boot lock, held shared until exit).
func serveOn(ctx context.Context, cfg *Config, listener *net.UnixListener) error {
	defer listener.Close()
	if err := checkMetadata(cfg.Root); err != nil {
		return err
	}
	// Opening waits for the metadata store's file lock, which a predecessor
	// daemon holds until it exits; a server stopped meanwhile (this daemon
	// handed over too) returns without opening it, so it never takes the
	// store from a successor and then waits for that successor.
	type opened struct {
		sn  backend
		err error
	}
	open := make(chan opened, 1)
	// storeHandles counts this server's store from the open until it is
	// closed, also when a stopped server leaves the open to finish alone.
	storeHandles.Add(1)
	go func() {
		// Exclusive until Cleanup has run; then shared until this process
		// exits, so a successor's open waits out the predecessor.
		boot, err := lockBoot(cfg.Root, unix.LOCK_EX)
		if err != nil {
			storeHandles.Done()
			open <- opened{err: fmt.Errorf("serve: lock snapshot store %s: %w", cfg.Root, err)}
			return
		}
		if d, _ := strconv.Atoi(testHookFile(cfg, "STORE_OPEN_DELAY_SECONDS")); d > 0 {
			// Test hook: a slow store open (a large store after an unclean reset).
			logger.Info("test hook: store open delayed", "seconds", d)
			time.Sleep(time.Duration(d) * time.Second)
		}
		upstream, err := openMeta(cfg.Root)
		if err != nil {
			boot.Close()
			storeHandles.Done()
			open <- opened{err: fmt.Errorf("serve: open snapshot store %s: %w", cfg.Root, err)}
			return
		}
		upstream.boot = boot
		sn := backend{upstream, cfg.Root}
		// Reclaim directories orphaned before this server started.
		if err := sn.Cleanup(context.WithoutCancel(ctx)); err != nil {
			logger.Warn("startup cleanup failed", "error", err)
		}
		if err := unix.Flock(int(boot.Fd()), unix.LOCK_SH); err != nil {
			sn.Close()
			storeHandles.Done()
			open <- opened{err: fmt.Errorf("serve: downgrade snapshot store lock: %w", err)}
			return
		}
		open <- opened{sn: sn}
	}()
	var sn backend
	select {
	case o := <-open:
		if o.err != nil {
			return o.err
		}
		sn = o.sn
	case <-ctx.Done():
		go func() {
			if o := <-open; o.err == nil {
				o.sn.Close()
				storeHandles.Done()
			}
		}()
		logger.Info("plugin server stopped before it opened the metadata store", "pid", os.Getpid())
		return nil
	}
	defer storeHandles.Done()
	defer sn.Close()
	if ctx.Err() != nil {
		return nil
	}
	// E on the state filesystem, and the store's background maintenance:
	// admissions only ask for a sweep (publication.go admit).
	fillReserve(cfg)
	// It ends with this server (a later start attempt starts its own).
	maintenanceCtx, stopMaintenance := context.WithCancel(ctx)
	defer stopMaintenance()
	startStoreMaintenance(maintenanceCtx, cfg, sn)
	if testHook("PLUGIN_SILENT") != "" {
		// Test hook: a plugin server that accepts and never answers.
		return acceptSilently(ctx, listener)
	}
	logger.Info("serving", "root", cfg.Root, "socket", cfg.Socket, "pid", os.Getpid())
	return serveReadiness(ctx, listener, sn)
}

// acceptSilently accepts connections and never answers them until ctx ends
// (the PLUGIN_SILENT test hook of serveOn).
func acceptSilently(ctx context.Context, listener *net.UnixListener) error {
	go func() { <-ctx.Done(); listener.Close() }()
	var held []net.Conn
	defer func() {
		for _, c := range held {
			c.Close()
		}
	}()
	for {
		conn, err := listener.Accept()
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			return err
		}
		held = append(held, conn)
	}
}

func execute(ctx context.Context, path string, mounts []Mount, isolate *isolation, args []string, leases ...*os.File) error {
	payload, err := json.Marshal(mounts)
	if err != nil {
		return err
	}
	hidden, err := json.Marshal(isolate)
	if err != nil {
		return err
	}
	executable, err := engineBin()
	if err != nil {
		return err
	}
	// The mount worker is the init of a new PID namespace (in a new user and
	// mount namespace, root mapped to this uid), started directly, not
	// through unshare(1): when it is killed (cancellation), the kernel kills
	// and reaps every process of the namespace before the worker itself is
	// reaped, so when Run returns no process of the build is left and its
	// mounts are gone. With unshare(1) in between, Run returned as soon as
	// unshare was killed, and the build's overlay could still be live while
	// the snapshot was removed ("failed to remove directory ...: directory
	// not empty").
	cmd := exec.CommandContext(ctx, executable, append([]string{"mount-worker", path, string(payload), string(hidden)}, args...)...)
	// Linux delivers Pdeathsig when the creating OS thread exits. Keep
	// that thread alive until the worker is reaped.
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	uid, gid := os.Getuid(), os.Getgid()
	cmd.SysProcAttr = &syscall.SysProcAttr{
		Cloneflags:                 syscall.CLONE_NEWUSER | syscall.CLONE_NEWNS | syscall.CLONE_NEWPID,
		UidMappings:                []syscall.SysProcIDMap{{ContainerID: 0, HostID: uid, Size: 1}},
		GidMappings:                []syscall.SysProcIDMap{{ContainerID: 0, HostID: gid, Size: 1}},
		GidMappingsEnableSetgroups: false,
		Pdeathsig:                  syscall.SIGKILL,
		Setsid:                     true, // the build's kill(0) cannot reach `run`
	}
	cmd.ExtraFiles = leases
	cmd.Stdin, cmd.Stdout, cmd.Stderr = os.Stdin, os.Stdout, os.Stderr
	return cmd.Run()
}

// restoreWorkdirs gives the owner access back to the work/work directory
// OverlayFS left with mode 000 in the workdirs named by mounts.
func restoreWorkdirs(mounts []Mount) {
	for _, m := range mounts {
		for _, option := range m.Options {
			workdir, ok := strings.CutPrefix(option, "workdir=")
			if !ok {
				continue
			}
			dir := filepath.Join(workdir, "work")
			var st unix.Stat_t
			if unix.Lstat(dir, &st) == nil && st.Mode&0700 != 0700 && int(st.Uid) == os.Geteuid() {
				if err := unix.Chmod(dir, 0700); err != nil {
					logger.Warn("cannot restore owner access to overlay workdir", "path", dir, "error", err)
				}
			}
		}
	}
}

func mounted(ctx context.Context, args []string) error {
	if len(args) < 4 || !absolute(args[0]) {
		return usageError{errors.New("invalid mount-worker arguments")}
	}
	path := args[0]
	// Nothing mounted here propagates back to the host.
	if err := unix.Mount("", "/", "", unix.MS_REC|unix.MS_PRIVATE, ""); err != nil {
		return fmt.Errorf("mount worker: make mounts private: %w", err)
	}
	resolved, err := filepath.EvalSymlinks(path)
	if err != nil {
		return err
	}
	if resolved != path {
		return fmt.Errorf("mount path %s cannot contain symlinks (resolves to %s)", path, resolved)
	}
	entries, err := os.ReadDir(path)
	if err != nil {
		return err
	}
	if len(entries) != 0 {
		return fmt.Errorf("mount path %s must be empty", path)
	}
	var mounts []Mount
	if err := json.Unmarshal([]byte(args[1]), &mounts); err != nil {
		return err
	}
	// The mount worker always runs in a user namespace, unlike the RPC server.
	for i := range mounts {
		if mounts[i].Type == "overlay" && !slices.Contains(mounts[i].Options, "userxattr") {
			mounts[i].Options = append(mounts[i].Options, "userxattr")
		}
	}
	var isolate *isolation
	if err := json.Unmarshal([]byte(args[2]), &isolate); err != nil {
		return err
	}
	// The fork's daemon (forkMountType) is started from here and must not
	// inherit the build's lease (fd 3): the worker alone holds it.
	closeOnExecAbove2()
	var deferred *forkFiles
	for _, m := range mounts {
		if m.Type == forkMountType {
			if isolate != nil && isolate.MinimalRoot {
				// Mounted after the pivot, from a namespace that never held
				// the host tree (forkmount.go startForkInRoot).
				if deferred != nil {
					return fmt.Errorf("mount worker: more than one verification folder for %s", path)
				}
				if deferred, err = openForkFiles(m); err != nil {
					return err
				}
				continue
			}
			if err := mountFork(m, path); err != nil {
				return err
			}
			continue
		}
		if err := mountAll([]Mount{m}, path); err != nil {
			return fmt.Errorf("mount snapshot at %s: %w", path, err)
		}
	}
	// After the snapshot is mounted (its layers live in the backend), so
	// the build command itself never sees the store.
	if deferred != nil {
		isolate.ForkDevice, isolate.ForkLayers, isolate.ForkBinary = true, deferred.layers, deferred.bin
	}
	if err := isolate.apply(); err != nil {
		return err
	}
	if deferred != nil {
		if err := deferred.mount(path); err != nil {
			return err
		}
	}
	// The build's lease (inherited as fd 3) stays held by this process, which
	// lives as long as any process of the build (it is their PID namespace's
	// init); the build command itself must not get the writable lease file.
	closeOnExecAbove2()
	if isolate != nil && !isolate.Network {
		// The build is forked from this thread, which holds the namespace.
		runtime.LockOSThread()
		if err := isolateNetwork(); err != nil {
			return err
		}
	}
	// The namespace ends before execute returns; manual unmounting here would race descendants.
	cmd := exec.CommandContext(ctx, args[3], args[4:]...)
	// The build command in a session (and process group) of its own: a
	// kill(0) by the project's code stays inside the build.
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	if isolate != nil {
		// A build gets a user namespace of its own (root mapped to root):
		// the mounts it inherits across that boundary are locked, so it
		// cannot unmount, move or remount the covers to see the store.
		cmd.SysProcAttr = &syscall.SysProcAttr{
			Cloneflags:  syscall.CLONE_NEWUSER | syscall.CLONE_NEWNS,
			UidMappings: []syscall.SysProcIDMap{{ContainerID: 0, HostID: 0, Size: 1}},
			GidMappings: []syscall.SysProcIDMap{{ContainerID: 0, HostID: 0, Size: 1}},
			Setsid:      true,
		}
	}
	cmd.Dir = path
	cmd.Stdin, cmd.Stdout, cmd.Stderr = os.Stdin, os.Stdout, os.Stderr
	if isolate == nil || !isolate.MinimalRoot {
		return cmd.Run()
	}
	// Checked before the build starts: without nsenter the worker could not
	// leave the old namespace (and a build already running would have to be
	// killed).
	if _, err := os.Stat(nsenterPath()); err != nil {
		return fmt.Errorf("mount worker: %s (util-linux) is required to run a project build: %w", nsenterPath(), err)
	}
	// The build command must not run before the worker has joined its mount
	// namespace: a command that ends at once (`true`) took its namespace
	// with it, and nsenter failed with "cannot open /proc/N/ns/mnt" (seen
	// under load). The child is this binary as `build-exec-gate`, which
	// waits for one byte on a pipe and only then execs the command; the
	// worker sends it from inside the build's namespace (mount-worker-wait).
	gateR, gateW, err := os.Pipe()
	if err != nil {
		return fmt.Errorf("mount worker: gate pipe: %w", err)
	}
	gated := exec.CommandContext(ctx, workerBinary, append([]string{"build-exec-gate", "--", args[3]}, args[4:]...)...)
	gated.SysProcAttr, gated.Dir, gated.ExtraFiles = cmd.SysProcAttr, cmd.Dir, []*os.File{gateR}
	gated.Stdin, gated.Stdout, gated.Stderr = cmd.Stdin, cmd.Stdout, cmd.Stderr
	if err := gated.Start(); err != nil {
		return err
	}
	gateR.Close()
	// The write end crosses the exec into nsenter and mount-worker-wait
	// (cleared close-on-exec only now: the child must not hold it).
	if _, err := unix.FcntlInt(gateW.Fd(), unix.F_SETFD, 0); err != nil {
		return fmt.Errorf("mount worker: gate pipe: %w", err)
	}
	return leaveOldNamespace(gated.Process.Pid, int(gateW.Fd()))
}

// buildExecGate is the build command's first moment: it waits for the mount
// worker to have joined the build's mount namespace (one byte on fd 3), then
// execs the command. Without that byte (the worker died first) it exits 1
// and the command never runs.
func buildExecGate(args []string) error {
	if len(args) < 2 || args[0] != "--" {
		return usageError{errors.New("build-exec-gate -- COMMAND [ARG...]")}
	}
	gate := os.NewFile(3, "gate")
	var b [1]byte
	if n, _ := gate.Read(b[:]); n != 1 {
		return errors.New("build-exec-gate: the mount worker ended before the build could start")
	}
	gate.Close()
	path, err := exec.LookPath(args[1])
	if err != nil {
		return err
	}
	return unix.Exec(path, args[1:], os.Environ())
}

// leaveOldNamespace makes the worker (the PID namespace's init) leave the
// mount namespace that still holds the host tree: pivot_root detached that
// tree, but mounts inherited into a less privileged user namespace are
// locked, and a detached tree with locked mounts stays alive until its
// namespace ends. While it lived, every host mount that existed when the
// build started (a worktree's FUSE mount) stayed alive with it: its daemon
// could not exit after an unmount until the build ended (measured on
// a 26k-file tree, worktree imports and removals waited for whole landings). The
// worker execs nsenter into the build's own mount namespace (a copy of the
// minimal root only), which then re-executes this binary (bound into the
// minimal root) as `mount-worker-wait`: no process remains in the old
// namespace and no process runs or holds a file of the host tree, so it
// goes at once. A Go process cannot setns(CLONE_NEWNS) itself (its threads
// share fs state); exec ends every other thread and closes every
// descriptor marked close-on-exec (all of them above stderr, set above).
func leaveOldNamespace(child, gate int) error {
	// Every descriptor the worker holds into the host tree (the lease: `run`
	// holds the same lock for the build's life; the worker dies with `run`
	// by its parent-death signal) is closed by the exec.
	argv := []string{"nsenter", fmt.Sprintf("--mount=/proc/%d/ns/mnt", child), "--",
		workerBinary, "mount-worker-wait", strconv.Itoa(child), strconv.Itoa(gate)}
	err := unix.Exec(nsenterPath(), argv, os.Environ())
	return fmt.Errorf("mount worker: exec nsenter into the build's mount namespace: %w", err)
}

// nsenterPath is util-linux nsenter on the host (reached through the
// minimal root's /usr).
func nsenterPath() string { return "/usr/bin/nsenter" }

// mountWorkerWait is the rest of the mount worker's life, in the build's
// mount namespace: the PID namespace's init, it reaps every process of the
// build, passes termination signals on to the build as the worker did
// (SIGKILL), and exits with the build command's status. When the build
// command ends, every other process of the build (a background child it
// left) is killed, as the end of the PID namespace's init did before: the
// build ends when its command ends.
func mountWorkerWait(args []string) error {
	if len(args) != 2 {
		return usageError{errors.New("mount-worker-wait CHILD GATE-FD")}
	}
	child, err := strconv.Atoi(args[0])
	if err != nil {
		return usageError{err}
	}
	gateFD, err := strconv.Atoi(args[1])
	if err != nil {
		return usageError{err}
	}
	signals := make(chan os.Signal, 4)
	signal.Notify(signals, syscall.SIGTERM, syscall.SIGINT, syscall.SIGHUP)
	go func() {
		for range signals {
			_ = unix.Kill(child, unix.SIGKILL)
		}
	}()
	if os.Getpid() != 1 {
		return fmt.Errorf("mount-worker-wait is pid %d, not the init of the build's PID namespace; refusing to run", os.Getpid())
	}
	// In the build's mount namespace now: the command may start.
	gate := os.NewFile(uintptr(gateFD), "gate")
	if _, err := gate.Write([]byte{1}); err != nil {
		_ = unix.Kill(child, unix.SIGKILL)
		return fmt.Errorf("mount-worker-wait: open the build's gate: %w", err)
	}
	gate.Close()
	status := -1
	for {
		var ws unix.WaitStatus
		pid, err := unix.Wait4(-1, &ws, 0, nil)
		if errors.Is(err, unix.EINTR) {
			continue
		}
		if err != nil {
			break // ECHILD: nothing left
		}
		if pid == child {
			switch {
			case ws.Exited():
				status = ws.ExitStatus()
			case ws.Signaled():
				status = 128 + int(ws.Signal())
			}
			// Pid 1 of the build's PID namespace: -1 reaches every other
			// process of it, and nothing outside.
			_ = unix.Kill(-1, unix.SIGKILL)
		}
	}
	if status < 0 {
		status = 1
	}
	os.Exit(status)
	return nil
}

// closeOnExecAbove2 marks every descriptor above stderr close-on-exec: the
// mount worker keeps the build's lease (fd 3) for itself, and neither the
// fork's daemon nor the build command inherits it (review_s6_lease_fd).
func closeOnExecAbove2() {
	if entries, err := os.ReadDir("/proc/self/fd"); err == nil {
		for _, entry := range entries {
			if fd, err := strconv.Atoi(entry.Name()); err == nil && fd > 2 {
				unix.CloseOnExec(fd)
			}
		}
	}
}

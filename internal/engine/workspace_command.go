package engine

// workspaceCommand is the command surface of the Go Workspace, run as
// `workspace CMD` (the installed name, W1 workspace-spec slice S2): the S1
// commands (`cache create`, `cache rm`, `ps`, `down`), S2's `git create`,
// S3's `up` and the hidden `run-container` (the unit's main process), and
// WORKSPACE-SPEC §4's `rm` and `logs`.

import (
	"context"
	"errors"
	"fmt"
	"os"
	"slices"
)

const workspaceUsage = `usage: workspace up -f FILE --name NAME [--bwrap BIN]
       workspace git create NAME DIRECTORY [--git-root DIR]
       workspace git ls
       workspace git rm NAME
       workspace overlay create NAME DIRECTORY [--git-root DIR]
       workspace overlay ls
       workspace overlay rm NAME
       workspace cache create NAME SOCKET
       workspace cache rm NAME
       workspace ps
       workspace down NAME
       workspace rm NAME [--discard]
       workspace logs NAME
`

// workspaceClientCommands: the commands this program answers over the control socket. ps, down, logs and up
// are absent on purpose: they are the container's own words in this program, and the service's forms of them
// still need a name (the collision the R3 split left open).
var workspaceClientCommands = []string{"folder", "status", "explain", "config", "list", "head"}

func workspaceCommand(ctx context.Context, args []string) error {
	// `workspace` and `workspace --help` print the usage; only the first is an
	// error, as every other command of this binary treats a bare invocation.
	if len(args) == 0 {
		fmt.Fprint(os.Stderr, workspaceUsage)
		return usageError{errors.New("no workspace command given")}
	}
	switch args[0] {
	case "-h", "--help", "help":
		fmt.Fprint(os.Stdout, workspaceUsage)
		return nil
	}
	if _, err := workspaceArg(args, 0); err != nil {
		fmt.Fprint(os.Stderr, workspaceUsage)
		return usageError{err}
	}
	if os.Getuid() == 0 || os.Getuid() != os.Geteuid() {
		return usageError{errors.New("workspace runs with the caller's own, ordinary credentials")}
	}
	// The client commands are sent to the daemon over its control socket: this
	// program is the one a user and an operator run as themselves (R3). The
	// container's own words above keep their meaning; the service's ps, down,
	// logs and the up that imports a source generation are not settled yet and
	// stay here only as the client forms their names do not collide with.
	if slices.Contains(workspaceClientCommands, args[0]) {
		setupLogging(nil, args[0])
		return client(ctx, args[0], args[1:])
	}
	switch args[0] {
	case "service-logs":
		// Ruling R1: the service's log over the control socket under its own word, so the container's `logs`
		// keeps its meaning. `logs` in this program is the container's.
		setupLogging(nil, "logs")
		return client(ctx, "logs", args[1:])
	case "sweep":
		// The plan is the operator's (over the socket); applying it is the service's own work.
		if flagBefore(args[1:], "apply") {
			return usageError{fmt.Errorf("sweep -apply is the service's: it runs on the daemon's own machine " +
				"(`workspaced sweep -config FILE -apply`); this program prints the plan")}
		}
		setupLogging(nil, "sweep")
		return client(ctx, "sweep", args[1:])
	case "agent":
		// The agent channel, not the control socket: its own name and its own socket (BUILD_SNAPSHOTTER_AGENT),
		// routed exactly as this program's other commands are (the launcher runs it inside the sandbox).
		setupLogging(nil, args[0])
		return agentClient(ctx, args[1:])
	case "git":
		return workspaceGitMain(ctx, args)
	case "overlay":
		return workspaceOverlayMain(ctx, args)
	case "up":
		// The container's up names the container; without a name the project's up goes to the daemon (with
		// --source it imports a source generation, which is the daemon's work, not this process's).
		if !flagBefore(args[1:], "name") {
			setupLogging(nil, "up")
			return client(ctx, "up", args[1:])
		}
		return workspaceUpArgs(ctx, args[1:])
	case "run-container":
		// The hidden command (the unit's ExecStart, never a user's): it runs
		// the container as the caller; see workspaceBridgeArgs.
		return workspaceBridgeArgs(ctx, args[1:])
	case "cache":
		sub, err := workspaceArg(args, 1)
		if err != nil {
			return usageError{err}
		}
		switch sub {
		case "create":
			name, err := workspaceArg(args, 2)
			if err != nil {
				return usageError{err}
			}
			sock, err := workspaceArg(args, 3)
			if err != nil {
				return usageError{err}
			}
			if err := workspaceNoMore(args, 4); err != nil {
				return usageError{err}
			}
			return workspaceCacheCreate(name, sock)
		case "rm":
			name, err := workspaceArg(args, 2)
			if err != nil {
				return usageError{err}
			}
			if err := workspaceNoMore(args, 3); err != nil {
				return usageError{err}
			}
			return workspaceCacheRm(name)
		}
		return usageError{fmt.Errorf("unknown cache command %q", sub)}
	case "ps":
		if err := workspaceNoMore(args, 1); err != nil {
			return usageError{err}
		}
		return workspacePs(ctx)
	case "down":
		name, err := workspaceArg(args, 1)
		if err != nil {
			return usageError{err}
		}
		if err := workspaceNoMore(args, 2); err != nil {
			return usageError{err}
		}
		return workspaceDown(ctx, name)
	case "rm":
		return workspaceRmArgs(ctx, args[1:])
	case "logs":
		return workspaceLogsArgs(ctx, args[1:])
	}
	return usageError{fmt.Errorf("unknown workspace command %q", args[0])}
}

func workspaceArg(args []string, i int) (string, error) {
	if len(args) <= i {
		return "", fmt.Errorf("missing argument %d (see the usage)", i+1)
	}
	return args[i], nil
}

func workspaceNoMore(args []string, i int) error {
	if len(args) > i {
		return fmt.Errorf("unexpected argument %q", args[i])
	}
	return nil
}

package engine

// workspaceCommand is the command surface of the Go Workspace, run as
// `workspace CMD` (the installed name, W1 workspace-spec slice S2): the S1
// commands (`cache create`, `cache rm`, `ps`, `down`), S2's `volume create`,
// S3's `up` and the hidden `run-container` (the unit's main process), and
// WORKSPACE-SPEC §4's `rm` and `logs`.

import (
	"context"
	"errors"
	"fmt"
	"os"
)

const workspaceUsage = `usage: workspace up -f FILE --name NAME [--bwrap BIN]
       workspace volume create NAME DIRECTORY [--volume-root DIR]
       workspace cache create NAME SOCKET
       workspace cache rm NAME
       workspace ps
       workspace down NAME
       workspace rm NAME [--discard]
       workspace logs NAME
`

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
	switch args[0] {
	case "volume":
		return workspaceVolumeMain(ctx, args)
	case "up":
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

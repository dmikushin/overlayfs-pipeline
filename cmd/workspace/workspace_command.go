package main

// workspaceCommand is this slice's command surface, run as `workspace CMD`
// (the installed name, W1 workspace-spec slice S2): `cache create`,
// `cache rm`, `ps` and `down`. The other commands of deploy/workspace.py stay
// with it until their slice.

import (
	"context"
	"errors"
	"fmt"
	"os"
)

const workspaceUsage = `usage: workspace cache create NAME SOCKET
       workspace cache rm NAME
       workspace ps
       workspace down NAME
`

func workspaceCommand(ctx context.Context, args []string) error {
	if _, err := workspaceArg(args, 0); err != nil {
		fmt.Fprint(os.Stderr, workspaceUsage)
		return usageError{err}
	}
	if os.Getuid() == 0 || os.Getuid() != os.Geteuid() {
		return usageError{errors.New("workspace runs with the caller's own, ordinary credentials")}
	}
	switch args[0] {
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

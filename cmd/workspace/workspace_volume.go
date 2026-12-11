package main

// The "volume" commands of deploy/workspace.py, slice S2 of the W1
// workspace-spec. The `workspace` entry point, the rest of the command
// surface, the records and the paths belong to W2 (workspace.go,
// workspace_command.go); this file adds only `volume create`, which the
// service already implements as an ordinary project: HEAD of the checkout is
// imported with `up --source`. The script's --client and --bwrap-python
// options are gone: the binary is installed under the name `workspace`, and
// it reaches the service through $BUILD_SNAPSHOTTER_CONTROL like every other
// client command.

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"strings"
)

// workspaceVolumeUsage is the usage of "volume create", one line per form.
const workspaceVolumeUsage = `usage: workspace volume create [--volume-root DIR] NAME DIRECTORY

A named base volume is a project of the service: volume create imports HEAD of
the Git checkout DIRECTORY with the service's up --source, so the service checks
the tree out into its source snapshot and no project code runs. The volume's
build path is <volume root>/NAME, with the root from --volume-root or
$WORKSPACE_VOLUME_ROOT (a directory under the service's project_paths).
`

// workspaceVolumeMain handles `workspace volume ...`; workspaceCommand hands it
// the full argument slice, and it too runs only as the caller.
func workspaceVolumeMain(ctx context.Context, args []string) error {
	if len(args) == 0 || args[0] != "volume" {
		return usageError{fmt.Errorf("unknown workspace command %q", args[0])}
	}
	args = args[1:]
	volumeRoot := os.Getenv("WORKSPACE_VOLUME_ROOT")
	// --volume-root stands among NAME and DIRECTORY (`create --volume-root DIR
	// v REPO`, the form of the document and the examples), in its =DIR form too.
	var rest []string
	for i := 0; i < len(args); i++ {
		switch {
		case args[i] == "--volume-root":
			if i+1 == len(args) {
				return workspaceUsageError("--volume-root takes a directory")
			}
			i++
			volumeRoot = args[i]
		case strings.HasPrefix(args[i], "--volume-root="):
			volumeRoot = strings.TrimPrefix(args[i], "--volume-root=")
		default:
			rest = append(rest, args[i])
		}
	}
	if len(rest) == 0 || rest[0] != "create" {
		return workspaceUsageError("volume takes create NAME DIRECTORY")
	}
	return workspaceVolumeCreate(ctx, volumeRoot, rest[1:])
}

// workspaceVolumeCreate is deploy/workspace.py:cmd_volume_create: it writes a
// one-project file in the runtime directory and runs `up -f FILE --source DIR`
// in DIRECTORY (clientUp, project.go), so HEAD of the checkout is published and
// checked out at <root>/NAME.
func workspaceVolumeCreate(ctx context.Context, volumeRoot string, args []string) error {
	if len(args) != 2 {
		return workspaceUsageError("volume create takes NAME DIRECTORY")
	}
	name, dir := args[0], args[1]
	if !workspaceName.MatchString(name) {
		return workspaceUsageError("volume name %q must match %s", name, projectNameRule)
	}
	if volumeRoot == "" {
		return workspaceUsageError("volume create needs the volume root (--volume-root or WORKSPACE_VOLUME_ROOT): a directory " +
			"under the service's project_paths where the volume's build path is made")
	}
	root := strings.TrimRight(volumeRoot, "/")
	src, err := filepath.Abs(dir)
	if err != nil {
		return workspaceUsageError("volume create: %s: %v", dir, err)
	}
	if info, err := os.Stat(src); err != nil || !info.IsDir() {
		return workspaceUsageError("volume create: %s is not a directory", src)
	}
	runtime, err := workspaceRuntime()
	file := filepath.Join(runtime, fmt.Sprintf("volume-%s-%d.yml", name, os.Getpid()))
	body := fmt.Sprintf("version: 1\nproject: %s\npath: %s/%s\n", name, root, name)
	if err := os.WriteFile(file, []byte(body), 0600); err != nil {
		return fmt.Errorf("volume create: write %s: %w", file, err)
	}
	defer os.Remove(file)
	// clientUp takes HEAD of the --source repository (project.go:clientUp), so
	// the working directory only has to be DIRECTORY, as for the script.
	wd, err := os.Getwd()
	if err != nil {
		return err
	}
	if err := os.Chdir(src); err != nil {
		return fmt.Errorf("volume create: %s: %w", src, err)
	}
	defer os.Chdir(wd)
	return clientUp(ctx, []string{"-f", file, "--source", src})
}

// workspaceRuntime is deploy/workspace.py:runtime_dir: the caller's runtime
// directory, which holds this run's temporary project file.
func workspaceRuntime() (string, error) {
	base := os.Getenv("XDG_RUNTIME_DIR")
	if base == "" {
		base = fmt.Sprintf("/run/user/%d", os.Getuid())
	}
	dir := filepath.Join(base, "overlayfs-workspace")
	if err := os.MkdirAll(dir, 0700); err != nil {
		return "", fmt.Errorf("workspace: create the runtime directory: %w", err)
	}
	return dir, nil
}

func workspaceUsageError(format string, a ...any) error {
	return usageError{fmt.Errorf("workspace: "+format, a...)}
}

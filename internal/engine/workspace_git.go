package engine

// The `git` commands of the `workspace` binary. `git create` is the
// service's own project import with a name in front: HEAD of the checkout is
// imported with `up --source`, so HEAD of DIRECTORY becomes the git's
// published commit. The binary is installed under the name `workspace` and
// reaches the service through $BUILD_SNAPSHOTTER_CONTROL like every other
// client command.

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
)

// workspaceGitUsage is the usage of "git create", one line per form.
const workspaceGitUsage = `usage: workspace git create [--git-root DIR] NAME DIRECTORY

A named base git is a project of the service: git create imports HEAD of
the Git checkout DIRECTORY with the service's up --source, so the service checks
the tree out into its source snapshot and no project code runs. The git's
build path is <git root>/NAME, with the root from --git-root or
$WORKSPACE_GIT_ROOT (a directory under the service's project_paths).
`

// workspaceGitMain handles `workspace git ...`; workspaceCommand hands it
// the full argument slice, and it too runs only as the caller.
func workspaceGitMain(ctx context.Context, args []string) error {
	if len(args) == 0 || args[0] != "git" {
		return usageError{fmt.Errorf("unknown workspace command %q", args[0])}
	}
	args = args[1:]
	gitRoot := os.Getenv("WORKSPACE_GIT_ROOT")
	// --git-root stands among NAME and DIRECTORY (`create --git-root DIR
	// v REPO`, the form of the document and the examples), in its =DIR form too.
	var rest []string
	for i := 0; i < len(args); i++ {
		switch {
		case args[i] == "--git-root":
			if i+1 == len(args) {
				return workspaceUsageError("--git-root takes a directory")
			}
			i++
			gitRoot = args[i]
		case strings.HasPrefix(args[i], "--git-root="):
			gitRoot = strings.TrimPrefix(args[i], "--git-root=")
		default:
			rest = append(rest, args[i])
		}
	}
	switch {
	case len(rest) == 1 && rest[0] == "ls":
		return workspaceGitLs(ctx)
	case len(rest) == 2 && rest[0] == "rm":
		return workspaceGitRm(ctx, rest[1])
	case len(rest) >= 1 && rest[0] == "create":
		return workspaceGitCreate(ctx, gitRoot, rest[1:])
	}
	return workspaceUsageError("git takes create NAME DIRECTORY, ls, or rm NAME")
}

// workspaceGitNames is the name of every base the service holds: the
// daemon's `project` command without -project prints them, one per line.
func workspaceGitNames(ctx context.Context) ([]string, error) {
	out, code, err := workspaceCall(ctx, []string{"project"})
	if err != nil {
		return nil, fmt.Errorf("workspace: listing the gits: %w", err)
	}
	if code != 0 {
		return nil, fmt.Errorf("workspace: listing the gits: `project` failed (exit %d): %s", code, strings.TrimSpace(out))
	}
	var names []string
	for _, line := range strings.Split(out, "\n") {
		if line = strings.TrimSpace(line); line != "" {
			names = append(names, line)
		}
	}
	sort.Strings(names)
	return names, nil
}

// workspaceGitLs prints every base and how many folders are attached to it:
// the caller's own folders, counted by the project each names. A folder of
// another caller is not visible here (folder ls lists the caller's), so the
// count is the caller's attachments, not the service's.
func workspaceGitLs(ctx context.Context) error {
	names, err := workspaceGitNames(ctx)
	if err != nil {
		return err
	}
	folders, err := workspaceFolders(ctx)
	if err != nil {
		return err
	}
	counts := map[string]int{}
	for _, f := range folders {
		counts[f.Project]++
	}
	fmt.Fprintf(os.Stdout, "NAME\tATTACHMENTS\n")
	for _, name := range names {
		fmt.Fprintf(os.Stdout, "%s\t%d\n", name, counts[name])
	}
	return nil
}

// workspaceGitRm removes the base NAME: `down -project NAME -purge` on the
// daemon, which releases its snapshots and deletes its canonical repository.
// A folder record of any generation of the base keeps it: those folders hold
// the containers' writable layers, so they are named, with the containers of
// this caller that attach them, before anything is removed. Folders of other
// callers are not visible here; the daemon refuses those itself (projectFolders).
func workspaceGitRm(ctx context.Context, name string) error {
	if !projectName.MatchString(name) {
		return workspaceUsageError("git rm: name %q must match %s", name, projectNameRule)
	}
	names, err := workspaceGitNames(ctx)
	if err != nil {
		return err
	}
	known := false
	for _, n := range names {
		if n == name {
			known = true
		}
	}
	if !known {
		return fmt.Errorf("workspace: git %s does not exist", name)
	}
	folders, err := workspaceFolders(ctx)
	if err != nil {
		return err
	}
	var refs []string
	for id, f := range folders {
		if f.Project != name {
			continue
		}
		if containers := workspaceContainersWithFolder(id); len(containers) > 0 {
			refs = append(refs, fmt.Sprintf("folder %s (container %s)", id, strings.Join(containers, ", ")))
		} else {
			refs = append(refs, "folder "+id)
		}
	}
	sort.Strings(refs)
	if len(refs) > 0 {
		return fmt.Errorf("workspace: git %s is still referenced: %s; remove those containers first (workspace rm NAME [--discard])",
			name, strings.Join(refs, "; "))
	}
	out, code, err := workspaceCall(ctx, []string{"down", "-project", name, "-purge"})
	if err != nil {
		return fmt.Errorf("workspace: removing git %s: %w", name, err)
	}
	if code != 0 {
		return fmt.Errorf("workspace: removing git %s: `down -project %s -purge` failed (exit %d): %s",
			name, name, code, strings.TrimSpace(out))
	}
	fmt.Fprintf(os.Stdout, "git %s removed: %s\n", name, strings.TrimSpace(out))
	return nil
}

// workspaceContainersWithFolder is the caller's containers whose record
// attaches FOLDER, by name.
func workspaceContainersWithFolder(folder string) []string {
	dir, err := workspaceStateDir()
	if err != nil {
		return nil
	}
	entries, err := os.ReadDir(dir)
	if err != nil {
		return nil
	}
	var names []string
	for _, e := range entries {
		if !strings.HasSuffix(e.Name(), ".json") {
			continue
		}
		rec, err := loadWorkspaceRecord(strings.TrimSuffix(e.Name(), ".json"))
		if err != nil || rec == nil {
			continue
		}
		for _, a := range rec.Attachments {
			if a.Folder == folder {
				names = append(names, rec.Name)
			}
		}
	}
	sort.Strings(names)
	return names
}

// workspaceGitCreate writes a one-project file in the runtime directory and
// runs `up -f FILE --source DIR` in DIRECTORY (clientUp, project.go), so HEAD
// of the checkout is published and checked out at <root>/NAME.
func workspaceGitCreate(ctx context.Context, gitRoot string, args []string) error {
	if len(args) != 2 {
		return workspaceUsageError("git create takes NAME DIRECTORY")
	}
	name, dir := args[0], args[1]
	if !workspaceName.MatchString(name) {
		return workspaceUsageError("git name %q must match %s", name, projectNameRule)
	}
	if gitRoot == "" {
		return workspaceUsageError("git create needs the git root (--git-root or WORKSPACE_GIT_ROOT): a directory " +
			"under the service's project_paths where the git's build path is made")
	}
	root := strings.TrimRight(gitRoot, "/")
	src, err := filepath.Abs(dir)
	if err != nil {
		return workspaceUsageError("git create: %s: %v", dir, err)
	}
	if info, err := os.Stat(src); err != nil || !info.IsDir() {
		return workspaceUsageError("git create: %s is not a directory", src)
	}
	runtime, err := workspaceRuntimeDir()
	file := filepath.Join(runtime, fmt.Sprintf("git-%s-%d.yml", name, os.Getpid()))
	body := fmt.Sprintf("version: 1\nproject: %s\npath: %s/%s\n", name, root, name)
	if err := os.WriteFile(file, []byte(body), 0600); err != nil {
		return fmt.Errorf("git create: write %s: %w", file, err)
	}
	defer os.Remove(file)
	// clientUp takes HEAD of the --source repository (project.go:clientUp).
	// It is handed DIRECTORY with --dir; the process's working directory is
	// not changed (ruling R5): this is a library call inside `workspace`, and
	// a cwd it changed is one every later path of the caller would resolve
	// in the wrong tree.
	return clientUp(ctx, []string{"-f", file, "--source", src, "--dir", src})
}

func workspaceUsageError(format string, a ...any) error {
	return usageError{fmt.Errorf("workspace: "+format, a...)}
}

package engine

// `workspace rm NAME [--discard]` (WORKSPACE-SPEC §4): remove a stopped
// container - its record and its folders - and never the git bases it was
// attached to. A folder's upper is the user's work in that container, so a
// folder that its last shadow (git) or its upper (overlay) does not prove clean
// is refused unless the caller passes --discard: the service's own rule for reaping an idle folder
// (folderReap, folder_shadow.go) is the same test, clean index and working
// tree and no git or ignored work, and this command names the folder and the
// reason it refuses instead of deleting it.

import (
	"context"
	"errors"
	"fmt"
	"os"
	"strings"
)

// workspaceRmArgs parses `rm NAME [--discard]`; the flag may stand anywhere.
func workspaceRmArgs(ctx context.Context, args []string) error {
	var discard bool
	var names []string
	for _, a := range args {
		switch a {
		case "--discard", "-discard":
			discard = true
		default:
			if strings.HasPrefix(a, "-") {
				return usageError{fmt.Errorf("unknown flag %q", a)}
			}
			names = append(names, a)
		}
	}
	if len(names) != 1 {
		return usageError{errors.New("workspace rm takes one container name and [--discard]")}
	}
	return workspaceRm(ctx, names[0], discard)
}

// workspaceRm removes a stopped container NAME: its record, its attachment
// records and its folders' leases; the folders go with it, the git bases stay.
func workspaceRm(ctx context.Context, name string, discard bool) error {
	if !workspaceName.MatchString(name) {
		return usageError{fmt.Errorf("container name %q must match %s", name, workspaceName)}
	}
	lock, err := lockWorkspace(name)
	if err != nil {
		return err
	}
	defer lock.Close()
	rec, err := loadWorkspaceRecord(name)
	if err != nil {
		return err
	}
	if rec == nil {
		return fmt.Errorf("workspace: container %s does not exist", name)
	}
	if rec.UID != os.Getuid() {
		return fmt.Errorf("workspace: container %s belongs to uid %d, not to the caller (uid %d)", name, rec.UID, os.Getuid())
	}
	st, err := workspaceUnitShow(ctx, rec.Unit)
	if err != nil {
		return err
	}
	if workspaceUnitActive(st["ActiveState"]) {
		return fmt.Errorf("workspace: container %s is running (unit %s, %s): stop it with `workspace down %s` before rm",
			name, rec.Unit, st["ActiveState"], name)
	}
	folders, err := workspaceFolders(ctx)
	if err != nil {
		return err
	}
	for _, a := range rec.Attachments {
		if f := folders[a.Folder]; f != nil && f.Lease != nil && f.Lease.Live {
			return fmt.Errorf("workspace: container %s: folder %s is leased by pid %d: stop that process before rm",
				name, a.Folder, f.Lease.PID)
		}
	}
	if !discard {
		var refused []string
		for _, a := range rec.Attachments {
			if why := workspaceFolderRetained(folders[a.Folder]); why != "" {
				refused = append(refused, fmt.Sprintf("folder %s: %s", a.Folder, why))
			}
		}
		if len(refused) > 0 {
			return fmt.Errorf("workspace: container %s: retained changes would be deleted by removing it: %s; pass --discard to delete them",
				name, strings.Join(refused, "; "))
		}
	}
	// A unit that failed stays failed and would keep the name occupied.
	_, _, _ = systemdVerb(ctx, "reset-failed", rec.Unit)
	var released, gits []string
	for _, a := range rec.Attachments {
		gits = append(gits, a.Git)
		if folders[a.Folder] == nil {
			continue // the folder is gone already: nothing of it to release
		}
		if err := workspaceReleaseFolder(ctx, a.Folder); err != nil {
			return fmt.Errorf("workspace: container %s: %w", name, err)
		}
		released = append(released, a.Folder)
	}
	path, err := workspaceRecordPath(name)
	if err != nil {
		return err
	}
	if err := os.Remove(path); err != nil && !errors.Is(err, os.ErrNotExist) {
		return fmt.Errorf("workspace: container %s: removing %s: %w", name, path, err)
	}
	fmt.Fprintf(os.Stdout, "container %s removed (unit %s); gits kept: %s; folders deleted: %s\n",
		name, rec.Unit, dashes(gits), dashes(released))
	return nil
}

// workspaceFolderRetained names what releasing the folder would delete: of an
// overlay folder what the service found in its upper, of a git folder from
// its last shadow, or "" when that proves it clean. A folder with no
// shadow, or one whose shadow is stale beyond what the view reports, cannot be
// proven clean, so it counts as retained work.
func workspaceFolderRetained(f *workspaceFolderView) string {
	if f == nil {
		return ""
	}
	if c := f.Changes; c != nil {
		switch {
		case c.Error != "":
			return "what it holds cannot be read: " + c.Error
		case !c.Clean:
			return "changes in its upper: " + strings.Join(c.Paths, ", ")
		}
		return ""
	}
	s := f.Shadow
	if s == nil {
		return "no shadow records its state, so it cannot be proven clean"
	}
	var why []string
	if !s.Clean {
		why = append(why, "uncommitted changes since the shadow (index or working tree differ from HEAD, untracked files included)")
	}
	if len(s.GitWork) > 0 {
		why = append(why, "git state that is work: "+strings.Join(firstN(s.GitWork, 5), "; "))
	}
	if len(s.IgnoredWork) > 0 {
		why = append(why, "ignored files that count as work: "+strings.Join(firstN(s.IgnoredWork, 5), ", "))
	}
	return strings.Join(why, "; ")
}

// workspaceReleaseFolder releases FOLDER: the service removes its mount, its
// upper and its folder record, keeping the git base it was cut from. `folder
// release` prints one plain line, not JSON, so the exit status is the answer.
func workspaceReleaseFolder(ctx context.Context, folder string) error {
	out, code, err := workspaceCall(ctx, []string{"folder", "-op", "release", "-id", folder})
	if err != nil {
		return fmt.Errorf("folder release %s: %w", folder, err)
	}
	if code != 0 {
		return fmt.Errorf("folder release %s failed (exit %d): %s", folder, code, strings.TrimSpace(out))
	}
	return nil
}

// dashes renders a list for a printed line, or "-" when it is empty.
func dashes(items []string) string {
	if len(items) == 0 {
		return "-"
	}
	return strings.Join(items, " ")
}

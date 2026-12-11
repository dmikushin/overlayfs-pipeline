package engine

// The `overlay` commands of the `workspace` binary (design OVERLAY-DESIGN §4,
// slice O5). `overlay create NAME DIRECTORY` makes DIRECTORY a base of the
// overlay kind: the client tars the directory itself (a quiescent tree it
// names, never a live upper), declares the tar's length and sha256 and sends it
// on descriptor 4 with `up -kind overlay`, the request overlay_base.go serves.
// `overlay ls` and `overlay rm` are the same words as the git kind's over the
// same records: a base's kind is in its record, and rm refuses while any of the
// caller's folders references the base.

import (
	"archive/tar"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"

	"golang.org/x/sys/unix"
)

// workspaceOverlayMain handles `workspace overlay ...`; workspaceCommand
// hands it the full argument slice, and it too runs only as the caller.
func workspaceOverlayMain(ctx context.Context, args []string) error {
	if len(args) == 0 || args[0] != "overlay" {
		return usageError{fmt.Errorf("unknown workspace command %q", args[0])}
	}
	rest := args[1:]
	switch {
	case len(rest) == 1 && rest[0] == "ls":
		return workspaceOverlayLs(ctx)
	case len(rest) == 2 && rest[0] == "rm":
		return workspaceOverlayRm(ctx, rest[1])
	case len(rest) >= 1 && rest[0] == "create":
		return workspaceOverlayCreate(ctx, rest[1:])
	}
	return workspaceUsageError("overlay takes create NAME DIRECTORY, ls, or rm NAME")
}

// workspaceOverlayCreate tars DIRECTORY and sends it as the overlay base NAME.
// The build path is <git root>/NAME, as a git's is: the two kinds share the
// root flag and the project file's `path`.
func workspaceOverlayCreate(ctx context.Context, args []string) error {
	var rest []string
	gitRoot := os.Getenv("WORKSPACE_GIT_ROOT")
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
	if len(rest) != 2 {
		return workspaceUsageError("overlay create takes NAME DIRECTORY")
	}
	name, dir := rest[0], rest[1]
	if !workspaceName.MatchString(name) {
		return workspaceUsageError("overlay name %q must match %s", name, projectNameRule)
	}
	if gitRoot == "" {
		return workspaceUsageError("overlay create needs the git root (--git-root or WORKSPACE_GIT_ROOT): the " +
			"directory under the service's project_paths where the base's build path is made")
	}
	src, err := filepath.Abs(dir)
	if err != nil {
		return workspaceUsageError("overlay create: %s: %v", dir, err)
	}
	if info, err := os.Stat(src); err != nil || !info.IsDir() {
		return workspaceUsageError("overlay create: %s is not a directory", src)
	}
	runtime, err := workspaceRuntimeDir()
	if err != nil {
		return err
	}
	file := filepath.Join(runtime, fmt.Sprintf("overlay-%s-%d.yml", name, os.Getpid()))
	body := fmt.Sprintf("version: 1\nproject: %s\npath: %s/%s\n", name, strings.TrimRight(gitRoot, "/"), name)
	if err := os.WriteFile(file, []byte(body), 0600); err != nil {
		return fmt.Errorf("overlay create: write %s: %w", file, err)
	}
	defer os.Remove(file)
	tarFile, length, sum, err := workspaceOverlayTar(src)
	if err != nil {
		return err
	}
	defer tarFile.Close()
	return clientOverlayUp(ctx, file, tarFile, length, sum)
}

// workspaceOverlayTar writes a tar of DIR to an unnamed file and returns it at
// offset 0 with its byte count and its sha256. The members are regular files,
// directories and symbolic links at relative paths - exactly what the service
// accepts (validateOverlayTar); a socket or a device is refused here, naming it,
// before anything is sent.
func workspaceOverlayTar(dir string) (*os.File, int64, string, error) {
	f, err := unnamedWorkspaceFile()
	if err != nil {
		return nil, 0, "", err
	}
	h := sha256.New()
	tw := tar.NewWriter(io.MultiWriter(f, h))
	walkErr := filepath.WalkDir(dir, func(full string, d fs.DirEntry, err error) error {
		if err != nil || full == dir {
			return err
		}
		rel, err := filepath.Rel(dir, full)
		if err != nil {
			return err
		}
		rel = filepath.ToSlash(rel)
		info, err := d.Info()
		if err != nil {
			return err
		}
		mode := info.Mode()
		hdr := &tar.Header{Name: rel, ModTime: info.ModTime(), Format: tar.FormatPAX}
		switch {
		case mode.IsRegular():
			hdr.Typeflag, hdr.Mode, hdr.Size = tar.TypeReg, int64(mode.Perm()), info.Size()
		case mode.IsDir():
			hdr.Typeflag, hdr.Mode, hdr.Name = tar.TypeDir, int64(mode.Perm()), rel+"/"
		case mode&fs.ModeSymlink != 0:
			target, err := os.Readlink(full)
			if err != nil {
				return err
			}
			hdr.Typeflag, hdr.Mode, hdr.Linkname = tar.TypeSymlink, 0777, target
		default:
			return fmt.Errorf("overlay create: %s is a %s; an overlay base takes regular files, directories and symbolic links", rel, mode.Type())
		}
		if err := tw.WriteHeader(hdr); err != nil {
			return err
		}
		if hdr.Typeflag != tar.TypeReg {
			return nil
		}
		src, err := os.Open(full)
		if err != nil {
			return err
		}
		_, err = io.Copy(tw, src)
		src.Close()
		return err
	})
	if err := errors.Join(walkErr, tw.Close()); err != nil {
		f.Close()
		return nil, 0, "", err
	}
	if err := f.Sync(); err != nil {
		f.Close()
		return nil, 0, "", err
	}
	length, err := f.Seek(0, io.SeekEnd)
	if err != nil {
		f.Close()
		return nil, 0, "", err
	}
	if _, err := f.Seek(0, io.SeekStart); err != nil {
		f.Close()
		return nil, 0, "", err
	}
	return f, length, hex.EncodeToString(h.Sum(nil)), nil
}

// unnamedWorkspaceFile opens an unnamed file in the client's TMPDIR: a kill at
// any point leaves no name behind (O_TMPFILE, as prepared() spools client
// streams).
func unnamedWorkspaceFile() (*os.File, error) {
	dir := os.TempDir()
	fd, err := unix.Open(dir, unix.O_TMPFILE|unix.O_RDWR|unix.O_CLOEXEC, 0600)
	if err != nil {
		return nil, fmt.Errorf("client: open an unnamed file in %s (TMPDIR, O_TMPFILE): %w", dir, err)
	}
	return os.NewFile(uintptr(fd), filepath.Join(dir, "workspace-overlay-tar (unnamed)")), nil
}

// clientOverlayUp sends the project file as the request's stdin and the tar on
// descriptor 4, exactly as `up -kind overlay` reads them. call writes to files,
// not pipes: the reply goes to a temporary file that is read back here.
func clientOverlayUp(ctx context.Context, file string, tarFile *os.File, length int64, sum string) error {
	body, err := os.Open(file)
	if err != nil {
		return fmt.Errorf("client: read %s: %w", file, err)
	}
	defer body.Close()
	out, err := os.CreateTemp("", "workspace-overlay-reply-")
	if err != nil {
		return err
	}
	defer os.Remove(out.Name())
	defer out.Close()
	// The descriptors a request carries are counted from the first extra one: the
	// control protocol gives the daemon stdin (fd 3), stdout and stderr, then the
	// extras; -tar-fd one names the second extra (the tar on descriptor 4), -file-fd 3
	// the first (the project file, the request's stdin), as clientUp sends them.
	code, err := call(ctx, []string{"up", "-kind", overlayKindName, "-file-fd", "3", "-tar-fd", "4",
		"-tar-bytes", fmt.Sprint(length), "-tar-sha256", sum}, body, out, os.Stderr, body, tarFile)
	if err != nil {
		return fmt.Errorf("workspace: overlay create: %w", err)
	}
	if _, err := out.Seek(0, io.SeekStart); err == nil {
		if data, rerr := io.ReadAll(out); rerr == nil {
			fmt.Fprint(os.Stdout, string(data))
		}
	}
	if code != 0 {
		return fmt.Errorf("workspace: overlay create failed (exit %d)", code)
	}
	return nil
}

// workspaceOverlayNames is every overlay base the service holds, in name order,
// read the way `git ls` reads its bases: `project` lists every name, `project
// -project NAME` says which are of this kind.
func workspaceOverlayNames(ctx context.Context) ([]string, error) {
	out, code, err := workspaceCall(ctx, []string{"project"})
	if err != nil || code != 0 {
		return nil, fmt.Errorf("workspace: listing the overlays: %v", err)
	}
	var names []string
	for _, line := range strings.Split(out, "\n") {
		if line = strings.TrimSpace(line); line != "" {
			names = append(names, line)
		}
	}
	var overlays []string
	for _, name := range names {
		// The record's kind, which `project -project NAME` prints (kind=).
		rec, code, cerr := workspaceCall(ctx, []string{"project", "-project", name})
		if cerr != nil || code != 0 {
			continue
		}
		for _, l := range strings.Split(rec, "\n") {
			if strings.TrimSpace(l) == "kind="+overlayKindName {
				overlays = append(overlays, name)
				break
			}
		}
	}
	sort.Strings(overlays)
	return overlays, nil
}

// workspaceOverlayLs prints every overlay base and how many of the caller's
// folders are attached to it, as `git ls` does for gits.
func workspaceOverlayLs(ctx context.Context) error {
	names, err := workspaceOverlayNames(ctx)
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

// workspaceOverlayRm removes the overlay base NAME: `down -project NAME
// -purge`, which releases its snapshots and deletes its versions' tars. A
// folder record of the caller referencing the base keeps it, with the
// containers that attach the folder named (as `git rm`, workspace_git.go).
func workspaceOverlayRm(ctx context.Context, name string) error {
	if !projectName.MatchString(name) {
		return workspaceUsageError("overlay rm: name %q must match %s", name, projectNameRule)
	}
	names, err := workspaceOverlayNames(ctx)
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
		return fmt.Errorf("workspace: overlay %s does not exist", name)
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
		return fmt.Errorf("workspace: overlay %s is still referenced: %s; remove those containers first (workspace rm NAME [--discard])",
			name, strings.Join(refs, "; "))
	}
	out, code, err := workspaceCall(ctx, []string{"down", "-project", name, "-purge"})
	if err != nil {
		return fmt.Errorf("workspace: removing overlay %s: %w", name, err)
	}
	if code != 0 {
		return fmt.Errorf("workspace: removing overlay %s: `down -project %s -purge` failed (exit %d): %s",
			name, name, code, strings.TrimSpace(out))
	}
	fmt.Fprintf(os.Stdout, "overlay %s removed: %s\n", name, strings.TrimSpace(out))
	return nil
}

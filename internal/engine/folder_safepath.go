package engine

// Service-side file operations on a folder's tree that never follow a link
// the client placed (design/one-folder.md, ruling F1). Each takes a ROOT the
// engine trusts (a folder's upper, its repository, its trash) and a
// slash-separated REL below it. Every component of REL is opened relative to
// its parent's descriptor with O_NOFOLLOW, and the final component is acted
// on through that descriptor, so a symlink anywhere on the path is never
// traversed: the operation returns a *refusedPathError naming the path, and
// has changed nothing at or below it (the port of the deleted folder_safepath.py).

import (
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"time"

	"golang.org/x/sys/unix"
)

type refusedPathError struct{ Path, Why string }

func (e *refusedPathError) Error() string {
	return fmt.Sprintf("refused %s: %s; a service-side operation never follows a link the client placed (ruling F1)", e.Path, e.Why)
}

func splitRel(rel string) ([]string, error) {
	var parts []string
	for _, c := range strings.Split(rel, "/") {
		switch c {
		case "", ".":
		case "..":
			return nil, fmt.Errorf("folder path %q: '..' is not allowed", rel)
		default:
			parts = append(parts, c)
		}
	}
	return parts, nil
}

// refuseAt classifies a failed O_NOFOLLOW open of NAME in DIRFD.
func refuseAt(dirfd int, name, root string, done []string, err error) error {
	if !errors.Is(err, unix.ELOOP) && !errors.Is(err, unix.ENOTDIR) {
		return err
	}
	why := "not a directory"
	var st unix.Stat_t
	if unix.Fstatat(dirfd, name, &st, unix.AT_SYMLINK_NOFOLLOW) == nil && st.Mode&unix.S_IFMT == unix.S_IFLNK {
		why = "a symlink"
	}
	return &refusedPathError{Path: filepath.Join(append([]string{root}, done...)...), Why: why}
}

// openDirNoFollow returns a descriptor of ROOT/REL. MKDIR != 0 creates a
// missing component with that mode; MKDIR == 0 returns os.ErrNotExist for it.
func openDirNoFollow(root, rel string, mkdir uint32) (int, error) {
	parts, err := splitRel(rel)
	if err != nil {
		return -1, err
	}
	fd, err := unix.Open(root, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
	if err != nil {
		return -1, &os.PathError{Op: "open", Path: root, Err: err}
	}
	for i, c := range parts {
		nfd, err := unix.Openat(fd, c, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
		if errors.Is(err, unix.ENOENT) && mkdir != 0 {
			if err = unix.Mkdirat(fd, c, mkdir); err == nil || errors.Is(err, unix.EEXIST) {
				nfd, err = unix.Openat(fd, c, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
			}
		}
		if err != nil {
			if errors.Is(err, unix.ENOENT) {
				err = &os.PathError{Op: "open", Path: filepath.Join(append([]string{root}, parts[:i+1]...)...), Err: os.ErrNotExist}
			} else {
				err = refuseAt(fd, c, root, parts[:i+1], err)
			}
			unix.Close(fd)
			return -1, err
		}
		unix.Close(fd)
		fd = nfd
	}
	return fd, nil
}

// openParentNoFollow: openDirNoFollow of REL's directory, and REL's last name.
func openParentNoFollow(root, rel string, mkdir uint32) (int, string, error) {
	parts, err := splitRel(rel)
	if err != nil {
		return -1, "", err
	}
	if len(parts) == 0 {
		return -1, "", fmt.Errorf("folder path %q: empty", rel)
	}
	fd, err := openDirNoFollow(root, strings.Join(parts[:len(parts)-1], "/"), mkdir)
	return fd, parts[len(parts)-1], err
}

// lstatNoFollow: lstat of ROOT/REL; os.ErrNotExist when it (or a directory
// on the way) is absent.
func lstatNoFollow(root, rel string) (unix.Stat_t, error) {
	var st unix.Stat_t
	fd, name, err := openParentNoFollow(root, rel, 0)
	if err != nil {
		return st, err
	}
	defer unix.Close(fd)
	if err := unix.Fstatat(fd, name, &st, unix.AT_SYMLINK_NOFOLLOW); err != nil {
		if errors.Is(err, unix.ENOENT) {
			return st, os.ErrNotExist
		}
		return st, err
	}
	return st, nil
}

// readFileNoFollow reads the regular file ROOT/REL.
func readFileNoFollow(root, rel string) ([]byte, error) {
	fd, name, err := openParentNoFollow(root, rel, 0)
	if err != nil {
		return nil, err
	}
	defer unix.Close(fd)
	ffd, err := unix.Openat(fd, name, unix.O_RDONLY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
	if err != nil {
		parts, _ := splitRel(rel)
		return nil, refuseAt(fd, name, root, parts, err)
	}
	f := os.NewFile(uintptr(ffd), filepath.Join(root, rel))
	defer f.Close()
	return io.ReadAll(f)
}

// readlinkNoFollow reads the symlink ROOT/REL itself.
func readlinkNoFollow(root, rel string) (string, error) {
	fd, name, err := openParentNoFollow(root, rel, 0)
	if err != nil {
		return "", err
	}
	defer unix.Close(fd)
	buf := make([]byte, unix.PathMax)
	n, err := unix.Readlinkat(fd, name, buf)
	if err != nil {
		return "", &os.PathError{Op: "readlink", Path: filepath.Join(root, rel), Err: err}
	}
	return string(buf[:n]), nil
}

// writeFileNoFollow writes ROOT/REL whole or not at all: DATA goes into the
// temporary sibling TMP (created anew; a symlink there is refused), is
// synced, gets PERM and MTIME (unless zero), and is renamed over REL; a
// symlink at REL is refused. MKDIR as openDirNoFollow.
func writeFileNoFollow(root, rel, tmp string, data []byte, perm uint32, mtime time.Time, mkdir uint32) error {
	fd, name, err := openParentNoFollow(root, rel, mkdir)
	if err != nil {
		return err
	}
	defer unix.Close(fd)
	parts, _ := splitRel(rel)
	var st unix.Stat_t
	if unix.Fstatat(fd, name, &st, unix.AT_SYMLINK_NOFOLLOW) == nil && st.Mode&unix.S_IFMT == unix.S_IFLNK {
		return &refusedPathError{Path: filepath.Join(root, filepath.Join(parts...)), Why: "a symlink"}
	}
	tparts := append(append([]string{}, parts[:len(parts)-1]...), tmp)
	if err := unix.Fstatat(fd, tmp, &st, unix.AT_SYMLINK_NOFOLLOW); err == nil {
		if st.Mode&unix.S_IFMT == unix.S_IFLNK {
			return &refusedPathError{Path: filepath.Join(root, filepath.Join(tparts...)), Why: "a symlink"}
		}
		if err := unix.Unlinkat(fd, tmp, 0); err != nil {
			return err
		}
	}
	tfd, err := unix.Openat(fd, tmp, unix.O_WRONLY|unix.O_CREAT|unix.O_EXCL|unix.O_NOFOLLOW|unix.O_CLOEXEC, perm)
	if err != nil {
		return refuseAt(fd, tmp, root, tparts, err)
	}
	f := os.NewFile(uintptr(tfd), filepath.Join(root, filepath.Join(tparts...)))
	_, werr := f.Write(data)
	if werr == nil {
		werr = f.Chmod(os.FileMode(perm))
	}
	if werr == nil && !mtime.IsZero() {
		ts := []unix.Timespec{unix.NsecToTimespec(mtime.UnixNano()), unix.NsecToTimespec(mtime.UnixNano())}
		werr = unix.UtimesNanoAt(fd, tmp, ts, unix.AT_SYMLINK_NOFOLLOW)
	}
	if werr == nil {
		werr = f.Sync()
	}
	if err := errors.Join(werr, f.Close()); err != nil {
		_ = unix.Unlinkat(fd, tmp, 0)
		return err
	}
	if err := unix.Renameat(fd, tmp, fd, name); err != nil {
		_ = unix.Unlinkat(fd, tmp, 0)
		return err
	}
	return unix.Fsync(fd)
}

// symlinkNoFollow creates the symlink ROOT/REL -> TARGET (an entry at REL
// is an error: the caller decided REL is free).
func symlinkNoFollow(root, rel, target string, mkdir uint32) error {
	fd, name, err := openParentNoFollow(root, rel, mkdir)
	if err != nil {
		return err
	}
	defer unix.Close(fd)
	return unix.Symlinkat(target, fd, name)
}

// removeNoFollow removes the non-directory ROOT/REL (a symlink there is
// removed, never followed); absent = nothing to do. A symlink on the way is
// refused.
func removeNoFollow(root, rel string) error {
	fd, name, err := openParentNoFollow(root, rel, 0)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	defer unix.Close(fd)
	if err := unix.Unlinkat(fd, name, 0); err != nil && !errors.Is(err, unix.ENOENT) {
		return &os.PathError{Op: "unlink", Path: filepath.Join(root, rel), Err: err}
	}
	return nil
}

package engine

// Overlay mutation primitives are the Go counterpart of the deleted folder_safepath.py's
// merged-lower and upper-write operations. They deliberately reuse the F1
// descriptor walkers in folder_safepath.go rather than constructing paths in
// the client-controlled upper.

import (
	"bytes"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strings"

	"golang.org/x/sys/unix"
)

const overlayOpaqueSentinel = ".wh..wh..opq"
const overlayWhiteoutPrefix = ".wh."

func overlayWhiteoutAt(fd int, name string) bool {
	var st unix.Stat_t
	if unix.Fstatat(fd, name, &st, unix.AT_SYMLINK_NOFOLLOW) == nil && st.Mode&unix.S_IFMT == unix.S_IFCHR && st.Rdev == 0 {
		return true
	}
	return unix.Fstatat(fd, overlayWhiteoutPrefix+name, &st, unix.AT_SYMLINK_NOFOLLOW) == nil
}
func overlayOpaqueFD(fd int) bool {
	buf := make([]byte, 8)
	for _, x := range []string{"trusted.overlay.opaque", "user.overlay.opaque", "user.fuseoverlayfs.opaque"} {
		if n, err := unix.Fgetxattr(fd, x, buf); err == nil && n > 0 && buf[0] == 'y' {
			return true
		}
	}
	var st unix.Stat_t
	return unix.Fstatat(fd, overlayOpaqueSentinel, &st, unix.AT_SYMLINK_NOFOLLOW) == nil
}
func overlayWhiteout(st unix.Stat_t) bool { return st.Mode&unix.S_IFMT == unix.S_IFCHR && st.Rdev == 0 }
func overlayKind(st unix.Stat_t) uint32   { return st.Mode & unix.S_IFMT }

// overlayLayerLookup returns file, hidden, stop, or pass for one layer.
func overlayLayerLookup(layer string, parts []string) (string, error) {
	fd, err := unix.Open(layer, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
	if errors.Is(err, unix.ENOENT) {
		return "pass", nil
	}
	if err != nil {
		return "", err
	}
	opaque := false
	for _, c := range parts[:len(parts)-1] {
		if overlayWhiteoutAt(fd, c) {
			return "hidden", nil
		}
		var st unix.Stat_t
		if err := unix.Fstatat(fd, c, &st, unix.AT_SYMLINK_NOFOLLOW); errors.Is(err, unix.ENOENT) {
			if opaque {
				return "stop", nil
			}
			return "pass", nil
		} else if err != nil {
			return "", err
		}
		if overlayKind(st) != unix.S_IFDIR {
			return "hidden", nil
		}
		nfd, err := unix.Openat(fd, c, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
		if err != nil {
			return "", err
		}
		unix.Close(fd)
		fd = nfd
		opaque = opaque || overlayOpaqueFD(fd)
	}
	name := parts[len(parts)-1]
	if overlayWhiteoutAt(fd, name) {
		return "hidden", nil
	}
	var st unix.Stat_t
	if err := unix.Fstatat(fd, name, &st, unix.AT_SYMLINK_NOFOLLOW); err == nil {
		return "file", nil
	} else if !errors.Is(err, unix.ENOENT) {
		return "", err
	}
	if opaque {
		return "stop", nil
	}
	return "pass", nil
}

// lowerShown returns the lower which the upper's merged view would expose.
func lowerShown(upper string, lowers []string, rel string) (string, error) {
	parts, err := splitRel(rel)
	if err != nil {
		return "", err
	}
	if len(parts) == 0 {
		return "", fmt.Errorf("folder path %q: empty", rel)
	}
	fd, err := unix.Open(upper, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
	if err == nil {
		defer func() { unix.Close(fd) }()
		complete := true
		for i, c := range parts[:len(parts)-1] {
			if overlayWhiteoutAt(fd, c) {
				return "", nil
			}
			var st unix.Stat_t
			e := unix.Fstatat(fd, c, &st, unix.AT_SYMLINK_NOFOLLOW)
			if errors.Is(e, unix.ENOENT) {
				complete = false
				break
			}
			if e != nil {
				return "", e
			}
			if overlayKind(st) == unix.S_IFLNK {
				return "", &refusedPathError{Path: filepath.Join(upper, filepath.Join(parts[:i+1]...)), Why: "a symlink"}
			}
			if overlayKind(st) != unix.S_IFDIR {
				return "", nil
			}
			nfd, e := unix.Openat(fd, c, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
			if e != nil {
				return "", refuseAt(fd, c, upper, parts[:i+1], e)
			}
			unix.Close(fd)
			fd = nfd
			if overlayOpaqueFD(fd) {
				return "", nil
			}
		}
		if complete && overlayWhiteoutAt(fd, parts[len(parts)-1]) {
			return "", nil
		}
	} else if !errors.Is(err, unix.ENOENT) {
		return "", err
	}
	for _, lower := range lowers {
		what, e := overlayLayerLookup(lower, parts)
		if e != nil {
			return "", e
		}
		if what == "file" {
			return lower, nil
		}
		if what == "hidden" || what == "stop" {
			return "", nil
		}
	}
	return "", nil
}

func dropOverlayWhiteout(fd int, name string) error {
	var st unix.Stat_t
	if unix.Fstatat(fd, name, &st, unix.AT_SYMLINK_NOFOLLOW) == nil && overlayWhiteout(st) {
		if err := unix.Unlinkat(fd, name, 0); err != nil {
			return err
		}
	}
	if err := unix.Unlinkat(fd, overlayWhiteoutPrefix+name, 0); err != nil && !errors.Is(err, unix.ENOENT) {
		return err
	}
	return nil
}
func makeOverlayWhiteout(fd int, name string) error {
	if err := unix.Mknodat(fd, name, unix.S_IFCHR|0600, 0); err == nil {
		return nil
	}
	f, e := unix.Openat(fd, overlayWhiteoutPrefix+name, unix.O_WRONLY|unix.O_CREAT|unix.O_EXCL|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0600)
	if e != nil {
		return e
	}
	return unix.Close(f)
}
func setOverlayOpaque(fd int) error {
	for _, x := range []string{"trusted.overlay.opaque", "user.overlay.opaque"} {
		if unix.Fsetxattr(fd, x, []byte("y"), 0) == nil {
			break
		}
	}
	f, e := unix.Openat(fd, overlayOpaqueSentinel, unix.O_WRONLY|unix.O_CREAT|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0600)
	if e != nil {
		return e
	}
	return unix.Close(f)
}

func upperDirs(upper string, lowers []string, rel string) (int, error) {
	parts, err := splitRel(rel)
	if err != nil {
		return -1, err
	}
	fd, err := unix.Open(upper, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
	if err != nil {
		return -1, err
	}
	for i, c := range parts {
		prefix := strings.Join(parts[:i+1], "/")
		var st unix.Stat_t
		e := unix.Fstatat(fd, c, &st, unix.AT_SYMLINK_NOFOLLOW)
		white := e == nil && overlayWhiteout(st) || e != nil && overlayWhiteoutAt(fd, c)
		if white {
			if e := dropOverlayWhiteout(fd, c); e != nil {
				unix.Close(fd)
				return -1, e
			}
			if e := unix.Mkdirat(fd, c, 0755); e != nil {
				unix.Close(fd)
				return -1, e
			}
			nfd, e := unix.Openat(fd, c, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
			if e != nil {
				unix.Close(fd)
				return -1, e
			}
			if e = setOverlayOpaque(nfd); e != nil {
				unix.Close(nfd)
				unix.Close(fd)
				return -1, e
			}
			unix.Close(nfd)
		}
		nfd, e := unix.Openat(fd, c, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
		if errors.Is(e, unix.ENOENT) {
			var low string
			low, e = lowerShown(upper, lowers, prefix)
			if e != nil {
				unix.Close(fd)
				return -1, e
			}
			mode := uint32(0755)
			copied := false
			if low != "" {
				if x, statErr := lstatNoFollow(low, prefix); statErr == nil && overlayKind(x) == unix.S_IFDIR {
					mode = x.Mode & 0777
					copied = true
				}
			}
			if e = unix.Mkdirat(fd, c, mode); e == nil {
				nfd, e = unix.Openat(fd, c, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
				if e == nil && copied {
					// Copy-up preserves the lower permissions, but not its special bits.
					// Keep any special bits inherited from the upper parent on mkdir.
					if e = unix.Fstat(nfd, &st); e == nil && st.Mode&0777 != mode {
						e = unix.Fchmod(nfd, st.Mode&07000|mode)
					}
					if e != nil {
						unix.Close(nfd)
					}
				}
			}
		}
		if e != nil {
			unix.Close(fd)
			return -1, refuseAt(fd, c, upper, parts[:i+1], e)
		}
		unix.Close(fd)
		fd = nfd
	}
	return fd, nil
}

func removeTreeAt(fd int, name string) error {
	var st unix.Stat_t
	if e := unix.Fstatat(fd, name, &st, unix.AT_SYMLINK_NOFOLLOW); errors.Is(e, unix.ENOENT) {
		return nil
	} else if e != nil {
		return e
	}
	if overlayKind(st) != unix.S_IFDIR {
		return unix.Unlinkat(fd, name, 0)
	}
	d, e := unix.Openat(fd, name, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
	if e != nil {
		return e
	}
	readFD, e := unix.Dup(d)
	if e != nil {
		unix.Close(d)
		return e
	}
	f := os.NewFile(uintptr(readFD), name)
	entries, e := f.ReadDir(-1)
	f.Close()
	if e != nil {
		return e
	}
	for _, entry := range entries {
		if e := removeTreeAt(d, entry.Name()); e != nil {
			unix.Close(d)
			return e
		}
	}
	unix.Close(d)
	return unix.Unlinkat(fd, name, unix.AT_REMOVEDIR)
}

// overlayPut makes the merged view show file, symlink, or absent at rel.
func overlayPut(upper string, lowers []string, rel, kind string, data []byte, mode uint32, wasLink bool) error {
	parts, e := splitRel(rel)
	if e != nil {
		return e
	}
	if len(parts) == 0 {
		return fmt.Errorf("folder path %q: empty", rel)
	}
	parent, name := strings.Join(parts[:len(parts)-1], "/"), parts[len(parts)-1]
	fd := -1
	if kind == "absent" {
		fd, e = openDirNoFollow(upper, parent, 0)
		if errors.Is(e, os.ErrNotExist) {
			fd, e = -1, nil
		}
	} else {
		fd, e = upperDirs(upper, lowers, parent)
	}
	if e != nil {
		return e
	}
	if fd >= 0 {
		defer func() { unix.Close(fd) }()
		var st unix.Stat_t
		if unix.Fstatat(fd, name, &st, unix.AT_SYMLINK_NOFOLLOW) == nil {
			if overlayKind(st) == unix.S_IFLNK && !wasLink {
				return &refusedPathError{Path: filepath.Join(upper, rel), Why: "a symlink"}
			}
			if e = removeTreeAt(fd, name); e != nil {
				return e
			}
		}
		if e = dropOverlayWhiteout(fd, name); e != nil {
			return e
		}
	}
	if kind == "absent" {
		low, e := lowerShown(upper, lowers, rel)
		if e != nil {
			return e
		}
		if low == "" {
			return nil
		}
		if fd < 0 {
			fd, e = upperDirs(upper, lowers, parent)
			if e != nil {
				return e
			}
			defer func() { unix.Close(fd) }()
		}
		return makeOverlayWhiteout(fd, name)
	}
	if kind == "symlink" {
		return unix.Symlinkat(string(data), fd, name)
	}
	f, e := unix.Openat(fd, name, unix.O_WRONLY|unix.O_CREAT|unix.O_EXCL|unix.O_NOFOLLOW|unix.O_CLOEXEC, mode)
	if e != nil {
		return e
	}
	_, we := unix.Write(f, data)
	if we == nil {
		we = unix.Fchmod(f, mode)
	}
	return errors.Join(we, unix.Close(f))
}
func chmodShown(upper string, lowers []string, rel string, mode uint32) error {
	st, e := lstatNoFollow(upper, rel)
	if errors.Is(e, os.ErrNotExist) {
		low, e := lowerShown(upper, lowers, rel)
		if e != nil || low == "" {
			return e
		}
		ls, e := lstatNoFollow(low, rel)
		if e != nil || overlayKind(ls) != unix.S_IFREG {
			return e
		}
		data, e := readFileNoFollow(low, rel)
		if e != nil {
			return e
		}
		return overlayPut(upper, lowers, rel, "file", data, mode, false)
	}
	if e != nil {
		return e
	}
	if overlayKind(st) == unix.S_IFLNK || overlayWhiteout(st) {
		return nil
	}
	fd, name, e := openParentNoFollow(upper, rel, 0)
	if e != nil {
		return e
	}
	defer func() { unix.Close(fd) }()
	return unix.Fchmodat(fd, name, mode, 0)
}
func checkPuts(upper string, entries []overlayPutEntry) error {
	replaced := map[string]bool{}
	for _, e := range entries {
		if e.WasLink {
			replaced[e.Rel] = true
		}
	}
	for _, e := range entries {
		parts, x := splitRel(e.Rel)
		if x != nil {
			return x
		}
		fd, x := unix.Open(upper, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
		if x != nil {
			return x
		}
		for i, c := range parts {
			var st unix.Stat_t
			x = unix.Fstatat(fd, c, &st, unix.AT_SYMLINK_NOFOLLOW)
			if errors.Is(x, unix.ENOENT) || overlayKind(st) != unix.S_IFDIR && overlayKind(st) != unix.S_IFLNK {
				break
			}
			if overlayKind(st) == unix.S_IFLNK {
				if (i == len(parts)-1 && !e.WasLink) || (i < len(parts)-1 && !replaced[strings.Join(parts[:i+1], "/")]) {
					unix.Close(fd)
					return &refusedPathError{Path: filepath.Join(upper, strings.Join(parts[:i+1], "/")), Why: "a symlink"}
				}
				break
			}
			if i == len(parts)-1 {
				break
			}
			nfd, x := unix.Openat(fd, c, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
			unix.Close(fd)
			if x != nil {
				return x
			}
			fd = nfd
		}
		unix.Close(fd)
	}
	return nil
}

type overlayPutEntry struct {
	Rel     string
	WasLink bool
}

func sameAsLower(upper, rel, lower string) (bool, error) {
	a, e := lstatNoFollow(upper, rel)
	if e != nil {
		return false, nil
	}
	b, e := lstatNoFollow(lower, rel)
	if e != nil {
		return false, nil
	}
	if overlayKind(a) == unix.S_IFLNK && overlayKind(b) == unix.S_IFLNK {
		x, e := readlinkNoFollow(upper, rel)
		if e != nil {
			return false, e
		}
		y, e := readlinkNoFollow(lower, rel)
		return x == y, e
	}
	if overlayKind(a) != unix.S_IFREG || overlayKind(b) != unix.S_IFREG || a.Size != b.Size || a.Mode&0111 != b.Mode&0111 {
		return false, nil
	}
	x, e := readFileNoFollow(upper, rel)
	if e != nil {
		return false, e
	}
	y, e := readFileNoFollow(lower, rel)
	return bytes.Equal(x, y), e
}
func underBuildDir(rel string, builds []string) bool {
	for _, b := range builds {
		b = strings.TrimSuffix(b, "/")
		if rel == b || strings.HasPrefix(rel, b+"/") {
			return true
		}
	}
	return false
}
func overlayGitfileMask(upper, gitDir, scratch string, buildDirs []string) (string, error) {
	var found []string
	err := filepath.WalkDir(upper, func(path string, d fs.DirEntry, e error) error {
		if e != nil {
			return e
		}
		if path == upper {
			return nil
		}
		rel, _ := filepath.Rel(upper, path)
		if d.Name() == ".git" && rel != ".git" {
			if d.Type()&fs.ModeCharDevice != 0 {
				return filepath.SkipDir
			}
			found = append(found, filepath.Dir(rel))
			if d.IsDir() {
				return filepath.SkipDir
			}
		}
		return nil
	})
	if err != nil {
		return "", err
	}
	if len(found) == 0 {
		return "", nil
	}
	mask := filepath.Join(scratch, "gitmask")
	if e := os.RemoveAll(mask); e != nil {
		return "", e
	}
	if e := os.MkdirAll(mask, 0777); e != nil {
		return "", e
	}
	for _, d := range found {
		dst := filepath.Join(mask, d)
		if e := os.MkdirAll(filepath.Dir(dst), 0777); e != nil {
			return "", e
		}
		if e := os.Mkdir(dst, 0777); e != nil && !errors.Is(e, os.ErrExist) {
			return "", e
		}
		if underBuildDir(d, buildDirs) {
			if e := os.WriteFile(filepath.Join(dst, ".wh..git"), nil, 0666); e != nil {
				return "", e
			}
			continue
		}
		module := filepath.Join(gitDir, "modules", d)
		if _, e := os.Stat(filepath.Join(module, "HEAD")); e != nil {
			return "", &refusedPathError{Path: filepath.Join(upper, d, ".git"), Why: "a .git the client placed where the folder has no submodule; the engine does not follow it"}
		}
		if e := os.WriteFile(filepath.Join(dst, ".git"), []byte("gitdir: "+module+"\n"), 0666); e != nil {
			return "", e
		}
	}
	return mask, nil
}
func noSymFollow(mountpoint string) []string {
	return []string{"/usr/bin/unshare", "--map-root-user", "--mount", "--", "/bin/sh", "-c", "mount --bind -o ro,nosymfollow \"$0\" \"$0\" && exec \"$@\"", mountpoint}
}

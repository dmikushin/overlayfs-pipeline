package main

// The engine's git view of a folder repository (design/one-folder.md,
// ruling F3 after the independent review of folder-all2).
//
// The folder repository is the upper of the client's git mount: the client
// writes it. Engine-side git run with GIT_DIR on it reads whatever git reads
// as configuration there, and the review measured a command executed through
// a submodule's config during the shadow tick and through a `commondir`
// rewritten in a loop. So the folder jobs (shadow, rechain, materialize,
// restore) never run git on it. They run on the git view:
//
//	<private>/<project>/gitviews/<id>.git
//
// a service-owned directory outside everything a sandbox binds, rebuilt for
// each job from the repository's STATE only (HEAD and the other state heads,
// the index, refs, the stash reflog, info/exclude, an operation in progress,
// the same for every submodule under modules/), read with every path
// component opened without following a symlink (openat2
// RESOLVE_BENEATH|RESOLVE_NO_SYMLINKS). Its config is the engine's template,
// it has no hooks and no commondir, and its objects/info/alternates names the
// repository's objects directory: object files are data, and the
// repository's own objects/info/alternates is protected by the git mount
// (folderGitProtect). What a job changed (HEAD, the index, new objects) is
// written back into the repository the same way, never through a symlink.
//
// The agent channel's requests (land, measure, explain OID) build a view of
// their own without that alternates entry: the commit's objects are the pack
// the client made in its sandbox, imported with index-pack --strict
// (folder_agent.go importClientPack).

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"strings"

	"golang.org/x/sys/unix"
)

// folderGitProtect: the git mount's protect= patterns. Everything git reads
// as configuration or as a pointer to another directory, in the repository
// and in every submodule's repository below modules/ (a module's name may
// hold '/', hence `**`), cannot be created, written, removed or renamed
// through the mount, and no symlink or prepared directory can be placed
// where one of them could appear (the fork's protect=, since 1fc8c6e11f15).
var folderGitProtect = []string{
	"config", "config.worktree", "commondir", "hooks", "worktrees", "info/grafts",
	"objects/info/alternates", "objects/info/http-alternates", "objects/info/grafts",
	"modules/**/config", "modules/**/config.worktree", "modules/**/commondir", "modules/**/hooks",
	"modules/**/worktrees", "modules/**/info/grafts", "modules/**/objects/info/alternates",
	"modules/**/objects/info/http-alternates", "modules/**/objects/info/grafts",
}

func (r *folderRecord) gitView() string {
	return filepath.Join(filepath.Dir(filepath.Dir(r.Repo)), "gitviews", r.ID+".git")
}

// gitStateFiles: the files of a repository directory the view copies.
var gitStateFiles = []string{"HEAD", "ORIG_HEAD", "MERGE_HEAD", "MERGE_MSG", "MERGE_MODE", "CHERRY_PICK_HEAD",
	"REVERT_HEAD", "BISECT_LOG", "BISECT_START", "BISECT_TERMS", "BISECT_EXPECTED_REV", "AUTO_MERGE",
	"index", "packed-refs", "shallow", "logs/HEAD", "logs/refs/stash", "info/exclude", "info/sparse-checkout"}

// gitStateDirs: the directories of a repository directory the view copies whole.
var gitStateDirs = []string{"refs", "rebase-merge", "rebase-apply", "sequencer"}

const resolveSafe = unix.RESOLVE_BENEATH | unix.RESOLVE_NO_SYMLINKS | unix.RESOLVE_NO_MAGICLINKS

// openBeneath opens REL below the directory DIRFD without following any
// symlink on the way or at the end.
func openBeneath(dirfd int, rel string, flags int, mode uint32) (int, error) {
	return unix.Openat2(dirfd, rel, &unix.OpenHow{Flags: uint64(flags | unix.O_CLOEXEC), Mode: uint64(mode), Resolve: resolveSafe})
}

// errSymlink names a symlink the client placed where the engine reads or writes.
func errSymlink(root, rel string, err error) error {
	if errors.Is(err, unix.ENOTDIR) {
		// O_DIRECTORY|O_NOFOLLOW on a symlink: ENOTDIR (the message only).
		if st, lerr := os.Lstat(filepath.Join(root, rel)); lerr == nil && st.Mode()&fs.ModeSymlink != 0 {
			err = unix.ELOOP
		}
	}
	if errors.Is(err, unix.ELOOP) || errors.Is(err, unix.EXDEV) {
		return fmt.Errorf("folder repository %s: %s is or passes through a symbolic link; the engine does not follow it", root, rel)
	}
	return fmt.Errorf("folder repository %s: open %s: %w", root, rel, err)
}

// readBeneath reads the regular file REL below ROOTFD; (nil, false, nil) when
// it is absent or not a regular file.
func readBeneath(root string, rootfd int, rel string) ([]byte, bool, error) {
	fd, err := openBeneath(rootfd, rel, unix.O_RDONLY|unix.O_NOFOLLOW|unix.O_NONBLOCK, 0)
	if errors.Is(err, unix.ENOENT) || errors.Is(err, unix.ENOTDIR) {
		return nil, false, nil
	}
	if err != nil {
		return nil, false, errSymlink(root, rel, err)
	}
	f := os.NewFile(uintptr(fd), rel)
	defer f.Close()
	st, err := f.Stat()
	if err != nil {
		return nil, false, err
	}
	if !st.Mode().IsRegular() {
		return nil, false, nil
	}
	data, err := io.ReadAll(f)
	return data, err == nil, err
}

// copyStateDir copies the directory REL below ROOTFD (regular files and
// directories; a symlink refuses) into DST/REL.
func copyStateDir(root string, rootfd int, rel, dst string) error {
	fd, err := openBeneath(rootfd, rel, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW, 0)
	if errors.Is(err, unix.ENOENT) || errors.Is(err, unix.ENOTDIR) {
		return nil
	}
	if err != nil {
		return errSymlink(root, rel, err)
	}
	d := os.NewFile(uintptr(fd), rel)
	entries, err := d.ReadDir(-1)
	d.Close()
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Join(dst, rel), 0700); err != nil {
		return err
	}
	for _, e := range entries {
		sub := filepath.Join(rel, e.Name())
		switch {
		case e.Type()&fs.ModeSymlink != 0:
			return errSymlink(root, sub, unix.ELOOP)
		case e.IsDir():
			if err := copyStateDir(root, rootfd, sub, dst); err != nil {
				return err
			}
		case e.Type().IsRegular():
			data, ok, err := readBeneath(root, rootfd, sub)
			if err != nil {
				return err
			}
			if ok {
				if err := os.WriteFile(filepath.Join(dst, sub), data, 0600); err != nil {
					return err
				}
			}
		}
	}
	return nil
}

// copyRepoState copies the state of the repository directory REL (the root
// "" or a module's modules/<path>) into DST/REL, writes the engine's config
// and (CLIENTOBJECTS) an alternates file naming the source's objects.
func copyRepoState(root string, rootfd int, rel, dst, emptyHooks string, clientObjects bool) error {
	if err := os.MkdirAll(filepath.Join(dst, rel, "objects", "info"), 0700); err != nil {
		return err
	}
	for _, name := range gitStateFiles {
		data, ok, err := readBeneath(root, rootfd, filepath.Join(rel, name))
		if err != nil {
			return err
		}
		if !ok {
			continue
		}
		if err := os.MkdirAll(filepath.Dir(filepath.Join(dst, rel, name)), 0700); err != nil {
			return err
		}
		if err := os.WriteFile(filepath.Join(dst, rel, name), data, 0600); err != nil {
			return err
		}
	}
	// A split index's shared part (sharedindex.<oid>).
	if fd, err := openBeneath(rootfd, orDot(rel), unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW, 0); err == nil {
		d := os.NewFile(uintptr(fd), rel)
		names, _ := d.Readdirnames(-1)
		d.Close()
		for _, n := range names {
			if strings.HasPrefix(n, "sharedindex.") {
				data, ok, err := readBeneath(root, rootfd, filepath.Join(rel, n))
				if err != nil {
					return err
				}
				if ok {
					if err := os.WriteFile(filepath.Join(dst, rel, n), data, 0600); err != nil {
						return err
					}
				}
			}
		}
	} else {
		return errSymlink(root, orDot(rel), err)
	}
	for _, dir := range gitStateDirs {
		if err := copyStateDir(root, rootfd, filepath.Join(rel, dir), dst); err != nil {
			return err
		}
	}
	if err := os.MkdirAll(filepath.Join(dst, rel, "refs", "heads"), 0700); err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Join(dst, rel, "refs", "tags"), 0700); err != nil {
		return err
	}
	if err := os.WriteFile(filepath.Join(dst, rel, "config"), folderRepoConfig(emptyHooks), 0600); err != nil {
		return err
	}
	if !clientObjects {
		return nil
	}
	alt := filepath.Join(root, rel, "objects") + "\n"
	return os.WriteFile(filepath.Join(dst, rel, "objects", "info", "alternates"), []byte(alt), 0600)
}

func orDot(rel string) string {
	if rel == "" {
		return "."
	}
	return rel
}

// moduleDirs: the submodule repositories below REL/modules of the
// repository (a directory holding HEAD; a module's name may hold '/').
func moduleDirs(root string, rootfd int, rel string) ([]string, error) {
	var out []string
	var walk func(dir string) error
	walk = func(dir string) error {
		fd, err := openBeneath(rootfd, dir, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW, 0)
		if errors.Is(err, unix.ENOENT) || errors.Is(err, unix.ENOTDIR) {
			return nil
		}
		if err != nil {
			return errSymlink(root, dir, err)
		}
		d := os.NewFile(uintptr(fd), dir)
		entries, err := d.ReadDir(-1)
		d.Close()
		if err != nil {
			return err
		}
		for _, e := range entries {
			if !e.IsDir() {
				continue
			}
			sub := filepath.Join(dir, e.Name())
			if _, ok, err := readBeneath(root, rootfd, filepath.Join(sub, "HEAD")); err != nil {
				return err
			} else if ok {
				out = append(out, sub)
				nested, err := moduleDirs(root, rootfd, sub)
				if err != nil {
					return err
				}
				out = append(out, nested...)
				continue
			}
			if err := walk(sub); err != nil {
				return err
			}
		}
		return nil
	}
	return out, walk(filepath.Join(rel, "modules"))
}

// buildFolderGitView rebuilds the folder's git view from its repository and
// returns its path.
func buildFolderGitView(r *folderRecord) (string, error) {
	return buildFolderGitViewAt(r, r.gitView(), true)
}

// buildFolderGitViewAt builds a git view of the folder's repository at VIEW
// (a service-owned path: the jobs' r.gitView(), or a request's own view, so
// that a request running beside a job never shares the job's directory).
// With CLIENTOBJECTS the view's alternates name the repository's objects (the
// jobs); without, the view borrows nothing from the repository and holds only
// what the engine imported into it (the agent channel's requests: the
// client's pack, importClientPack).
func buildFolderGitViewAt(r *folderRecord, view string, clientObjects bool) (string, error) {
	if err := os.MkdirAll(filepath.Dir(view), 0700); err != nil {
		return "", err
	}
	if err := os.RemoveAll(view); err != nil {
		return "", err
	}
	rootfd, err := unix.Open(r.Repo, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
	if err != nil {
		return "", fmt.Errorf("folder %s: open its repository %s: %w", r.ID, r.Repo, err)
	}
	defer unix.Close(rootfd)
	if err := copyRepoState(r.Repo, rootfd, "", view, r.EmptyHooks, clientObjects); err != nil {
		return "", err
	}
	mods, err := moduleDirs(r.Repo, rootfd, "")
	if err != nil {
		return "", err
	}
	for _, m := range mods {
		if err := copyRepoState(r.Repo, rootfd, m, view, r.EmptyHooks, clientObjects); err != nil {
			return "", err
		}
	}
	return view, nil
}

// writeBeneath writes DATA as REL below ROOTFD (a temporary file renamed over
// it): no component is followed as a symlink, and a symlink at REL itself is
// replaced, not followed.
func writeBeneath(root string, rootfd int, rel string, data []byte) error {
	dirRel := orDot(filepath.Dir(rel))
	dfd, err := openBeneath(rootfd, dirRel, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW, 0)
	if err != nil {
		return errSymlink(root, dirRel, err)
	}
	defer unix.Close(dfd)
	tmp := "." + filepath.Base(rel) + ".engine-tmp"
	_ = unix.Unlinkat(dfd, tmp, 0)
	fd, err := unix.Openat(dfd, tmp, unix.O_WRONLY|unix.O_CREAT|unix.O_EXCL|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0600)
	if err != nil {
		return fmt.Errorf("folder repository %s: create %s: %w", root, filepath.Join(dirRel, tmp), err)
	}
	f := os.NewFile(uintptr(fd), tmp)
	_, werr := f.Write(data)
	if werr == nil {
		werr = f.Sync()
	}
	if err := errors.Join(werr, f.Close()); err != nil {
		_ = unix.Unlinkat(dfd, tmp, 0)
		return err
	}
	if err := unix.Renameat(dfd, tmp, dfd, filepath.Base(rel)); err != nil {
		_ = unix.Unlinkat(dfd, tmp, 0)
		return fmt.Errorf("folder repository %s: rename onto %s: %w", root, rel, err)
	}
	return unix.Fsync(dfd)
}

// mkdirBeneath creates REL (and its parents) below ROOTFD without following a symlink.
func mkdirBeneath(root string, rootfd int, rel string) error {
	cur := ""
	for _, c := range strings.Split(rel, "/") {
		if c == "" {
			continue
		}
		pfd, err := openBeneath(rootfd, orDot(cur), unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW, 0)
		if err != nil {
			return errSymlink(root, orDot(cur), err)
		}
		err = unix.Mkdirat(pfd, c, 0700)
		unix.Close(pfd)
		if err != nil && !errors.Is(err, unix.EEXIST) {
			return fmt.Errorf("folder repository %s: mkdir %s: %w", root, filepath.Join(cur, c), err)
		}
		cur = filepath.Join(cur, c)
	}
	return nil
}

// syncBackFolderGitView writes what a job changed in the view into the
// repository: HEAD, the index, and the objects the view holds itself.
func syncBackFolderGitView(r *folderRecord, view string) error {
	rootfd, err := unix.Open(r.Repo, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
	if err != nil {
		return fmt.Errorf("folder %s: open its repository %s: %w", r.ID, r.Repo, err)
	}
	defer unix.Close(rootfd)
	for _, name := range []string{"HEAD", "index"} {
		want, err := os.ReadFile(filepath.Join(view, name))
		if errors.Is(err, os.ErrNotExist) {
			continue
		}
		if err != nil {
			return err
		}
		have, _, err := readBeneath(r.Repo, rootfd, name)
		if err != nil {
			return err
		}
		if bytes.Equal(have, want) {
			continue
		}
		if err := writeBeneath(r.Repo, rootfd, name, want); err != nil {
			return err
		}
	}
	objs := filepath.Join(view, "objects")
	return filepath.WalkDir(objs, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, _ := filepath.Rel(objs, path)
		if rel == "." {
			return nil
		}
		if rel == "info" || strings.HasPrefix(rel, "info/") || strings.Contains(rel, "incoming-") {
			if d.IsDir() {
				return filepath.SkipDir
			}
			return nil
		}
		target := filepath.Join("objects", rel)
		if d.IsDir() {
			return mkdirBeneath(r.Repo, rootfd, target)
		}
		if !d.Type().IsRegular() {
			return nil
		}
		if fd, err := openBeneath(rootfd, target, unix.O_RDONLY|unix.O_NOFOLLOW, 0); err == nil {
			unix.Close(fd)
			return nil // objects are immutable: present is enough
		}
		data, err := os.ReadFile(path)
		if err != nil {
			return err
		}
		return writeBeneath(r.Repo, rootfd, target, data)
	})
}

// folderRepoHead: the commit id the repository's HEAD names ("" when it does
// not resolve), read from HEAD, the loose ref it names or packed-refs, every
// path opened below REPO without following a symlink. No git runs: the
// repository is the upper of the client's git mount (ruling F8).
func folderRepoHead(repo string) string {
	rootfd, err := unix.Open(repo, unix.O_RDONLY|unix.O_DIRECTORY|unix.O_NOFOLLOW|unix.O_CLOEXEC, 0)
	if err != nil {
		return ""
	}
	defer unix.Close(rootfd)
	name := "HEAD"
	for range 5 {
		data, ok, err := readBeneath(repo, rootfd, name)
		if err != nil {
			return ""
		}
		if !ok {
			break
		}
		v := strings.TrimSpace(string(data))
		if ref, isRef := strings.CutPrefix(v, "ref: "); isRef {
			if !strings.HasPrefix(ref, "refs/") || strings.Contains(ref, "..") {
				return ""
			}
			name = ref
			continue
		}
		if oidPattern.MatchString(v) {
			return v
		}
		return ""
	}
	packed, ok, err := readBeneath(repo, rootfd, "packed-refs")
	if err != nil || !ok {
		return ""
	}
	for _, l := range strings.Split(string(packed), "\n") {
		if oid, ref, found := strings.Cut(l, " "); found && ref == name && oidPattern.MatchString(oid) {
			return oid
		}
	}
	return ""
}

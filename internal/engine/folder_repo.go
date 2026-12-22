package engine

// The folder's own git repository (design/one-folder.md section 1, A2, C3,
// D2, D3, S1; slice S3).
//
//	<private>/<project>/folders/<id>.git       the repository: no work tree of its own, 0700,
//	                                           owned by the service; objects through
//	                                           objects/info/alternates (/git-store/objects)
//	<private>/<project>/folders/<id>.git-work  the git mount's workdir (same filesystem)
//	<private>/<project>/empty-hooks            the engine's empty hooks directory
//	<folders>/<id>.repo/<id>.git               the git mount: the fork over the repository,
//	                                           presented to the owner (squash), config and
//	                                           hooks protected (protect=)
//
// <private> is the directory of the project's shadow repository
// (Config.shadowRepo). Inside the folder, the root `.git` is a `gitdir:` file
// naming the repository's host path; the sandbox binds <folders>/<id>.repo at
// <private>/<project>/folders, so the same path names the git mount there,
// and the fork's trash classifier (which follows the root `.git` file) reads
// the repository itself on the host.
//
// Engine-side git never reads anything the agent wrote as configuration:
// every call names the repository path directly, with GIT_CONFIG_GLOBAL and
// GIT_CONFIG_SYSTEM set to /dev/null, -c core.hooksPath=<empty-hooks> and
// -c core.fsmonitor=false, after the engine rewrote the repository's config
// and alternates from its template (sanitizeFolderRepo).

import (
	"bytes"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"time"

	"golang.org/x/sys/unix"
)

// gitStore is where a sandbox finds the canonical repository (read-only), and
// what every folder repository's objects/info/alternates names (D2).
const gitStore = "/git-store"

func (c *Config) folderPrivate(project string) string {
	return filepath.Join(filepath.Dir(c.shadowRepo(project)), project)
}
func (c *Config) folderRepo(project, id string) string {
	return filepath.Join(c.folderPrivate(project), "folders", id+".git")
}
func (c *Config) folderEmptyHooks(project string) string {
	return filepath.Join(c.folderPrivate(project), "empty-hooks")
}

func (r *folderRecord) repoWork() string  { return r.Git.Repo + "-work" }
func (r *folderRecord) repoLower() string { return filepath.Join(r.Store, "git-lower") }
func (r *folderRecord) repoLock() string  { return filepath.Join(r.Store, "git-lock") }

// folderRepoConfig is the engine's template of every folder repository's
// config. bare = false: the folder is the repository's work tree (found
// through the folder's `.git` file). gc.auto = 0: only the service collects
// garbage (C3).
func folderRepoConfig(emptyHooks string) []byte {
	return []byte("[core]\n" +
		"\trepositoryformatversion = 0\n" +
		"\tfilemode = true\n" +
		"\tbare = false\n" +
		"\tlogallrefupdates = true\n" +
		"\thooksPath = " + emptyHooks + "\n" +
		"\tfsmonitor = false\n" +
		"[gc]\n" +
		"\tauto = 0\n" +
		// Every submodule is active: the template has no
		// submodule.<name>.url and the agent cannot add one, so without
		// this `git submodule status` marks each submodule "-" (not
		// initialized) though its repository is linked and checked out.
		"[submodule]\n" +
		"\tactive = .\n")
}

// sanitizeFolderRepo puts the engine's state back into the parts of REPO git
// reads as configuration or as a pointer elsewhere: config (from the
// template), objects/info/alternates (gitStore), no commondir, no grafts, no
// http-alternates; and it refuses a repository holding a symbolic link,
// which could make the engine's git read another folder's refs or objects.
// Run before every engine-side git run and at every mount.
func sanitizeFolderRepo(repo, emptyHooks string) error {
	// The client writes its repository through the git mount, so a link may
	// sit anywhere in it. The walk refuses one before anything is changed, and
	// every write and removal below opens each component without following a
	// link (ruling F1, folder_safepath.go): the walk alone left the window in
	// which the old code wrote and removed files through `objects -> <dir>`.
	var whiteouts []string
	err := filepath.WalkDir(repo, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if d.Type()&fs.ModeSymlink != 0 {
			return &refusedPathError{Path: path, Why: "a symlink in the folder's repository; the engine refuses to run git on it"}
		}
		// The git mount's fork leaves a whiteout (a 0/0 character device)
		// for every name removed through it, though its lower is empty
		// (measured: config.lock, packed-refs.lock, AUTO_MERGE.lock after an
		// agent's git run); engine-side git would then fail O_EXCL on the
		// lock. Over an empty lower a whiteout hides nothing: removed.
		if d.Type()&fs.ModeCharDevice != 0 {
			if info, err := d.Info(); err == nil && isWhiteout(info) {
				rel, _ := filepath.Rel(repo, path)
				whiteouts = append(whiteouts, rel)
			}
		}
		return nil
	})
	if err != nil {
		return fmt.Errorf("folder repository %s: %w", repo, err)
	}
	for _, rel := range whiteouts {
		if err := removeNoFollow(repo, rel); err != nil {
			return fmt.Errorf("folder repository %s: remove whiteout %s: %w", repo, rel, err)
		}
	}
	if config := folderRepoConfig(emptyHooks); !repoFileIs(repo, "config", config) {
		if err := writeFileNoFollow(repo, "config", ".config.sanitize", config, 0o600, time.Time{}, 0); err != nil {
			return fmt.Errorf("folder repository %s: rewrite config: %w", repo, err)
		}
	}
	if !repoFileIs(repo, "objects/info/alternates", []byte(gitStore+"/objects\n")) {
		if err := writeFileNoFollow(repo, "objects/info/alternates", ".alternates.sanitize", []byte(gitStore+"/objects\n"), 0o600, time.Time{}, 0o700); err != nil {
			return fmt.Errorf("folder repository %s: rewrite alternates: %w", repo, err)
		}
	}
	for _, name := range []string{"commondir", "info/grafts", "objects/info/grafts", "objects/info/http-alternates", "config.worktree"} {
		if err := removeNoFollow(repo, name); err != nil {
			return fmt.Errorf("folder repository %s: remove %s: %w", repo, name, err)
		}
	}
	return nil
}

// repoFileIs: REPO/REL is a regular file of mode 0600 that holds exactly
// DATA. sanitizeFolderRepo then leaves it in place: the repository may be
// mounted, and the fork keeps a name's inode for the life of the mount. A
// replaced file's inode number is free, ext4 gives it to the next file
// created through the mount (tmpfs never reuses one), and the kernel then has
// one inode for both: git's index.lock made objects/info/alternates read as
// empty, and every git status in the container failed with "bad object HEAD".
func repoFileIs(repo, rel string, data []byte) bool {
	st, err := lstatNoFollow(repo, rel)
	if err != nil || st.Mode != unix.S_IFREG|0o600 || st.Size != int64(len(data)) {
		return false
	}
	have, err := readFileNoFollow(repo, rel)
	return err == nil && bytes.Equal(have, data)
}

// folderGitEnv: the environment of every engine-side git run for a folder.
func folderGitEnv(repo string, alternates ...string) []string {
	env := append(scrubEnv(os.Environ()), "GIT_DIR="+repo, "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_SYSTEM=/dev/null",
		"GIT_CONFIG_NOSYSTEM=1", "GIT_OPTIONAL_LOCKS=0",
		"GIT_AUTHOR_NAME=overlayfs-pipeline", "GIT_AUTHOR_EMAIL=overlayfs-pipeline@localhost",
		"GIT_COMMITTER_NAME=overlayfs-pipeline", "GIT_COMMITTER_EMAIL=overlayfs-pipeline@localhost")
	if len(alternates) > 0 {
		env = append(env, "GIT_ALTERNATE_OBJECT_DIRECTORIES="+strings.Join(alternates, ":"))
	}
	return env
}

// serviceGit is an engine-side git command on GITDIR, a service-owned
// directory no sandbox binds and no client writes (a folder's git view, or
// the repository the engine is building before it is renamed into place):
// never the folder's repository itself (ruling F3). Global and system config
// are /dev/null, hooks are the engine's empty directory, no fsmonitor.
func serviceGit(r *folderRecord, gitdir string, args ...string) *exec.Cmd {
	argv := append([]string{"-c", "core.hooksPath=" + r.Git.EmptyHooks, "-c", "core.fsmonitor=false", "-c", "safe.directory=*",
		"-c", "protocol.allow=never"}, args...)
	cmd := sessionCommand("git", argv...)
	cmd.Env = append(folderGitEnv(gitdir, r.alternates()...), "GIT_NO_LAZY_FETCH=1", "GIT_NO_REPLACE_OBJECTS=1")
	cmd.Dir = "/"
	return cmd
}

// alternates: the canonical objects, and the objects a client sent with an
// off-line base (copied into the repository at create; kept for the engine).
func (r *folderRecord) alternates() []string {
	alt := []string{filepath.Join(r.Git.Canonical, "objects")}
	if r.Git.SentObjects != "" {
		alt = append(alt, filepath.Join(r.Git.SentObjects, "objects"))
	}
	return alt
}

func serviceGitOutput(r *folderRecord, gitdir string, args ...string) (string, error) {
	cmd := serviceGit(r, gitdir, args...)
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	out, err := cmd.Output()
	if err != nil {
		return "", fmt.Errorf("folder %s: git %s: %w: %s", r.ID, strings.Join(args, " "), err, strings.TrimSpace(stderr.String()))
	}
	return strings.TrimSpace(string(out)), nil
}

// buildFolderRepo builds the folder's repository at <repo>.tmp and renames
// it into place, so a create killed half-way leaves a .tmp the removal
// deletes, never a half-built repository: HEAD = BASE (detached), the index
// = BASE's tree, objects a client sent copied in. Also the git mount's
// empty lower, its workdir, the engine's empty hooks directory, and the
// folder's `.git` file in the upper.
func buildFolderRepo(r *folderRecord, base string) error {
	for _, dir := range []string{filepath.Dir(filepath.Dir(r.Git.Repo)), filepath.Dir(r.Git.Repo), r.Git.EmptyHooks, r.repoLower(), r.repoWork()} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			return err
		}
		if err := os.Chmod(dir, 0700); err != nil {
			return err
		}
	}
	if _, err := os.Stat(r.Git.Repo); err != nil {
		tmp := r.Git.Repo + ".tmp"
		if err := os.RemoveAll(tmp); err != nil {
			return err
		}
		for _, dir := range []string{tmp, tmp + "/objects/info", tmp + "/objects/pack", tmp + "/refs/heads", tmp + "/refs/tags", tmp + "/hooks", tmp + "/info"} {
			if err := os.MkdirAll(dir, 0700); err != nil {
				return err
			}
		}
		if err := os.WriteFile(filepath.Join(tmp, "HEAD"), []byte(base+"\n"), 0600); err != nil {
			return err
		}
		if err := sanitizeFolderRepo(tmp, r.Git.EmptyHooks); err != nil {
			return err
		}
		// The submodules' repositories (their `.git` files name
		// ../.git/modules/<path>): .git/modules as the folder's chain shows
		// it. A landed layer is a diff (a landing that moves a submodule
		// holds only that module's index and config, no HEAD), so the copy
		// is merged from every lower, bottom up, as the overlay merges them.
		if err := mergeLayerDir(r.Lowers, filepath.Join(".git", "modules"), filepath.Join(tmp, "modules")); err != nil {
			return fmt.Errorf("folder repository: assemble .git/modules from the chain: %w", err)
		}
		if r.Git.SentObjects != "" {
			if err := copyObjects(filepath.Join(r.Git.SentObjects, "objects"), filepath.Join(tmp, "objects")); err != nil {
				return err
			}
		}
		// tmp is the engine's own until the rename: no client has seen it.
		if _, err := serviceGitOutput(r, tmp, "read-tree", base); err != nil {
			return err
		}
		if err := unsetModuleWorktrees(tmp); err != nil {
			return err
		}
		killPoint("folder-create-repo")
		if err := os.Rename(tmp, r.Git.Repo); err != nil {
			return err
		}
	}
	if err := linkSubmodules(r); err != nil {
		return err
	}
	// The upper may be a lost folder's (restore): written without following a link (ruling F1).
	return writeFileNoFollow(r.upper(), ".git", ".git.tmp", []byte("gitdir: "+r.Git.Repo+"\n"), 0o600, time.Time{}, 0)
}

// linkSubmodules points every submodule checkout (top level) at its
// repository in the folder's repository: the snapshot's `<path>/.git` file
// names ../.git/modules/<path>, which no longer resolves once the root
// `.git` is a file. The upper gets `<path>/.git` = gitdir: <repo>/modules/<path>,
// and the module's core.worktree becomes <path_in_container>/<path> (the
// relative value counted from the old git directory).
func linkSubmodules(r *folderRecord) error {
	paths, err := topModules(r.Git.Repo)
	if err != nil {
		return err
	}
	for _, rel := range paths {
		gd := filepath.Join(r.Git.Repo, "modules", rel)
		if err := writeFileNoFollow(r.upper(), filepath.Join(rel, ".git"), ".git.tmp", []byte("gitdir: "+gd+"\n"), 0o600, time.Time{}, 0o755); err != nil {
			return err
		}
	}
	return nil
}

// unsetModuleWorktrees unsets core.worktree in every top-level module's
// config of TMP, the repository buildFolderRepo is building (service-owned
// until its rename; once the client writes the repository the engine no
// longer runs git config on it). Unset: git then takes the directory holding
// the `.git` file, in the sandbox and in the engine's views alike (measured:
// an absolute <path_in_container>/<path> made the engine's `git add -A` fail
// in its view, "must be run in a work tree").
func unsetModuleWorktrees(tmp string) error {
	paths, err := topModules(tmp)
	if err != nil {
		return err
	}
	for _, rel := range paths {
		cmd := sessionCommand("git", "config", "-f", filepath.Join(tmp, "modules", rel, "config"), "--unset-all", "core.worktree")
		cmd.Env = folderGitEnv(tmp)
		if out, err := cmd.CombinedOutput(); err != nil && cmd.ProcessState.ExitCode() != 5 {
			return fmt.Errorf("folder repository: unset core.worktree of module %s: %w: %s", rel, err, out)
		}
	}
	return nil
}

// topModules: the top-level submodule repositories below REPO/modules (a
// directory holding HEAD and config; a module's name may hold '/').
func topModules(repo string) ([]string, error) {
	mods := filepath.Join(repo, "modules")
	if !fileExists(mods) {
		return nil, nil
	}
	var paths []string
	err := filepath.WalkDir(mods, func(path string, d fs.DirEntry, err error) error {
		if err != nil || !d.IsDir() || path == mods {
			return err
		}
		if fileExists(filepath.Join(path, "HEAD")) && fileExists(filepath.Join(path, "config")) {
			rel, _ := filepath.Rel(mods, path)
			paths = append(paths, rel)
			return filepath.SkipDir
		}
		return nil
	})
	return paths, err
}

// mergeLayerDir writes into dst the directory rel as an overlay of layers
// (top first, as Lowers) shows it: layers are applied bottom up; a whiteout
// (0/0 character device or .wh.<name>) removes the name, an opaque directory
// (trusted. or user.overlay.opaque=y, or .wh..wh..opq) drops what lies below
// it, a later file replaces an earlier one. A layer where rel or one of its
// parents is a whiteout or not a directory drops everything below.
func mergeLayerDir(layers []string, rel, dst string) error {
	found := false
	for i := len(layers) - 1; i >= 0; i-- {
		l := layers[i]
		hidden := false
		for p := rel; ; p = filepath.Dir(p) {
			if layerHides(l, p) {
				hidden = true
			}
			if st, err := os.Lstat(filepath.Join(l, p)); err == nil && (!st.IsDir() || (p != rel && isOpaqueDir(filepath.Join(l, p)))) {
				hidden = true // replaced by a non-directory, or an opaque parent
			}
			if filepath.Dir(p) == "." {
				break
			}
		}
		src := filepath.Join(l, rel)
		st, err := os.Lstat(src)
		if hidden && err == nil && st.IsDir() {
			// An opaque parent: this layer's own copy is all there is.
			if err := os.RemoveAll(dst); err != nil {
				return err
			}
			hidden = false
		}
		if hidden {
			if err := os.RemoveAll(dst); err != nil {
				return err
			}
			found = false
			continue
		}
		if err != nil {
			continue
		}
		if isOpaqueDir(src) {
			if err := os.RemoveAll(dst); err != nil {
				return err
			}
		}
		if err := applyLayerDir(src, dst); err != nil {
			return err
		}
		found = true
	}
	if !found {
		return os.RemoveAll(dst)
	}
	return nil
}

// layerHides: layer l has a whiteout for path p, or p (a directory on the
// way) is a whiteout device there.
func layerHides(l, p string) bool {
	if st, err := os.Lstat(filepath.Join(l, p)); err == nil && isWhiteout(st) {
		return true
	}
	_, err := os.Lstat(filepath.Join(l, filepath.Dir(p), ".wh."+filepath.Base(p)))
	return err == nil
}

func isOpaqueDir(dir string) bool {
	buf := make([]byte, 8)
	for _, name := range []string{"trusted.overlay.opaque", "user.overlay.opaque"} {
		if n, err := unix.Lgetxattr(dir, name, buf); err == nil && n == 1 && buf[0] == 'y' {
			return true
		}
	}
	_, err := os.Lstat(filepath.Join(dir, ".wh..wh..opq"))
	return err == nil
}

// applyLayerDir applies one layer's directory src onto dst.
func applyLayerDir(src, dst string) error {
	if err := os.MkdirAll(dst, 0700); err != nil {
		return err
	}
	return filepath.WalkDir(src, func(path string, d fs.DirEntry, err error) error {
		if err != nil || path == src {
			return err
		}
		rel, _ := filepath.Rel(src, path)
		target := filepath.Join(dst, rel)
		name := d.Name()
		if name == ".wh..wh..opq" {
			return nil
		}
		if strings.HasPrefix(name, ".wh.") {
			return os.RemoveAll(filepath.Join(filepath.Dir(target), strings.TrimPrefix(name, ".wh.")))
		}
		st, err := os.Lstat(path)
		if err != nil {
			return err
		}
		if isWhiteout(st) {
			return os.RemoveAll(target)
		}
		if old, err := os.Lstat(target); err == nil && (!old.IsDir() || !d.IsDir()) {
			if err := os.RemoveAll(target); err != nil {
				return err
			}
		}
		switch {
		case d.IsDir():
			if isOpaqueDir(path) {
				if err := os.RemoveAll(target); err != nil {
					return err
				}
			}
			return os.MkdirAll(target, 0700)
		case st.Mode()&fs.ModeSymlink != 0:
			link, err := os.Readlink(path)
			if err != nil {
				return err
			}
			return os.Symlink(link, target)
		case st.Mode().IsRegular():
			data, err := os.ReadFile(path)
			if err != nil {
				return err
			}
			return os.WriteFile(target, data, st.Mode().Perm()|0600)
		}
		return nil // sockets, fifos, devices: nothing git keeps
	})
}

// copyObjects copies loose objects and packs (not info/, not quarantines).
func copyObjects(src, dst string) error {
	return filepath.WalkDir(src, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, _ := filepath.Rel(src, path)
		if rel == "info" || strings.HasPrefix(rel, "info/") || strings.Contains(rel, "incoming-") {
			if d.IsDir() {
				return filepath.SkipDir
			}
			return nil
		}
		target := filepath.Join(dst, rel)
		if d.IsDir() {
			return os.MkdirAll(target, 0700)
		}
		if _, err := os.Stat(target); err == nil {
			return nil
		}
		data, err := os.ReadFile(path)
		if err != nil {
			return err
		}
		return writeAtomic(target, data)
	})
}

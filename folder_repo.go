package main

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
	"errors"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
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

func (r *folderRecord) repoWork() string  { return r.Repo + "-work" }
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
		"\tauto = 0\n")
}

// sanitizeFolderRepo puts the engine's state back into the parts of REPO git
// reads as configuration or as a pointer elsewhere: config (from the
// template), objects/info/alternates (gitStore), no commondir, no grafts, no
// http-alternates; and it refuses a repository holding a symbolic link,
// which could make the engine's git read another folder's refs or objects.
// Run before every engine-side git run and at every mount.
func sanitizeFolderRepo(repo, emptyHooks string) error {
	if err := writeAtomic(filepath.Join(repo, "config"), folderRepoConfig(emptyHooks)); err != nil {
		return fmt.Errorf("folder repository %s: rewrite config: %w", repo, err)
	}
	if err := os.MkdirAll(filepath.Join(repo, "objects", "info"), 0700); err != nil {
		return err
	}
	if err := writeAtomic(filepath.Join(repo, "objects", "info", "alternates"), []byte(gitStore+"/objects\n")); err != nil {
		return fmt.Errorf("folder repository %s: rewrite alternates: %w", repo, err)
	}
	for _, name := range []string{"commondir", "info/grafts", "objects/info/grafts", "objects/info/http-alternates", "config.worktree"} {
		if err := os.Remove(filepath.Join(repo, name)); err != nil && !errors.Is(err, os.ErrNotExist) {
			return fmt.Errorf("folder repository %s: remove %s: %w", repo, name, err)
		}
	}
	return filepath.WalkDir(repo, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if d.Type()&fs.ModeSymlink != 0 {
			return fmt.Errorf("folder repository %s: %s is a symbolic link; the engine refuses to run git on it", repo, path)
		}
		// The git mount's fork leaves a whiteout (a 0/0 character device)
		// for every name removed through it, though its lower is empty
		// (measured: config.lock, packed-refs.lock, AUTO_MERGE.lock after an
		// agent's git run); engine-side git would then fail O_EXCL on the
		// lock. Over an empty lower a whiteout hides nothing: removed.
		if d.Type()&fs.ModeCharDevice != 0 {
			if info, err := d.Info(); err == nil && isWhiteout(info) {
				if err := os.Remove(path); err != nil && !errors.Is(err, os.ErrNotExist) {
					return err
				}
			}
		}
		return nil
	})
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

// folderGit is an engine-side git command on the folder's repository.
func folderGit(r *folderRecord, args ...string) *exec.Cmd {
	argv := append([]string{"-c", "core.hooksPath=" + r.EmptyHooks, "-c", "core.fsmonitor=false", "-c", "safe.directory=*"}, args...)
	cmd := sessionCommand("git", argv...)
	cmd.Env = folderGitEnv(r.Repo, r.alternates()...)
	cmd.Dir = "/"
	return cmd
}

// alternates: the canonical objects, and the objects a client sent with an
// off-line base (copied into the repository at create; kept for the engine).
func (r *folderRecord) alternates() []string {
	alt := []string{filepath.Join(r.Canonical, "objects")}
	if r.SentObjects != "" {
		alt = append(alt, filepath.Join(r.SentObjects, "objects"))
	}
	return alt
}

func folderGitOutput(r *folderRecord, args ...string) (string, error) {
	if err := sanitizeFolderRepo(r.Repo, r.EmptyHooks); err != nil {
		return "", err
	}
	cmd := folderGit(r, args...)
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
	for _, dir := range []string{filepath.Dir(filepath.Dir(r.Repo)), filepath.Dir(r.Repo), r.EmptyHooks, r.repoLower(), r.repoWork()} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			return err
		}
		if err := os.Chmod(dir, 0700); err != nil {
			return err
		}
	}
	if _, err := os.Stat(r.Repo); err != nil {
		tmp := r.Repo + ".tmp"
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
		if err := sanitizeFolderRepo(tmp, r.EmptyHooks); err != nil {
			return err
		}
		// The submodules' repositories (their `.git` files name
		// ../.git/modules/<path>): copied from the git directory of the
		// topmost lower that has one.
		for _, l := range r.Lowers {
			if st, err := os.Lstat(filepath.Join(l, ".git")); err == nil {
				if mods := filepath.Join(l, ".git", "modules"); st.IsDir() && fileExists(mods) {
					if out, err := exec.Command("cp", "-R", mods, filepath.Join(tmp, "modules")).CombinedOutput(); err != nil {
						return fmt.Errorf("folder repository: copy %s: %w: %s", mods, err, out)
					}
				}
				break
			}
		}
		if r.SentObjects != "" {
			if err := copyObjects(filepath.Join(r.SentObjects, "objects"), filepath.Join(tmp, "objects")); err != nil {
				return err
			}
		}
		saved := r.Repo
		r.Repo = tmp
		_, err := folderGitOutput(r, "read-tree", base)
		r.Repo = saved
		if err != nil {
			return err
		}
		killPoint("folder-create-repo")
		if err := os.Rename(tmp, r.Repo); err != nil {
			return err
		}
	}
	if err := linkSubmodules(r); err != nil {
		return err
	}
	return writeAtomic(filepath.Join(r.upper(), ".git"), []byte("gitdir: "+r.Repo+"\n"))
}

// linkSubmodules points every submodule checkout (top level) at its
// repository in the folder's repository: the snapshot's `<path>/.git` file
// names ../.git/modules/<path>, which no longer resolves once the root
// `.git` is a file. The upper gets `<path>/.git` = gitdir: <repo>/modules/<path>,
// and the module's core.worktree becomes <path_in_container>/<path> (the
// relative value counted from the old git directory).
func linkSubmodules(r *folderRecord) error {
	mods := filepath.Join(r.Repo, "modules")
	if !fileExists(mods) {
		return nil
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
	if err != nil {
		return err
	}
	for _, rel := range paths {
		gd := filepath.Join(mods, rel)
		// Unset: git then takes the directory holding the `.git` file, in the
		// sandbox and in the engine's views alike (measured: an absolute
		// <path_in_container>/<path> made the engine's `git add -A` fail
		// in its view, "must be run in a work tree").
		cmd := exec.Command("git", "config", "-f", filepath.Join(gd, "config"), "--unset-all", "core.worktree")
		cmd.Env = folderGitEnv(r.Repo)
		if out, err := cmd.CombinedOutput(); err != nil && cmd.ProcessState.ExitCode() != 5 {
			return fmt.Errorf("folder repository: unset core.worktree of module %s: %w: %s", rel, err, out)
		}
		if err := os.MkdirAll(filepath.Join(r.upper(), rel), 0755); err != nil {
			return err
		}
		if err := writeAtomic(filepath.Join(r.upper(), rel, ".git"), []byte("gitdir: "+gd+"\n")); err != nil {
			return err
		}
	}
	return nil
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

package engine

import (
	"errors"
	"os"
	"path/filepath"
	"syscall"
	"testing"
)

// Ruling F1 (design/one-folder.md): the service-side operations on a folder
// refuse a symlink the client placed instead of following it. Shapes from the
// independent review (reviews/independent-folder/REPORT.md 0a).

func undeleteFixture(t *testing.T) (*folderRecord, string) {
	d := t.TempDir()
	store := filepath.Join(d, "store")
	victim := filepath.Join(d, "engine")
	must(t, os.MkdirAll(filepath.Join(victim, "sub"), 0700))
	must(t, os.WriteFile(filepath.Join(victim, "engine-state.json"), []byte("ENGINE DATA\n"), 0600))
	must(t, os.MkdirAll(filepath.Join(store, "upper"), 0700))
	stamp := filepath.Join(store, "trash", "00000000000000000001-0")
	must(t, os.MkdirAll(filepath.Join(stamp, "d"), 0700))
	must(t, os.WriteFile(filepath.Join(stamp, "f"), []byte("AGENT CONTENT\n"), 0644))
	must(t, os.WriteFile(filepath.Join(stamp, "d", "g"), []byte("AGENT CONTENT\n"), 0644))
	return &folderRecord{ID: "x", Store: store, Pending: &folderPending{Op: "undelete"}}, victim
}

func must(t *testing.T, err error) {
	t.Helper()
	if err != nil {
		t.Fatal(err)
	}
}

func victimIntact(t *testing.T, victim string) {
	t.Helper()
	data, _ := os.ReadFile(filepath.Join(victim, "engine-state.json"))
	ents, _ := os.ReadDir(victim)
	if string(data) != "ENGINE DATA\n" || len(ents) > 2 {
		t.Errorf("the engine directory changed: engine-state.json=%q entries=%d", data, len(ents))
	}
}

func TestUndeleteRefusesSymlinkAtTemp(t *testing.T) {
	r, victim := undeleteFixture(t)
	must(t, os.Symlink(filepath.Join(victim, "engine-state.json"), filepath.Join(r.upper(), "f.undelete")))
	r.Pending.Paths = []string{"f"}
	err := folderUndelete(r)
	var refused *refusedPathError
	if !errors.As(err, &refused) || refused.Path != filepath.Join(r.upper(), "f.undelete") {
		t.Errorf("undelete: want a refusal naming upper/f.undelete, got %v", err)
	}
	victimIntact(t, victim)
}

func TestUndeleteRefusesSymlinkedParent(t *testing.T) {
	r, victim := undeleteFixture(t)
	must(t, os.Symlink(victim, filepath.Join(r.upper(), "d")))
	r.Pending.Paths = []string{"d/g"}
	err := folderUndelete(r)
	var refused *refusedPathError
	if !errors.As(err, &refused) || refused.Path != filepath.Join(r.upper(), "d") {
		t.Errorf("undelete: want a refusal naming upper/d, got %v", err)
	}
	victimIntact(t, victim)
}

func TestUndeleteRestores(t *testing.T) {
	r, _ := undeleteFixture(t)
	// A whiteout of the plain-file style the fork writes unprivileged.
	must(t, os.WriteFile(filepath.Join(r.upper(), ".wh.f"), nil, 0600))
	r.Pending.Paths = []string{"f", "d/g"}
	must(t, folderUndelete(r))
	for _, p := range []string{"f", "d/g"} {
		data, err := os.ReadFile(filepath.Join(r.upper(), p))
		if err != nil || string(data) != "AGENT CONTENT\n" {
			t.Errorf("%s: %q %v", p, data, err)
		}
	}
	if _, err := os.Lstat(filepath.Join(r.upper(), ".wh.f")); !errors.Is(err, os.ErrNotExist) {
		t.Errorf("the whiteout of f is still there: %v", err)
	}
}

func TestSanitizeRefusesObjectsSymlinkBeforeWriting(t *testing.T) {
	d := t.TempDir()
	repo := filepath.Join(d, "repo")
	victim := filepath.Join(d, "engine")
	must(t, os.MkdirAll(filepath.Join(victim, "info"), 0700))
	must(t, os.WriteFile(filepath.Join(victim, "info", "grafts"), []byte("ENGINE FILE\n"), 0600))
	must(t, os.MkdirAll(repo, 0700))
	must(t, os.Symlink(victim, filepath.Join(repo, "objects")))
	err := sanitizeFolderRepo(repo, filepath.Join(d, "hooks"))
	var refused *refusedPathError
	if !errors.As(err, &refused) || refused.Path != filepath.Join(repo, "objects") {
		t.Errorf("sanitize: want a refusal naming repo/objects, got %v", err)
	}
	if _, err := os.Stat(filepath.Join(victim, "info", "grafts")); err != nil {
		t.Errorf("victim/info/grafts removed: %v", err)
	}
	if _, err := os.Lstat(filepath.Join(victim, "info", "alternates")); !errors.Is(err, os.ErrNotExist) {
		t.Errorf("victim/info/alternates written: %v", err)
	}
}

func TestSanitizeRefusesConfigSymlink(t *testing.T) {
	d := t.TempDir()
	repo := filepath.Join(d, "repo")
	victim := filepath.Join(d, "engine.conf")
	must(t, os.WriteFile(victim, []byte("ENGINE\n"), 0600))
	must(t, os.MkdirAll(filepath.Join(repo, "objects", "info"), 0700))
	must(t, os.Symlink(victim, filepath.Join(repo, "config")))
	err := sanitizeFolderRepo(repo, filepath.Join(d, "hooks"))
	var refused *refusedPathError
	if !errors.As(err, &refused) {
		t.Errorf("sanitize: want a refusal, got %v", err)
	}
	if data, _ := os.ReadFile(victim); string(data) != "ENGINE\n" {
		t.Errorf("engine.conf changed: %q", data)
	}
}

func TestSanitizeRewrites(t *testing.T) {
	d := t.TempDir()
	repo := filepath.Join(d, "repo")
	must(t, os.MkdirAll(filepath.Join(repo, "objects", "info"), 0700))
	must(t, os.MkdirAll(filepath.Join(repo, "info"), 0700))
	for _, f := range []string{"commondir", "info/grafts", "objects/info/grafts", "objects/info/http-alternates", "config.worktree", "config"} {
		must(t, os.WriteFile(filepath.Join(repo, f), []byte("x\n"), 0600))
	}
	must(t, sanitizeFolderRepo(repo, "/hooks"))
	if data, _ := os.ReadFile(filepath.Join(repo, "config")); string(data) != string(folderRepoConfig("/hooks")) {
		t.Errorf("config: %q", data)
	}
	if data, _ := os.ReadFile(filepath.Join(repo, "objects", "info", "alternates")); string(data) != gitStore+"/objects\n" {
		t.Errorf("alternates: %q", data)
	}
	for _, f := range []string{"commondir", "info/grafts", "objects/info/grafts", "objects/info/http-alternates", "config.worktree"} {
		if _, err := os.Lstat(filepath.Join(repo, f)); !errors.Is(err, os.ErrNotExist) {
			t.Errorf("%s still there: %v", f, err)
		}
	}
}

// The engine sanitizes a repository that is mounted (shadow, rechain). The fork
// keeps a name's inode for the life of the mount, so replacing a file that is
// already right frees the inode behind it: on ext4 git's next index.lock got
// that number, and the container's git read an empty objects/info/alternates
// ("fatal: bad object HEAD"). A right file stays the same file; a wrong one,
// or one with another mode, is replaced.
func TestSanitizeKeepsRightFiles(t *testing.T) {
	repo := t.TempDir()
	must(t, sanitizeFolderRepo(repo, "/hooks"))
	for _, rel := range []string{"config", "objects/info/alternates"} {
		path := filepath.Join(repo, rel)
		before, err := os.Stat(path)
		must(t, err)
		right, err := os.ReadFile(path)
		must(t, err)
		// Held open, so the filesystem cannot give its number to a new file.
		held, err := os.Open(path)
		must(t, err)
		defer held.Close()
		must(t, sanitizeFolderRepo(repo, "/hooks"))
		after, err := os.Stat(path)
		must(t, err)
		if !os.SameFile(before, after) {
			t.Errorf("%s was right and was replaced", rel)
		}
		wrong := append([]byte{}, right...)
		wrong[0] ^= 1
		must(t, os.WriteFile(path, wrong, 0600))
		must(t, sanitizeFolderRepo(repo, "/hooks"))
		if data, _ := os.ReadFile(path); string(data) != string(right) {
			t.Errorf("%s of the same size kept wrong content %q", rel, data)
		}
		must(t, os.Chmod(path, 0666))
		must(t, sanitizeFolderRepo(repo, "/hooks"))
		st, err := os.Stat(path)
		must(t, err)
		if st.Mode().Perm() != 0600 {
			t.Errorf("%s keeps mode %v", rel, st.Mode())
		}
		// The mode is the writer's, not what the umask leaves of it.
		must(t, os.WriteFile(path, wrong, 0600))
		umask := syscall.Umask(0277)
		err = sanitizeFolderRepo(repo, "/hooks")
		syscall.Umask(umask)
		must(t, err)
		st, err = os.Stat(path)
		must(t, err)
		if st.Mode().Perm() != 0600 {
			t.Errorf("%s under umask 0277 has mode %v", rel, st.Mode())
		}
	}
}

// linkSubmodules writes <upper>/<module>/.git; the upper may be a lost
// folder's (restore), shaped by the agent.
func TestLinkSubmodulesRefusesSymlinkedModuleDir(t *testing.T) {
	d := t.TempDir()
	victim := filepath.Join(d, "engine")
	must(t, os.MkdirAll(victim, 0700))
	must(t, os.WriteFile(filepath.Join(victim, "engine-state.json"), []byte("ENGINE DATA\n"), 0600))
	r := &folderRecord{ID: "x", Store: filepath.Join(d, "store"), Git: &folderGit{Repo: filepath.Join(d, "repo")}}
	gd := filepath.Join(r.Git.Repo, "modules", "sub")
	must(t, os.MkdirAll(gd, 0700))
	must(t, os.WriteFile(filepath.Join(gd, "HEAD"), []byte("0000000000000000000000000000000000000000\n"), 0600))
	must(t, os.WriteFile(filepath.Join(gd, "config"), []byte("[core]\n"), 0600))
	must(t, os.MkdirAll(r.upper(), 0700))
	must(t, os.Symlink(victim, filepath.Join(r.upper(), "sub")))
	err := linkSubmodules(r)
	var refused *refusedPathError
	if !errors.As(err, &refused) || refused.Path != filepath.Join(r.upper(), "sub") {
		t.Errorf("linkSubmodules: want a refusal naming upper/sub, got %v", err)
	}
	if _, err := os.Lstat(filepath.Join(victim, ".git")); !errors.Is(err, os.ErrNotExist) {
		t.Errorf("victim/.git written: %v", err)
	}
	victimIntact(t, victim)
	// Without the link the module's .git file is written.
	must(t, os.Remove(filepath.Join(r.upper(), "sub")))
	must(t, linkSubmodules(r))
	if data, _ := os.ReadFile(filepath.Join(r.upper(), "sub", ".git")); string(data) != "gitdir: "+gd+"\n" {
		t.Errorf("upper/sub/.git: %q", data)
	}
}

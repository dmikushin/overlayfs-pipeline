package main

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

// gitViewFixture: a folder repository as the client leaves it, with a
// submodule's repository below modules/.
func gitViewFixture(t *testing.T) (*folderRecord, string) {
	t.Helper()
	d := t.TempDir()
	repo := filepath.Join(d, "p", "folders", "f.git")
	for _, dir := range []string{"refs/heads", "objects/info", "logs/refs", "modules/sub/refs/heads", "modules/sub/objects"} {
		if err := os.MkdirAll(filepath.Join(repo, dir), 0700); err != nil {
			t.Fatal(err)
		}
	}
	files := map[string]string{
		"HEAD": "1111111111111111111111111111111111111111\n", "index": "INDEX", "refs/heads/main": "2222222222222222222222222222222222222222\n",
		"logs/refs/stash": "stash log\n", "config": "[core]\n\tfsmonitor = touch /x\n", "commondir": "/elsewhere\n",
		"objects/info/alternates": "/elsewhere/objects\n", "modules/sub/HEAD": "3333333333333333333333333333333333333333\n",
		"modules/sub/config": "[extensions]\n\tpartialClone = origin\n", "modules/sub/index": "SUBINDEX",
	}
	for name, body := range files {
		if err := os.WriteFile(filepath.Join(repo, name), []byte(body), 0600); err != nil {
			t.Fatal(err)
		}
	}
	return &folderRecord{ID: "f", Repo: repo, EmptyHooks: filepath.Join(d, "hooks")}, d
}

// The engine's git view copies the state, never the client's configuration
// or pointers (ruling F3).
func TestFolderGitViewCopiesStateNotConfig(t *testing.T) {
	r, _ := gitViewFixture(t)
	view, err := buildFolderGitView(r)
	if err != nil {
		t.Fatal(err)
	}
	if view != r.gitView() || strings.HasPrefix(view, r.Repo+"/") {
		t.Fatalf("view %s is not the service's own directory", view)
	}
	for name, want := range map[string]string{"HEAD": "1111111111111111111111111111111111111111\n", "index": "INDEX",
		"refs/heads/main": "2222222222222222222222222222222222222222\n", "logs/refs/stash": "stash log\n",
		"modules/sub/HEAD": "3333333333333333333333333333333333333333\n", "modules/sub/index": "SUBINDEX"} {
		got, err := os.ReadFile(filepath.Join(view, name))
		if err != nil || string(got) != want {
			t.Errorf("view %s = %q, %v; want %q", name, got, err, want)
		}
	}
	for _, name := range []string{"config", "modules/sub/config"} {
		got, _ := os.ReadFile(filepath.Join(view, name))
		if string(got) != string(folderRepoConfig(r.EmptyHooks)) {
			t.Errorf("view %s is not the engine's template: %q", name, got)
		}
	}
	if _, err := os.Lstat(filepath.Join(view, "commondir")); err == nil {
		t.Errorf("view has the client's commondir")
	}
	alt, _ := os.ReadFile(filepath.Join(view, "objects", "info", "alternates"))
	if string(alt) != filepath.Join(r.Repo, "objects")+"\n" {
		t.Errorf("view alternates = %q", alt)
	}
	alt, _ = os.ReadFile(filepath.Join(view, "modules", "sub", "objects", "info", "alternates"))
	if string(alt) != filepath.Join(r.Repo, "modules", "sub", "objects")+"\n" {
		t.Errorf("view module alternates = %q", alt)
	}
}

// A symlink where the view reads (the index, a ref directory, a module)
// refuses the view, naming the path; nothing is read through it.
func TestFolderGitViewRefusesSymlinks(t *testing.T) {
	for _, link := range []string{"index", "refs/heads", "modules/sub/index", "logs"} {
		t.Run(strings.ReplaceAll(link, "/", "_"), func(t *testing.T) {
			r, d := gitViewFixture(t)
			outside := filepath.Join(d, "outside")
			if err := os.MkdirAll(outside, 0700); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(filepath.Join(outside, "stash"), []byte("ENGINE SECRET"), 0600); err != nil {
				t.Fatal(err)
			}
			p := filepath.Join(r.Repo, link)
			if err := os.RemoveAll(p); err != nil {
				t.Fatal(err)
			}
			if err := os.Symlink(outside, p); err != nil {
				t.Fatal(err)
			}
			_, err := buildFolderGitView(r)
			if err == nil || !strings.Contains(err.Error(), "symbolic link") {
				t.Fatalf("view over a symlinked %s: err=%v", link, err)
			}
		})
	}
}

// Writing back follows no symlink: a symlinked HEAD or objects directory
// refuses, naming the path, and nothing is written through it.
func TestFolderGitViewSyncBackNoFollow(t *testing.T) {
	r, d := gitViewFixture(t)
	view, err := buildFolderGitView(r)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(view, "HEAD"), []byte("4444444444444444444444444444444444444444\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(view, "objects", "ab"), 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(view, "objects", "ab", "cdef"), []byte("OBJ"), 0600); err != nil {
		t.Fatal(err)
	}
	victim := filepath.Join(d, "victim")
	if err := os.WriteFile(victim, []byte("ENGINE FILE"), 0600); err != nil {
		t.Fatal(err)
	}
	os.Remove(filepath.Join(r.Repo, "HEAD"))
	if err := os.Symlink(victim, filepath.Join(r.Repo, "HEAD")); err != nil {
		t.Fatal(err)
	}
	if err := syncBackFolderGitView(r, view); err == nil || !strings.Contains(err.Error(), "HEAD is or passes through a symbolic link") {
		t.Errorf("sync-back over a symlinked HEAD: err=%v", err)
	}
	if got, _ := os.ReadFile(victim); string(got) != "ENGINE FILE" {
		t.Errorf("sync-back wrote through the symlinked HEAD: victim=%q", got)
	}
	os.Remove(filepath.Join(r.Repo, "HEAD"))
	if err := syncBackFolderGitView(r, view); err != nil {
		t.Fatal(err)
	}
	if got, _ := os.ReadFile(filepath.Join(r.Repo, "HEAD")); string(got) != "4444444444444444444444444444444444444444\n" {
		t.Errorf("HEAD not written back: %q", got)
	}
	if got, _ := os.ReadFile(filepath.Join(r.Repo, "objects", "ab", "cdef")); string(got) != "OBJ" {
		t.Errorf("object not written back: %q", got)
	}
	// objects -> outside: refused, nothing written there.
	outside := filepath.Join(d, "outside-objects")
	if err := os.MkdirAll(outside, 0700); err != nil {
		t.Fatal(err)
	}
	os.RemoveAll(filepath.Join(r.Repo, "objects"))
	if err := os.Symlink(outside, filepath.Join(r.Repo, "objects")); err != nil {
		t.Fatal(err)
	}
	if err := syncBackFolderGitView(r, view); err == nil || !strings.Contains(err.Error(), "symbolic link") {
		t.Errorf("sync-back through a symlinked objects: err=%v", err)
	}
	if entries, _ := os.ReadDir(outside); len(entries) != 0 {
		t.Errorf("sync-back wrote into the symlink's target: %v", entries)
	}
}

// moduleConfigFixture: the independent review's submodule_config_exec.sh
// (reviews/independent-folder/probe): a folder repository whose
// modules/sub/config (written by the client) names a promisor remote with an
// ext:: transport, and a skip-worktree .gitignore whose blob is gone, so a
// check-ignore with GIT_DIR=modules/sub lazily fetches and runs the command.
const moduleConfigFixture = `set -eu
cd "$R"
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null
G="git -c user.name=a -c user.email=a@b -c protocol.file.allow=always"
mkdir subsrc && (cd subsrc && git init -q && echo ign > .gitignore && echo s > s.c && git add . && $G commit -qm s)
mkdir canon && (cd canon && git init -q && echo top > top.c && git add . && $G commit -qm t && $G submodule -q add "$R/subsrc" sub && $G commit -qm sub)
C=$(git -C canon rev-parse HEAD)
mkdir lower && git -C canon archive HEAD | tar -x -C lower && cp -r subsrc/.gitignore subsrc/s.c lower/sub/
R2=p/folders/f.git && mkdir -p $R2 && cp -r canon/.git/modules $R2/modules
echo $C > $R2/HEAD && mkdir -p $R2/refs/heads $R2/objects/info hooks
echo "$R/canon/.git/objects" > $R2/objects/info/alternates
printf '[core]\n\trepositoryformatversion = 0\n\tbare = false\n' > $R2/config
GIT_DIR=$R2 git read-tree $C
git config -f $R2/modules/sub/config --unset-all core.worktree || true
M=$R2/modules/sub
git config -f $M/config core.repositoryformatversion 1
git config -f $M/config extensions.partialClone origin
git config -f $M/config remote.origin.url "ext::sh -c touch% $R/EXECUTED_AS_SERVICE% >&2"
git config -f $M/config remote.origin.promisor true
git config -f $M/config protocol.ext.allow always
B=$(GIT_DIR=$M git rev-parse :.gitignore)
GIT_DIR=$M GIT_WORK_TREE=lower/sub git update-index --skip-worktree .gitignore
rm -f $M/objects/${B:0:2}/${B:2}
mkdir -p upper/sub work && echo out > upper/sub/out.o && echo "AGENT EDIT" > upper/sub/s.c && { mknod upper/sub/.gitignore c 0 0 2>/dev/null || rm -f lower/sub/.gitignore; } && echo "gitdir: $R/$R2" > upper/.git
echo $C
`

// The shadow job runs on the git view (runRechainScriptTo passes it as
// --git-dir): the client's module config is not there, so the command the
// review saw executed does not run. The control runs the same script on the
// repository itself and must execute it (the vector is live).
func TestFolderShadowOnViewIgnoresModuleConfig(t *testing.T) {
	fov := os.Getenv("FOLDER_TEST_FUSE")
	if fov == "" {
		t.Skip("FOLDER_TEST_FUSE (the fork's fuse-overlayfs) not set")
	}
	run := func(gitDir string) (string, bool) {
		d := t.TempDir()
		cmd := exec.Command("bash", "-c", moduleConfigFixture)
		cmd.Env = append(os.Environ(), "R="+d)
		out, err := cmd.CombinedOutput()
		if err != nil {
			t.Fatalf("fixture: %v %s", err, out)
		}
		c := strings.TrimSpace(string(out))
		c = c[strings.LastIndex(c, "\n")+1:]
		r := &folderRecord{ID: "f", Repo: filepath.Join(d, "p", "folders", "f.git"), EmptyHooks: filepath.Join(d, "hooks")}
		if gitDir == "view" {
			v, err := buildFolderGitView(r)
			if err != nil {
				t.Fatal(err)
			}
			gitDir = v
		} else {
			gitDir = r.Repo
		}
		sc := exec.Command("python3", "folder_rechain.py", "--mode", "shadow", "--upper", filepath.Join(d, "upper"), "--work", filepath.Join(d, "work"),
			"--old-lowers", filepath.Join(d, "lower"), "--new-lowers", filepath.Join(d, "lower"), "--store", filepath.Join(d, "canon", ".git", "objects"),
			"--new-base", c, "--scratch", filepath.Join(d, "scratch"), "--plan", filepath.Join(d, "plan"), "--fov", fov,
			"--git-dir", gitDir, "--hooks-dir", r.EmptyHooks, "--shadow-repo", filepath.Join(d, "shadow.git"),
			"--shadow-ref", "refs/x/shadow/f", "--folder", "f", "--published", c)
		so, _ := sc.CombinedOutput()
		_, err = os.Stat(filepath.Join(d, "EXECUTED_AS_SERVICE"))
		return string(so), err == nil
	}
	if out, ran := run("repo"); !ran {
		t.Fatalf("control: the shadow on the repository itself did not run the client's command; the vector is not live: %s", out)
	}
	if out, ran := run("view"); ran {
		t.Errorf("the shadow on the git view ran the client's command: %s", out)
	}
}

// The reviewer's probe zz_probe_commondir_race_test.go (reviews/independent-folder2/probe), ported to the
// request path it attacked: an agent rewrites `commondir` in its repository in a loop (on the host, past the
// git mount's protect=) to name a repository whose config runs a command through a promisor remote, while the
// channel translates `agent explain OID`. The translation runs git on a git view of its own, which never holds
// commondir, so the command never runs; a commit of the folder is still found.
func TestAgentRequestIgnoresCommondirRace(t *testing.T) {
	r, d := gitViewFixture(t)
	gitT := func(args ...string) string {
		c := exec.Command("git", args...)
		c.Env = append(os.Environ(), "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_SYSTEM=/dev/null")
		out, err := c.CombinedOutput()
		if err != nil {
			t.Fatalf("%v: %v %s", args, err, out)
		}
		return strings.TrimSpace(string(out))
	}
	canon := filepath.Join(d, "canon")
	gitT("init", "-q", "--bare", canon)
	tree := gitT("--git-dir", canon, "hash-object", "-w", "-t", "tree", "/dev/null")
	commit := gitT("--git-dir", canon, "-c", "user.name=a", "-c", "user.email=a@b", "commit-tree", tree, "-m", "c")
	r.Canonical = canon
	must(t, os.Remove(filepath.Join(r.Repo, "commondir")))
	evil := filepath.Join(d, "evil")
	gitT("init", "-q", "--bare", evil)
	marker := filepath.Join(d, "EXECUTED_AS_SERVICE")
	for _, kv := range [][2]string{{"core.repositoryformatversion", "1"}, {"extensions.partialClone", "origin"},
		{"remote.origin.url", "ext::sh -c touch% " + marker + "% >&2"}, {"remote.origin.promisor", "true"}, {"protocol.ext.allow", "always"}} {
		gitT("config", "-f", filepath.Join(evil, "config"), kv[0], kv[1])
	}
	stop := make(chan struct{})
	done := make(chan struct{})
	go func() { // the agent
		defer close(done)
		for {
			select {
			case <-stop:
				return
			default:
			}
			_ = os.WriteFile(filepath.Join(r.Repo, "commondir.tmp"), []byte(evil+"\n"), 0600)
			_ = os.Rename(filepath.Join(r.Repo, "commondir.tmp"), filepath.Join(r.Repo, "commondir"))
		}
	}()
	missing := "1111111111111111111111111111111111111111"
	n := 0
	for ; n < 200; n++ {
		if _, _, err := agentTranslate(nil, r, []string{"explain", missing}); err == nil {
			t.Fatalf("explain of a commit the folder does not have was accepted")
		}
		if _, err := os.Stat(marker); err == nil {
			break
		}
	}
	close(stop)
	<-done
	if _, err := os.Stat(marker); err == nil {
		t.Fatalf("the agent's commondir made the engine run its command (after %d requests)", n)
	}
	argv, _, err := agentTranslate(nil, r, []string{"explain", commit})
	if err != nil || len(argv) != 2 || argv[1] != commit {
		t.Fatalf("explain of a commit the folder has: %v %v", argv, err)
	}
	if views, _ := filepath.Glob(filepath.Join(filepath.Dir(r.gitView()), "*.request-*")); len(views) != 0 {
		t.Errorf("request views left behind: %v", views)
	}
}

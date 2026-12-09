package main

import (
	"math/rand"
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
	return &folderRecord{ID: "f", Repo: repo, EmptyHooks: filepath.Join(d, "hooks"), MaxUpperBytes: 64 << 20}, d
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
	// Ruling F8: the view borrows objects only from service-owned
	// repositories (the shadow repository; for a module, the lowers' copies
	// too), never from the repository the client writes.
	alt, _ := os.ReadFile(filepath.Join(view, "objects", "info", "alternates"))
	if string(alt) != filepath.Join(r.shadowRepo(), "objects")+"\n" {
		t.Errorf("view alternates = %q", alt)
	}
	alt, _ = os.ReadFile(filepath.Join(view, "modules", "sub", "objects", "info", "alternates"))
	if string(alt) != filepath.Join(r.shadowRepo(), "objects")+"\n" {
		t.Errorf("view module alternates = %q", alt)
	}
}

// TestFolderJobViewReadsNoClientObjects: the review's objects-symlink race,
// second half (N6): the client links a loose-object directory of its
// repository to another folder's (objects/ab -> <other>/objects/ab); a job's
// git on the view must not reach that object. On folder-all4 the view's
// alternates named the client's objects directory and git printed the other
// folder's secret.
func TestFolderJobViewReadsNoClientObjects(t *testing.T) {
	r, d := gitViewFixture(t)
	other := filepath.Join(d, "other.git")
	run := func(dir string, stdin string, args ...string) (string, error) {
		cmd := exec.Command("git", args...)
		cmd.Env = append(os.Environ(), "GIT_DIR="+dir, "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_SYSTEM=/dev/null")
		cmd.Stdin = strings.NewReader(stdin)
		out, err := cmd.Output()
		return strings.TrimSpace(string(out)), err
	}
	if _, err := run(other, "", "init", "-q", "--bare", other); err != nil {
		t.Fatal(err)
	}
	oid, err := run(other, "OTHER FOLDER SECRET\n", "hash-object", "-w", "--stdin")
	if err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(filepath.Join(other, "objects", oid[:2]), filepath.Join(r.Repo, "objects", oid[:2])); err != nil {
		t.Fatal(err)
	}
	// The shape is real: a repository borrowing the client's objects
	// directory (what the jobs' view did on folder-all4) reads the object.
	probe := filepath.Join(d, "probe.git")
	if _, err := run(probe, "", "init", "-q", "--bare", probe); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(probe, "objects", "info", "alternates"), []byte(filepath.Join(r.Repo, "objects")+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if got, err := run(probe, "", "cat-file", "-p", oid); err != nil || got != "OTHER FOLDER SECRET" {
		t.Fatalf("fixture: borrowing the client's objects does not see the linked object: %q %v", got, err)
	}
	view, err := buildFolderGitView(r)
	if err != nil {
		t.Fatal(err)
	}
	if got, err := serviceGitOutput(r, view, "cat-file", "-p", oid); err == nil {
		t.Fatalf("a job's git on the view read the client's linked object: %q", got)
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
		r := &folderRecord{ID: "f", Repo: filepath.Join(d, "p", "folders", "f.git"), EmptyHooks: filepath.Join(d, "hooks"), MaxUpperBytes: 64 << 20}
		if gitDir == "view" {
			v, err := buildFolderGitView(r)
			if err != nil {
				t.Fatal(err)
			}
			gitDir = v
		} else {
			gitDir = r.Repo
		}
		sc := exec.Command("python3", "../../folder_rechain.py", "--mode", "shadow", "--upper", filepath.Join(d, "upper"), "--work", filepath.Join(d, "work"),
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
		if _, _, err := agentTranslate(nil, r, "testrequest", []string{"explain", missing}, nil, emptyPack(t)); err == nil {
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
	argv, _, err := agentTranslate(nil, r, "testrequest", []string{"explain", commit}, nil, emptyPack(t))
	if err != nil || len(argv) != 2 || argv[1] != commit {
		t.Fatalf("explain of a commit the folder has: %v %v", argv, err)
	}
	if views, _ := filepath.Glob(filepath.Join(filepath.Dir(r.gitView()), "*.request-*")); len(views) != 0 {
		t.Errorf("request views left behind: %v", views)
	}
}

// packOf: `git pack-objects --stdout` of REVS in GITDIR with EXTRA flags, as an open file.
func packOf(t *testing.T, gitdir string, revs string, extra ...string) *os.File {
	t.Helper()
	f, err := os.CreateTemp(t.TempDir(), "pack")
	must(t, err)
	t.Cleanup(func() { f.Close() })
	c := exec.Command("git", append([]string{"pack-objects", "--stdout", "-q"}, extra...)...)
	c.Env = append(os.Environ(), "GIT_DIR="+gitdir, "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_SYSTEM=/dev/null")
	var stderr strings.Builder
	c.Stdin, c.Stdout, c.Stderr = strings.NewReader(revs), f, &stderr
	if err := c.Run(); err != nil {
		t.Fatalf("pack-objects: %v %s", err, stderr.String())
	}
	_, err = f.Seek(0, 0)
	must(t, err)
	return f
}

// emptyPack: a valid pack with no object.
func emptyPack(t *testing.T) *os.File {
	t.Helper()
	d := t.TempDir()
	if out, err := exec.Command("git", "init", "-q", "--bare", d).CombinedOutput(); err != nil {
		t.Fatalf("%v %s", err, out)
	}
	return packOf(t, d, "")
}

// Ruling F3: the commit of `agent land/measure/explain` comes from the pack the client sent, imported with
// index-pack --strict into the request's view; the engine never reads the folder's object store in place.
func TestAgentRequestImportsClientPack(t *testing.T) {
	r, d := gitViewFixture(t)
	gitIn := func(gitdir string, stdin string, args ...string) string {
		c := exec.Command("git", args...)
		c.Env = append(os.Environ(), "GIT_DIR="+gitdir, "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_SYSTEM=/dev/null",
			"GIT_AUTHOR_NAME=a", "GIT_AUTHOR_EMAIL=a@b", "GIT_COMMITTER_NAME=a", "GIT_COMMITTER_EMAIL=a@b")
		var stderr strings.Builder
		c.Stdin, c.Stderr = strings.NewReader(stdin), &stderr
		out, err := c.Output()
		if err != nil {
			t.Fatalf("%v: %v %s", args, err, stderr.String())
		}
		return strings.TrimSpace(string(out))
	}
	canon := filepath.Join(d, "canon")
	if out, err := exec.Command("git", "init", "-q", "--bare", canon).CombinedOutput(); err != nil {
		t.Fatalf("%v %s", err, out)
	}
	baseBlob := gitIn(canon, strings.Repeat("canonical line\n", 200), "hash-object", "-w", "--stdin")
	baseTree := gitIn(canon, "100644 blob "+baseBlob+"\tbig\n", "mktree")
	base := gitIn(canon, "", "commit-tree", baseTree, "-m", "base")
	r.Canonical = canon
	must(t, os.WriteFile(filepath.Join(r.Repo, "objects", "info", "alternates"), []byte(filepath.Join(canon, "objects")+"\n"), 0600))
	must(t, os.Remove(filepath.Join(r.Repo, "commondir")))
	must(t, os.WriteFile(filepath.Join(r.Repo, "HEAD"), []byte(base+"\n"), 0600))
	// The agent's commit, only in the folder's repository.
	blob := gitIn(r.Repo, "agent edit\n", "hash-object", "-w", "--stdin")
	tree := gitIn(r.Repo, "100644 blob "+baseBlob+"\tbig\n100644 blob "+blob+"\tnew\n", "mktree")
	commit := gitIn(r.Repo, "", "commit-tree", tree, "-p", base, "-m", "agent")

	// Without the client's objects the engine does not find the commit: it does not read the repository's.
	if _, _, err := agentTranslate(nil, r, "testrequest", []string{"explain", commit}, nil, emptyPack(t)); err == nil || !strings.Contains(err.Error(), "is not in this folder's repository") {
		t.Fatalf("explain with an empty pack: want a refusal, got %v", err)
	}
	if _, _, err := agentTranslate(nil, r, "testrequest", []string{"land", commit}, nil, nil); err == nil || !strings.Contains(err.Error(), "no pack on descriptor 3") {
		t.Fatalf("land without a pack: want a refusal, got %v", err)
	}
	// The client's pack (as agentClient makes it: --revs --local) holds only the folder's own objects.
	argv, extra, err := agentTranslate(nil, r, "testrequest", []string{"land", commit}, nil, packOf(t, r.Repo, commit+"\n", "--revs", "--local"))
	if err != nil || len(extra) != 1 || argv[0] != "land" || argv[len(argv)-1] != commit {
		t.Fatalf("land with the client's pack: %v %v %v", argv, extra, err)
	}
	// The engine's pack for the landing holds the commit.
	check := filepath.Join(d, "check.git")
	if out, err := exec.Command("git", "init", "-q", "--bare", check).CombinedOutput(); err != nil {
		t.Fatalf("%v %s", err, out)
	}
	c := exec.Command("git", "index-pack", "--stdin")
	c.Env = append(os.Environ(), "GIT_DIR="+check, "GIT_ALTERNATE_OBJECT_DIRECTORIES="+filepath.Join(canon, "objects"))
	c.Stdin = extra[0]
	if out, err := c.CombinedOutput(); err != nil {
		t.Fatalf("index-pack of the engine's pack: %v %s", err, out)
	}
	if got := gitIn(check, "", "cat-file", "-t", commit); got != "commit" {
		t.Fatalf("the engine's pack lacks the commit: %q", got)
	}
	extra[0].Close()
	// A commit naming an object neither the pack nor the canonical objects hold: index-pack --strict refuses.
	broken := gitIn(r.Repo, "tree "+tree+"\nparent 1234567890123456789012345678901234567890\nauthor a <a@b> 1 +0000\ncommitter a <a@b> 1 +0000\n\nbroken\n",
		"hash-object", "-t", "commit", "-w", "--stdin")
	_, _, err = agentTranslate(nil, r, "testrequest", []string{"explain", broken}, nil, packOf(t, r.Repo, broken+"\n"))
	if err == nil || !strings.Contains(err.Error(), "index-pack --strict") {
		t.Fatalf("explain of a commit with a missing parent: want index-pack's refusal, got %v", err)
	}
	// Amendment N1: status carries no pack (the request names none, and one sent is refused).
	if argv, _, err := agentTranslate(nil, r, "testrequest", []string{"status"}, nil, nil); err != nil || argv[2] != "status" {
		t.Fatalf("status without a pack: %v %v", argv, err)
	}
	if _, _, err := agentTranslate(nil, r, "testrequest", []string{"status"}, nil, emptyPack(t)); err == nil || !strings.Contains(err.Error(), "carries no pack") {
		t.Fatalf("status with a pack: want a refusal, got %v", err)
	}
	// sync: the delivery is the request; its tips become the folder's head, and a pack less what the head
	// reaches (what agentClient sends next) is empty and accepted.
	if argv, _, err := agentTranslate(nil, r, "sync1", []string{"sync"}, []string{commit}, packOf(t, r.Repo, commit+"\n", "--revs", "--local")); err != nil || argv != nil {
		t.Fatalf("sync: %v %v", argv, err)
	}
	if head := folderHead(r); len(head) != 1 || head[0] != commit {
		t.Fatalf("folder head after sync: %v, want [%s]", head, commit)
	}
	again := packOf(t, r.Repo, commit+"\n^"+commit+"\n", "--revs", "--local")
	if empty, err := emptyPackFile(again.Name()); err != nil || !empty {
		t.Fatalf("the second sync's pack is not empty: %v %v", empty, err)
	}
	if _, _, err := agentTranslate(nil, r, "sync2", []string{"sync"}, []string{commit}, again); err != nil {
		t.Fatalf("empty sync: %v", err)
	}
	// The cap: a delivery that would take the shadow repository over it is refused whole.
	held := dirBytes(r.shadowRepo())
	r.MaxUpperBytes = held + 4096
	bigData := make([]byte, 1<<20)
	rand.New(rand.NewSource(1)).Read(bigData) // incompressible: its pack is about 1 MiB
	bigBlob := gitIn(r.Repo, string(bigData), "hash-object", "-w", "--stdin")
	bigTree := gitIn(r.Repo, "100644 blob "+bigBlob+"\tbig2\n", "mktree")
	bigCommit := gitIn(r.Repo, "", "commit-tree", bigTree, "-p", commit, "-m", "big")
	_, _, err = agentTranslate(nil, r, "sync3", []string{"sync"}, []string{bigCommit}, packOf(t, r.Repo, bigCommit+"\n^"+commit+"\n", "--revs", "--local"))
	if err == nil || !strings.Contains(err.Error(), "refused by the shadow repository's cap") {
		t.Fatalf("an over-cap sync: want the cap's refusal, got %v", err)
	}
	if after := dirBytes(r.shadowRepo()); after > r.shadowCap() {
		t.Fatalf("the shadow repository holds %d bytes after the refusal, cap %d", after, r.shadowCap())
	}
	if head := folderHead(r); len(head) != 1 || head[0] != commit {
		t.Fatalf("folder head after the refused sync: %v, want [%s]", head, commit)
	}
	// N1b: once the shadow holds the big blob (as a shadow of the untracked file records it), the same
	// delivery is charged only for what the shadow lacks (tree and commit) and fits the same room.
	gitIn(r.shadowRepo(), string(bigData), "hash-object", "-w", "--stdin")
	// Room for the tree, the commit and their pack's files (dirBytes counts 4 KiB blocks), far below the blob.
	r.MaxUpperBytes = dirBytes(r.shadowRepo()) + 64<<10
	if _, _, err := agentTranslate(nil, r, "sync4", []string{"sync"}, []string{bigCommit}, packOf(t, r.Repo, bigCommit+"\n^"+commit+"\n", "--revs", "--local")); err != nil {
		t.Fatalf("a sync whose big blob the shadow already holds: %v", err)
	}
	if after := dirBytes(r.shadowRepo()); after > r.shadowCap() {
		t.Fatalf("the shadow repository holds %d bytes after the deduplicated sync, cap %d", after, r.shadowCap())
	}
	if head := folderHead(r); len(head) != 1 || head[0] != bigCommit {
		t.Fatalf("folder head after the deduplicated sync: %v, want [%s]", head, bigCommit)
	}
	if left, _ := filepath.Glob(filepath.Join(r.shadowRepo(), "incoming-*")); len(left) != 0 {
		t.Errorf("incoming directories left behind: %v", left)
	}
	if views, _ := filepath.Glob(filepath.Join(filepath.Dir(r.gitView()), "*.request-*")); len(views) != 0 {
		t.Errorf("request views left behind: %v", views)
	}
}

// TestFolderRepoHeadReadsFilesOnly: the restore's HEAD-at-loss (review N4)
// comes from HEAD, the loose ref or packed-refs, never through a link and
// never from what a client's commondir names.
func TestFolderRepoHeadReadsFilesOnly(t *testing.T) {
	const a, b = "1111111111111111111111111111111111111111", "2222222222222222222222222222222222222222"
	d := t.TempDir()
	repo, evil := filepath.Join(d, "repo"), filepath.Join(d, "evil")
	for _, dir := range []string{repo + "/refs/heads", evil + "/refs/heads"} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			t.Fatal(err)
		}
	}
	write := func(p, s string) {
		if err := os.WriteFile(p, []byte(s), 0600); err != nil {
			t.Fatal(err)
		}
	}
	write(repo+"/HEAD", "ref: refs/heads/m\n")
	write(repo+"/commondir", evil+"\n")
	write(evil+"/refs/heads/m", b+"\n")
	write(repo+"/packed-refs", "# pack-refs with: peeled\n"+a+" refs/heads/m\n")
	if got := folderRepoHead(repo); got != a {
		t.Fatalf("packed ref: got %q, want %q (commondir must not be followed)", got, a)
	}
	write(repo+"/refs/heads/m", a+"\n")
	if got := folderRepoHead(repo); got != a {
		t.Fatalf("loose ref: got %q, want %q", got, a)
	}
	if err := os.Remove(repo + "/refs/heads/m"); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(evil+"/refs/heads/m", repo+"/refs/heads/m"); err != nil {
		t.Fatal(err)
	}
	if got := folderRepoHead(repo); got != "" {
		t.Fatalf("a symlinked ref was followed: got %q", got)
	}
	write(repo+"/HEAD", b+"\n")
	if got := folderRepoHead(repo); got != b {
		t.Fatalf("detached: got %q, want %q", got, b)
	}
}

// TestEmptyClientPackImports: the pack a request from outside a repository
// carries is a valid pack of no objects.
func TestEmptyClientPackImports(t *testing.T) {
	d := t.TempDir()
	if out, err := exec.Command("git", "init", "-q", "--bare", d).CombinedOutput(); err != nil {
		t.Fatalf("%v %s", err, out)
	}
	f, err := emptyClientPack()
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	cmd := exec.Command("git", "--git-dir", d, "index-pack", "--strict", "--stdin")
	cmd.Stdin = f
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("index-pack of the empty pack: %v %s", err, out)
	}
}

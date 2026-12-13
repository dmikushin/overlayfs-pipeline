package engine

// Git-dir files the format corpus excluded until a case could build a
// repository (tests/formats/README.md Excluded: git HEAD, git config, git
// alternates). The writers are the production ones: buildFolderRepo and
// deliverClientPack. rechain marker still has no writer of that name; plan.json
// is the rechain job's file and is not driven here.

import (
	"os"
	"os/exec"
	"path/filepath"
	"testing"
)

const corpusGitOID = "9cc987b222373126ac736ccc3074cd4c86f1443c"

func corpusGitCommit(t *testing.T, gitdir string) {
	t.Helper()
	run := func(args ...string) {
		t.Helper()
		cmd := exec.Command("git", args...)
		cmd.Env = append(os.Environ(),
			"GIT_DIR="+gitdir,
			"GIT_CONFIG_GLOBAL=/dev/null",
			"GIT_CONFIG_SYSTEM=/dev/null",
			"GIT_AUTHOR_NAME=overlayfs-pipeline",
			"GIT_AUTHOR_EMAIL=overlayfs-pipeline@localhost",
			"GIT_AUTHOR_DATE=2026-12-08T10:00:00Z",
			"GIT_COMMITTER_NAME=overlayfs-pipeline",
			"GIT_COMMITTER_EMAIL=overlayfs-pipeline@localhost",
			"GIT_COMMITTER_DATE=2026-12-08T10:00:00Z",
		)
		if out, err := cmd.CombinedOutput(); err != nil {
			t.Fatalf("%v: %v %s", args, err, out)
		}
	}
	run("init", "-q", "--bare", gitdir)
	cmd := exec.Command("git", "mktree")
	cmd.Env = append(os.Environ(), "GIT_DIR="+gitdir, "GIT_CONFIG_GLOBAL=/dev/null", "GIT_CONFIG_SYSTEM=/dev/null")
	tree, err := cmd.Output()
	if err != nil {
		t.Fatal(err)
	}
	if len(tree) == 0 || tree[len(tree)-1] != '\n' {
		t.Fatalf("mktree printed %q", tree)
	}
	commit := exec.Command("git", "commit-tree", string(tree[:len(tree)-1]), "-m", "corpus")
	commit.Env = append(os.Environ(),
		"GIT_DIR="+gitdir,
		"GIT_CONFIG_GLOBAL=/dev/null",
		"GIT_CONFIG_SYSTEM=/dev/null",
		"GIT_AUTHOR_NAME=overlayfs-pipeline",
		"GIT_AUTHOR_EMAIL=overlayfs-pipeline@localhost",
		"GIT_AUTHOR_DATE=2026-12-08T10:00:00Z",
		"GIT_COMMITTER_NAME=overlayfs-pipeline",
		"GIT_COMMITTER_EMAIL=overlayfs-pipeline@localhost",
		"GIT_COMMITTER_DATE=2026-12-08T10:00:00Z",
	)
	out, err := commit.Output()
	if err != nil {
		t.Fatal(err)
	}
	got := string(out)
	if got != corpusGitOID+"\n" {
		t.Fatalf("commit-tree printed %q, want %s (the dates and the empty tree pin it)", got, corpusGitOID)
	}
}

func corpusGitRecord(cfg *Config) *folderRecord {
	repo := filepath.Join(cfg.Projects, "p", "folders", "f.git")
	return &folderRecord{
		ID:    "f",
		Store: filepath.Join(cfg.Root, "folders", "f"),
		Git: &folderGit{
			Repo:       repo,
			EmptyHooks: filepath.Join(cfg.Projects, "p", "empty-hooks"),
			Canonical:  filepath.Join(cfg.Projects, "canon.git"),
		},
		MaxUpperBytes: 64 << 20,
	}
}

func corpusGitRepoFiles(t *testing.T, cfg *Config) []formatRecord {
	r := corpusGitRecord(cfg)
	corpusGitCommit(t, r.Git.Canonical)
	if err := os.MkdirAll(r.upper(), 0700); err != nil {
		t.Fatal(err)
	}
	if err := buildFolderRepo(r, corpusGitOID); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{
		corpusRec(t, "git-head", "<private>/<project>/folders/<id>.git/HEAD", filepath.Join(r.Git.Repo, "HEAD")),
		corpusRec(t, "git-config", "<private>/<project>/folders/<id>.git/config", filepath.Join(r.Git.Repo, "config")),
		corpusRec(t, "git-alternates", "<private>/<project>/folders/<id>.git/objects/info/alternates", filepath.Join(r.Git.Repo, "objects", "info", "alternates")),
		corpusRec(t, "folder-gitdir", "<store>/upper/.git", filepath.Join(r.upper(), ".git")),
	}
}

func corpusFolderHead(t *testing.T, cfg *Config) []formatRecord {
	r := corpusGitRecord(cfg)
	corpusGitCommit(t, r.Git.Canonical)
	if err := os.MkdirAll(r.upper(), 0700); err != nil {
		t.Fatal(err)
	}
	if err := buildFolderRepo(r, corpusGitOID); err != nil {
		t.Fatal(err)
	}
	pack := emptyPack(t)
	defer pack.Close()
	if err := deliverClientPack(r, r.Git.Canonical, "corpusreq", pack, []string{corpusGitOID}); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{
		corpusRec(t, "folder-head", "<private>/<project>/shadows/<id>.git/overlayfs-pipeline-folder-head",
			filepath.Join(r.shadowRepo(), folderHeadFile)),
	}
}

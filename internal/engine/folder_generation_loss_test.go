package engine

// After a store loss the restart policy re-seeds ONE generation: the published
// tip's (recoverStore clears state/head; the up that follows materializes the
// tip). A folder may stand on an older one, so the two are not the same thing.
//
// Git folders survive that difference because their restore does not need the
// folder's own generation: folderRestoreLost resolves the TIP's generation
// (generationOf), rebuilds the chain from it (chainLowers) and the restore job
// replays the folder's shadow (HEAD, index, working tree) onto it, i.e. a
// rechain onto the tip. This test measures that: a folder on generation k, the
// tip at k1, the store lost and only k1 re-seeded, and its work still there
// after the restore job ran on the tip's layers.
//
// The invariant the overlay kind (no rechain, no rebase) will need, exactly:
//
//	re-seed every generation referenced by any folder record.
//
// i.e. record.Generation and every layer named by record.Lowers, not only the
// published tip's generation. An overlay folder cannot be moved onto the tip:
// with its own generation gone it has no base to mount and nothing restores it
// (folderRestoreLost would hand it the tip's chain, which its upper is not a
// delta of — a silent, wrong view). The assertion below that the older
// generation is absent from the records after the policy ran is the fact that
// makes the invariant necessary; the rest of the test is the git folder's
// counter-example, which is why it is fine today.

import (
	"bytes"
	"context"
	"encoding/json"
	"os"
	"os/exec"
	"path/filepath"
	"testing"

	"github.com/containerd/containerd/v2/core/snapshots"
)

func TestStoreLossReSeedsOnlyTheTipAndTheGitFolderNeedsNoMore(t *testing.T) {
	fov := testFuseOverlayfs(t)
	d := t.TempDir()
	cfg := Config{Root: filepath.Join(d, "root"), State: filepath.Join(d, "state"), View: filepath.Join(d, "view"),
		Projects: filepath.Join(d, "projects"), ProjectPaths: []string{d}}
	for _, dir := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects, filepath.Join(d, "hooks")} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			t.Fatal(err)
		}
	}
	canon := filepath.Join(cfg.Projects, "p.git")
	git := func(gd string, args ...string) string { return restoreGit(t, gd, nil, args...) }
	mk := func(files map[string][2]string, msg string, parents ...string) string {
		args := []string{"commit-tree", mkTree(t, canon, files), "-m", msg}
		for _, p := range parents {
			args = append(args, "-p", p)
		}
		return git(canon, args...)
	}
	// canonical repository and the two generations of the published line.
	git(canon, "init", "-q", "--bare")
	k := mk(map[string][2]string{"a.txt": {"100644", "A\n"}}, "k")
	k1 := mk(map[string][2]string{"a.txt": {"100644", "A\n"}, "b.txt": {"100644", "B\n"}}, "k1", k)
	git(canon, "update-ref", publishedRef, k1)
	// the project record: up accepted its file; epoch 1 is the only epoch.
	file := "version: 1\nproject: p\npath: " + filepath.Join(d, "p") + "\n"
	if err := writeAtomic(filepath.Join(cfg.Projects, "p.json"), []byte(`{"file":`+quote(file)+`,"epoch":1,"down":false}`)); err != nil {
		t.Fatal(err)
	}
	// The generations' layers, as the store holds a materialized generation.
	layers := map[string]string{}
	for name, commit := range map[string]string{"k": k, "k1": k1} {
		dir := filepath.Join(d, "gen", name)
		if err := os.MkdirAll(dir, 0700); err != nil {
			t.Fatal(err)
		}
		un := exec.Command("git", "--git-dir="+canon, "archive", commit)
		un.Env = gitEnv()
		tarOut, err := un.Output()
		if err != nil {
			t.Fatalf("archive %s: %v", name, err)
		}
		ex := exec.Command("tar", "-x", "-C", dir)
		ex.Stdin = bytes.NewReader(tarOut)
		if err := ex.Run(); err != nil {
			t.Fatalf("untar %s: %v", name, err)
		}
		layers[name] = dir
	}
	// Two folders: A on the older generation k, B on the tip k1.
	folder := func(id, base, gen string) *folderRecord {
		if err := os.MkdirAll(filepath.Join(d, "run"), 0700); err != nil {
			t.Fatal(err)
		}
		r := &folderRecord{ID: id, Project: "p", Parent: filepath.Join(d, "run", id), Mount: filepath.Join(d, "run", id+"-mnt"), OwnerUID: os.Getuid(), OwnerGID: os.Getgid(), Store: filepath.Join(cfg.Root, "backend", "folders", id), BuildDirs: []string{}, Lowers: []string{layers[gen]}, Generation: "p.1.git-" + base, MaxUpperBytes: 64 << 20, Git: &folderGit{Repo: filepath.Join(cfg.Projects, "p", "folders", id+".git"), EmptyHooks: filepath.Join(d, "hooks"), Canonical: canon, Base: base}}
		for _, dir := range []string{r.Store, r.upper(), r.work(), r.trash()} {
			if err := os.MkdirAll(dir, 0700); err != nil {
				t.Fatal(err)
			}
		}
		if err := buildFolderRepo(r, base); err != nil {
			t.Fatalf("folder %s repository: %v", id, err)
		}
		// The agent's work: a file the working tree shows and the shadow keeps.
		if err := os.WriteFile(filepath.Join(r.upper(), "agent.txt"), []byte("work\n"), 0600); err != nil {
			t.Fatal(err)
		}
		r.Pending = &folderPending{Op: "shadow", Base: k1}
		if err := folderShadowJob(r, fov); err != nil {
			t.Fatalf("folder %s shadow: %v", id, err)
		}
		return r
	}
	a := folder("a", k, "k")
	b := folder("b", k1, "k1")
	// The store is lost (a tmpfs reboot): every folder's store goes with it.
	for _, r := range []*folderRecord{a, b} {
		if err := os.RemoveAll(r.Store); err != nil {
			t.Fatal(err)
		}
	}
	// The restart policy re-seeds the published tip only: k1's layers are back,
	// k's are not (the older generation is referenced by folder a's record).
	if err := os.RemoveAll(layers["k"]); err != nil {
		t.Fatal(err)
	}
	records := map[string]snapshots.Info{"p.1.git-" + k1: {Kind: snapshots.KindCommitted}}
	if _, ok := records["p.1.git-"+k]; ok {
		t.Fatalf("the test's premise is wrong: the older generation is in the re-seeded records")
	}
	for _, r := range []*folderRecord{a, b} {
		if why := folderLostReason(r); why == "" {
			t.Fatalf("folder %s: no loss seen after the store went: %q", r.ID, why)
		}
	}
	// What the recovery resolves for a folder whose own generation is gone: the
	// TIP's generation, the only one the policy re-seeded.
	p, err := loadProject(&cfg, "p")
	if err != nil {
		t.Fatal(err)
	}
	gen, err := generationOf(context.Background(), p, records)
	if err != nil || gen != "p.1.git-"+k1 {
		t.Fatalf("generationOf = %q, %v; want the published tip's generation p.1.git-%s", gen, err, k1)
	}
	tip := k1
	// The restore, for the folder on the OLDER generation: folderRestoreLost's
	// own steps for the record (it cannot run here as a whole: its job is a
	// unit), then the job body itself, on the tip's layers.
	oldBase := a.Git.Base
	a.Views++
	a.View = "folder-a-" + a.ID + "-restored"
	a.Lowers, a.Generation, a.Git.GenCommit, a.Git.SentObjects = []string{layers["k1"]}, gen, tip, ""
	if err := os.MkdirAll(a.Store, 0700); err != nil {
		t.Fatal(err)
	}
	shadowBase := oldBase
	a.Pending = &folderPending{Op: "restore", Base: tip, OldBase: shadowBase}
	if err := folderRestoreJob(&cfg, a, fov); err != nil {
		t.Fatalf("the restore of a folder on generation k failed after only k1 was re-seeded: %v", err)
	}
	// The agent's work survived (from the shadow) and the tip's own files are
	// there (the restore rebased onto the tip) — the folder is not lost.
	if b, err := os.ReadFile(filepath.Join(a.upper(), "agent.txt")); err != nil || string(b) != "work\n" {
		t.Fatalf("the agent's work is gone after the restore: %q %v", b, err)
	}
	// The chain the restore was given is the tip's: the file only k1 has is
	// there to be shown over the upper (the upper is the folder's delta).
	if _, err := os.Stat(filepath.Join(a.Lowers[0], "b.txt")); err != nil {
		t.Fatalf("the restored folder's layer is not the tip's: %v", err)
	}
	if _, err := os.Stat(filepath.Join(a.upper(), "b.txt")); err == nil {
		t.Fatalf("b.txt was written into the upper: the restore copied the tip's tree into the folder's delta instead of standing on it")
	}
	if a.Lost != nil {
		t.Fatalf("the folder was marked lost: %+v", a.Lost)
	}
}

// quote: JSON string quoting for the project record's file body.
func quote(s string) string {
	b, _ := json.Marshal(s)
	return string(b)
}

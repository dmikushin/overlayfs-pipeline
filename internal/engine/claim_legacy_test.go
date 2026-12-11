package engine

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// A claim file that still holds an entry the retired worktree mode wrote is
// refused at load, naming the file and the entry, so an operator rewrites it;
// a claim file of plain directories loads and refuses an overlapping path as
// before. The isolation reads such a file too, so the refusal also shows
// through folderIsolation (see the scenario).
func TestClaimRefusesRetiredWorktreeEntry(t *testing.T) {
	dir := t.TempDir()
	cfg := &Config{State: filepath.Join(dir, "state"), Projects: filepath.Join(dir, "projects"), LockWaitSeconds: 5}
	if err := os.MkdirAll(cfg.Projects, 0700); err != nil {
		t.Fatal(err)
	}
	claimFile := filepath.Join(cfg.Projects, "other.claim")
	entry := "worktree:w-{name}-src:/srv/agents"
	data, _ := json.Marshal([]string{"/srv/other", entry})
	if err := os.WriteFile(claimFile, data, 0600); err != nil {
		t.Fatal(err)
	}
	err := claim(cfg, &projectFile{Project: "p", Path: "/srv/p"})
	if err == nil {
		t.Fatal("a claim file holding a retired worktree-mode entry was accepted")
	}
	msg := err.Error()
	// The file is named as its base: claims live in the projects directory,
	// which the path already shows.
	for _, want := range []string{filepath.Base(claimFile), entry, "retired worktree mode"} {
		if !strings.Contains(msg, want) {
			t.Fatalf("refusal %q does not name %q", msg, want)
		}
	}
	if _, ok := err.(usageError); !ok {
		t.Fatalf("refusal %T: it must fail the request as a usage error, not as a retry", err)
	}
	// The same up once the entry is removed: the plain directory still bounds
	// the new path, and with it out of the way the up proceeds.
	data, _ = json.Marshal([]string{"/srv/other"})
	if err := os.WriteFile(claimFile, data, 0600); err != nil {
		t.Fatal(err)
	}
	if err := claim(cfg, &projectFile{Project: "p", Path: "/srv/other/p"}); err == nil || !strings.Contains(err.Error(), "overlaps the claim of project other") {
		t.Fatalf("a path inside a plain claim: %v", err)
	}
	if err := claim(cfg, &projectFile{Project: "p", Path: "/srv/p"}); err != nil {
		t.Fatalf("a path beside the claims was refused: %v", err)
	}
}

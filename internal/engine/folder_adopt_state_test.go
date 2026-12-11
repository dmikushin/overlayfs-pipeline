package engine

// `folder -op adopt-state ID` is the service op folderAdoptStateOf
// (folder_adopt_worktree.go) asks to decide what the old worktree's adopt is:
// pending, adopted, other or absent. It is not in folderOps (no client names
// it); folderAdoptStateOf reaches it through the daemon, and 2e101c7 deleted
// the op and its case in folderCommand as unreachable, which left every adopt
// probing a command that no longer answered. These tests drive folderCommand.

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// adoptStateAsks runs `folder -config CONFIG -op adopt-state -id ID` through
// folderCommand and returns the object it prints for the client.
func adoptStateAsks(t *testing.T, configPath, id string) map[string]any {
	t.Helper()
	saved := os.Stdout
	r, w, err := os.Pipe()
	if err != nil {
		t.Fatal(err)
	}
	os.Stdout = w
	runErr := folderCommand(t.Context(), []string{"-config", configPath, "-op", "adopt-state", "-id", id})
	w.Close()
	os.Stdout = saved
	defer r.Close()
	if runErr != nil {
		t.Fatalf("folder -op adopt-state %s: %v", id, runErr)
	}
	var got map[string]any
	if err := json.NewDecoder(r).Decode(&got); err != nil {
		t.Fatalf("folder -op adopt-state %s printed no JSON object (%v): folderCommand has no case for the op", id, err)
	}
	return got
}

func adoptStateConfig(t *testing.T) (*Config, string) {
	t.Helper()
	dir := t.TempDir()
	configPath := filepath.Join(dir, "config.json")
	if err := initPipeline([]string{"-config", configPath,
		"-root", filepath.Join(dir, "root"), "-socket", filepath.Join(dir, "s", "control.sock"),
		"-state", filepath.Join(dir, "state"), "-view", filepath.Join(dir, "view")}); err != nil {
		t.Fatal(err)
	}
	cfg, err := loadConfig(configPath)
	if err != nil {
		t.Fatal(err)
	}
	return cfg, configPath
}

// No record: absent, which folderAdoptStateOf reads as "adopt it". Without
// the op the client got a usage error from folderCommand instead.
func TestFolderAdoptStateAbsent(t *testing.T) {
	_, configPath := adoptStateConfig(t)
	if got := adoptStateAsks(t, configPath, "nosech"); got["state"] != "absent" || got["id"] != "nosech" {
		t.Fatalf("adopt-state of an unknown folder: %v", got)
	}
}

// A create journal waits for the recovery pass: pending, and the client
// starts none on that answer.
func TestFolderAdoptStatePendingCreateJournal(t *testing.T) {
	cfg, configPath := adoptStateConfig(t)
	if err := os.MkdirAll(cfg.folderStateDir(), 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(folderCreatePath(cfg, "creating1"), []byte(`{"id":"creating1"}`), 0600); err != nil {
		t.Fatal(err)
	}
	got := adoptStateAsks(t, configPath, "creating1")
	if got["state"] != "pending" || !strings.Contains(fmt.Sprint(got["why"]), "create journal") {
		t.Fatalf("adopt-state with a create journal: %v", got)
	}
}

package main

import (
	"encoding/json"
	"os"
	"strings"
	"testing"
	"time"
)

// One maintenance round drops the entries of the list of lost worktrees older
// than 30 days and keeps the newer ones.
func TestMaintenancePrunesWorktreesLost(t *testing.T) {
	cfg := &Config{State: t.TempDir(), LockTimeoutSeconds: 3}
	now := time.Now().UTC()
	var data []byte
	for _, e := range []worktreeLost{
		{Time: now.Add(-31 * 24 * time.Hour).Format(time.RFC3339), Project: "p", UID: "1", Name: "old"},
		{Time: now.Add(-29 * 24 * time.Hour).Format(time.RFC3339), Project: "p", UID: "1", Name: "recent"},
		{Time: now.Format(time.RFC3339), Project: "p", UID: "1", Name: "new"},
	} {
		line, _ := json.Marshal(e)
		data = append(append(data, line...), '\n')
	}
	if err := os.WriteFile(worktreesLostPath(cfg), data, 0600); err != nil {
		t.Fatal(err)
	}
	finishMaintenanceRound(cfg)
	got, err := os.ReadFile(worktreesLostPath(cfg))
	if err != nil {
		t.Fatal(err)
	}
	s := string(got)
	if strings.Contains(s, `"old"`) || !strings.Contains(s, `"recent"`) || !strings.Contains(s, `"new"`) {
		t.Fatalf("after one round the list is %q; want old dropped, recent and new kept", s)
	}
}

package engine

import (
	"os"
	"regexp"
	"strings"
	"testing"
)

// TestSkillExampleParses: the folder: keys of SKILL.md's project file example
// are accepted by parseProjectFile with the documented meaning, and the
// retired sandbox: section (replaced by workspace containers) and worktree:
// section (worktree mode, deleted) are refused.
func TestSkillExampleParses(t *testing.T) {
	data, err := os.ReadFile("../../skills/overlayfs-pipeline/SKILL.md")
	if err != nil {
		t.Fatal(err)
	}
	block := regexp.MustCompile(`(?m)^folder:.*\n(?:  .*\n)*`).Find(data)
	if block == nil {
		t.Fatal("SKILL.md's project file example has no folder: block")
	}
	dir := t.TempDir()
	cfg := Config{Root: dir, State: dir, View: dir, Projects: dir, ProjectPaths: []string{dir}}
	file, err := parseProjectFile(&cfg, append([]byte("version: 1\nproject: p\n"), block...))
	if err != nil {
		t.Fatalf("documented keys refused: %v\n%s", err, block)
	}
	p := &project{file: file}
	if got := p.folderLeaseIdle().Seconds(); got != defaultLeaseIdleSeconds {
		t.Fatalf("folder.lease_idle_seconds documented 300, parsed %v", got)
	}
	if _, err := parseProjectFile(&cfg, []byte("version: 1\nproject: p\nsandbox:\n  network: false\n")); err == nil || !strings.Contains(err.Error(), "sandbox") {
		t.Fatalf("retired sandbox: section accepted: %v", err)
	}
	// The retired worktree mode's section is refused the same way.
	if _, err := parseProjectFile(&cfg, []byte("version: 1\nproject: p\nworktree:\n  root: /x\n  name: w-{name}\n")); err == nil || !strings.Contains(err.Error(), "field worktree not found") {
		t.Fatalf("retired worktree: section accepted: %v", err)
	}
	if _, err := parseProjectFile(&cfg, []byte("version: 1\nproject: p\nfolder:\n  lease_idle_seconds: -1\n")); err == nil {
		t.Fatal("negative folder.lease_idle_seconds accepted")
	}
}

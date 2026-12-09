package main

import (
	"os"
	"regexp"
	"strings"
	"testing"
)

// TestSkillExampleParses: the folder: and sandbox: keys of SKILL.md's project
// file example are accepted by parseProjectFile with the documented meaning,
// and an unknown sandbox key is still refused.
func TestSkillExampleParses(t *testing.T) {
	data, err := os.ReadFile("../../skills/overlayfs-pipeline/SKILL.md")
	if err != nil {
		t.Fatal(err)
	}
	block := regexp.MustCompile(`(?m)^folder:.*\n(?:  .*\n)*sandbox:.*\n(?:  .*\n)*`).Find(data)
	if block == nil {
		t.Fatal("SKILL.md's project file example has no folder:/sandbox: block")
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
	if file.Sandbox == nil || file.Sandbox.Network {
		t.Fatalf("sandbox.network documented false, parsed %+v", file.Sandbox)
	}
	bad := strings.Replace(string(block), "sandbox:", "sandbox:\n  bogus: 1", 1)
	if _, err := parseProjectFile(&cfg, []byte("version: 1\nproject: p\n"+bad)); err == nil || !strings.Contains(err.Error(), "bogus") {
		t.Fatalf("unknown sandbox key accepted: %v", err)
	}
	if _, err := parseProjectFile(&cfg, []byte("version: 1\nproject: p\nfolder:\n  lease_idle_seconds: -1\n")); err == nil {
		t.Fatal("negative folder.lease_idle_seconds accepted")
	}
}

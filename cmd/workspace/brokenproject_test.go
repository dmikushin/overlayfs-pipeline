package main

import (
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"

	"github.com/containerd/containerd/v2/core/snapshots"
)

// The parse error of a project file with the retired landing: section.
const retiredLandingError = "field landing not found in type main.projectFile"

// brokenNeighbourFixture: stored projects p (its file loads) and q (its file
// carries the retired landing: and worktree: sections, so it does not).
func brokenNeighbourFixture(t *testing.T) *Config {
	t.Helper()
	cfg := statusFixture(t)
	cfg.Projects = filepath.Join(filepath.Dir(cfg.Root), "projects")
	if err := os.MkdirAll(cfg.Projects, 0700); err != nil {
		t.Fatal(err)
	}
	for name, file := range map[string]string{
		"p": "version: 1\nproject: p\n",
		"q": "version: 1\nproject: q\nlanding:\n  verify: tools/pipeline-verify.sh\nworktree:\n  root: /srv/wt\n",
	} {
		data, _ := json.Marshal(projectState{File: file, Epoch: 1})
		if err := os.WriteFile(filepath.Join(cfg.Projects, name+".json"), data, 0600); err != nil {
			t.Fatal(err)
		}
	}
	return cfg
}

// A pass over the projects serves the healthy neighbour and names the broken
// one; only the request for the broken project itself fails.
func TestBrokenProjectSkippedByPasses(t *testing.T) {
	cfg := brokenNeighbourFixture(t)
	loaded, broken, err := loadProjectsForPass(cfg, "test pass")
	if err != nil {
		t.Fatalf("a broken project failed the pass: %v", err)
	}
	if len(loaded) != 1 || loaded[0].name != "p" || !slices.Equal(broken, []string{"q"}) {
		t.Fatalf("loaded %v broken %v, want loaded [p] broken [q]", loaded, broken)
	}
	if _, err := loadProject(cfg, "q"); err == nil || !strings.Contains(err.Error(), retiredLandingError) {
		t.Fatalf("a request for q must fail with its parse error, got %v", err)
	}
	all, err := brokenProjects(cfg)
	if err != nil || len(all) != 1 || !strings.Contains(all["q"], retiredLandingError) || strings.Contains(all["q"], "\n") {
		t.Fatalf("brokenProjects = %v, %v; want q with its parse error on one line", all, err)
	}
}

// The sweep's roots: a broken project cannot name its generation, so every
// committed snapshot of it is protected; the sweep is not refused, and the
// snapshots of another project whose name only starts alike are not
// protected by it.
func TestBrokenProjectSnapshotsProtectedBySweep(t *testing.T) {
	cfg := brokenNeighbourFixture(t)
	committed := snapshots.Info{Kind: snapshots.KindCommitted}
	records := map[string]snapshots.Info{
		"q.1.git-aaaa":      committed,
		"flat-q.1.git-bbbb": committed,
		"q.1.git-cccc":      {Kind: snapshots.KindActive},
		"qq.1.git-dddd":     committed,
		"p.1.git-eeee":      committed,
	}
	roots, err := projectGenerations(context.Background(), cfg, records)
	if err != nil {
		t.Fatalf("a broken project failed the sweep's roots: %v", err)
	}
	if want := []string{"flat-q.1.git-bbbb", "q.1.git-aaaa"}; !slices.Equal(roots, want) {
		t.Fatalf("roots %v, want %v", roots, want)
	}
}

// status names the broken project with its error and not the healthy one.
func TestStatusNamesBrokenProject(t *testing.T) {
	cfg := brokenNeighbourFixture(t)
	facts, _ := runStatus(t, cfg)
	broken, ok := facts["broken_projects"].(map[string]any)
	if !ok || len(broken) != 1 || !strings.Contains(broken["q"].(string), retiredLandingError) {
		t.Fatalf("status broken_projects = %#v (errors %v), want q with its parse error", facts["broken_projects"], facts["errors"])
	}
}

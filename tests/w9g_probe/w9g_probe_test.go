//go:build testhooks

package engine

// W9G probe (a copy of internal/engine under ~/scratch/wst/w9g/probe, never
// the repository): Go's own startSpaceLoop, unmodified, on a fixture host.
// The sampler and setupJobCgroups read what w9g_env_probe.go's probePath
// makes of their literals (here an empty W9G_ROOT, the run's own paths);
// this file only lays the run around them.
//
// The ledger's state before the first tick is what C++'s
// space_loop_start + space_loop_once must reproduce: l.delegation (setupJobC
// groups' refusal), the folders booked, and the view publish wrote. ctx ends
// when this test returns, which returns startSpaceLoop's goroutine at the top of
// its select before the first 5 s tick: no second iteration and no episode,
// which is the one iteration the port takes (measured on the compact fixture,
// where the view is not short).
//
// Environment: W9G_FIXTURE (the store's directory tree, config.json in it),
// W9G_OUT (where go.json is written), W9G_ROOT (unused here: the run's mount
// namespace stands the fixture's host under Go's own paths, w9g_env_probe.go),
// W9G_LEAF_PROCS (the fixture leaf's cgroup.procs, appended with this pid).

import (
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"strconv"
	"testing"
)

func TestW9GProbe(t *testing.T) {
	out := os.Getenv("W9G_OUT")
	if out == "" {
		t.Fatalf("W9G_OUT names the directory the probe writes to")
	}
	dir := os.Getenv("W9G_FIXTURE")
	if dir == "" {
		t.Fatalf("W9G_FIXTURE names the fixture")
	}
	cfg, err := loadConfig(filepath.Join(dir, "config.json"))
	if err != nil {
		t.Fatalf("loadConfig: %v", err)
	}
	// The fixture leaf's cgroup.procs names this process beside the extra pid:
	// setupJobCgroups lists every pid that is not os.Getpid(), so the branch
	// it takes here is "the cgroup also holds pids <extra>", with the list
	// built by the engine's own loop over the file.
	if leaf := os.Getenv("W9G_LEAF_PROCS"); leaf != "" {
		data, err := os.ReadFile(leaf)
		if err != nil {
			t.Fatalf("read %s: %v", leaf, err)
		}
		if err := os.WriteFile(leaf, append(data, []byte(strconv.Itoa(os.Getpid())+"\n")...), 0); err != nil {
			t.Fatalf("write %s: %v", leaf, err)
		}
	}
	// setupJobCgroups, exactly as the daemon's start calls it: the fixture's
	// /proc/self/cgroup is the probe process's own leaf, written by the probe
	// script with this process's pid, so setupJobCgroups takes the
	// "already moved" arm (service = <that>/..) and writes nothing.
	theCgroups = setupJobCgroups()
	t.Logf("setupJobCgroups: service=%q err=%v", theCgroups.service, theCgroups.err)
	killableByOOM()
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	l := startSpaceLoop(ctx, cfg, "w9g-probe")
	view, err := json.Marshal(l.view())
	if err != nil {
		t.Fatalf("marshal view: %v", err)
	}
	wrote, err := os.ReadFile(spaceViewPath(cfg))
	if err != nil {
		t.Fatalf("read published view: %v", err)
	}
	rec := map[string]any{
		"delegation":       l.delegation,
		"service_cgroup":   serviceCgroup,
		"delegation_error": errString(theCgroups.err),
		"view":             string(append(view, '\n')),
		"published":        string(wrote),
		"live":             len(l.live),
	}
	b, err := json.MarshalIndent(rec, "", " ")
	if err != nil {
		t.Fatalf("marshal record: %v", err)
	}
	if err := os.WriteFile(filepath.Join(out, "go.json"), append(b, '\n'), 0o644); err != nil {
		t.Fatalf("write go.json: %v", err)
	}
}


package engine

// A folder's view (KindView, name folder-<id>-<n>) is the identity of its
// mount, and the folder's record is the only place that names it. The sweep
// used to keep it only through its default branch, as an "unmanaged
// non-committed snapshot" it does not understand, and Warned about one on
// every pass. planSweep now reads the folder records and protects the views
// they name by name; this test fails if that protection is lost -- the view
// would then be swept, which detaches a live folder's mount -- and it keeps
// checking that a view NO record names still falls to the default branch
// (kept, Warned), so the change did not widen into "sweep every view".

import (
	"context"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"

	"github.com/containerd/containerd/v2/core/snapshots"
)

// viewSweepFake: the records of a store as planSweep and sweep see them, and
// the names a sweep removed.
type viewSweepFake struct {
	snapshots.Snapshotter
	mu     sync.Mutex
	infos  map[string]snapshots.Info
	remove []string
}

func (f *viewSweepFake) Walk(ctx context.Context, fn snapshots.WalkFunc, filters ...string) error {
	f.mu.Lock()
	names := make([]string, 0, len(f.infos))
	for n := range f.infos {
		names = append(names, n)
	}
	infos := map[string]snapshots.Info{}
	for n, i := range f.infos {
		infos[n] = i
	}
	f.mu.Unlock()
	for _, n := range names {
		if err := fn(ctx, infos[n]); err != nil {
			return err
		}
	}
	return nil
}

func (f *viewSweepFake) Remove(ctx context.Context, key string) error {
	f.mu.Lock()
	defer f.mu.Unlock()
	if _, ok := f.infos[key]; !ok {
		return fmt.Errorf("remove %s: %w", key, os.ErrNotExist)
	}
	delete(f.infos, key)
	f.remove = append(f.remove, key)
	return nil
}

func (f *viewSweepFake) removed() []string {
	f.mu.Lock()
	defer f.mu.Unlock()
	return append([]string{}, f.remove...)
}

func viewSweepFixture(t *testing.T) (*Config, *viewSweepFake) {
	t.Helper()
	d := t.TempDir()
	cfg := &Config{Root: filepath.Join(d, "root"), State: filepath.Join(d, "state"), View: filepath.Join(d, "view"),
		Projects: filepath.Join(d, "projects"), ProjectPaths: []string{d}, SweepTimeoutSeconds: 5}
	for _, dir := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects, cfg.folderStateDir(), cfg.lockDir(), cfg.leaseDir()} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			t.Fatal(err)
		}
	}
	gen := "p.1.git-" + strings.Repeat("a", 40)
	f := &viewSweepFake{infos: map[string]snapshots.Info{
		gen:                                  {Name: gen, Kind: snapshots.KindCommitted},
		"p.1.git-" + strings.Repeat("b", 40): {Name: "p.1.git-" + strings.Repeat("b", 40), Kind: snapshots.KindCommitted},
		"folder-f-1":                         {Name: "folder-f-1", Kind: snapshots.KindView, Parent: gen},
		"nobodys-view-1":                     {Name: "nobodys-view-1", Kind: snapshots.KindView, Parent: gen},
	}}
	// The folder's record: id f, its view folder-f-1.
	rec := map[string]any{"id": "f", "project": "p", "view": "folder-f-1", "views": 1,
		"store": filepath.Join(cfg.Root, "folders", "f"), "repo": filepath.Join(cfg.Projects, "p", "folders", "f.git"),
		"lowerers": []string{}, "lowers": []string{gen}, "base": strings.TrimPrefix(gen, "p.1.git-")}
	if err := writeAtomic(folderRecordPath(cfg, "f"), mustJSON(t, rec)); err != nil {
		t.Fatal(err)
	}
	return cfg, f
}

func mustJSON(t *testing.T, v any) []byte {
	t.Helper()
	b, err := json.Marshal(v)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

func TestFolderViewIsASweepRootByName(t *testing.T) {
	cfg, f := viewSweepFixture(t)
	ctx := context.Background()
	gen := "p.1.git-" + strings.Repeat("a", 40)
	plan, err := planSweep(ctx, cfg, f, []string{gen}, false)
	if err != nil {
		t.Fatalf("planSweep: %v", err)
	}
	// The record's view is protected BY NAME, with the folder in the reason.
	// Before this change the reason was "unmanaged view" (the default branch):
	// the protection was an accident of not understanding the snapshot, and the
	// sweep said so on every pass.
	if got := plan.keep["folder-f-1"]; got != "folder f view" {
		t.Fatalf("the view folder-f-1 a folder record names has reason %q, want %q: a sweep would keep it only by the "+
			"default branch it Warns about, and a change to that branch would sweep a live folder's mount", got, "folder f view")
	}
	if got := plan.keep["nobodys-view-1"]; !strings.HasPrefix(got, "unmanaged") {
		t.Fatalf("a view NO record names has reason %q, want the default branch's %q: the change must not sweep views "+
			"the engine does not reference either", got, "unmanaged ...")
	}
	for _, name := range plan.order {
		if name == "folder-f-1" || name == "nobodys-view-1" {
			t.Fatalf("the plan would remove %s", name)
		}
	}
	// And the sweep itself leaves them: apply it and read what went.
	if _, err := sweep(ctx, cfg, f, []string{gen}, true, false, func(string) {}); err != nil {
		t.Fatalf("sweep: %v", err)
	}
	for _, name := range f.removed() {
		if name == "folder-f-1" {
			t.Fatalf("the sweep removed the view a folder record names: the folder's mount is detached")
		}
	}
	if _, ok := f.infos["folder-f-1"]; !ok {
		t.Fatalf("the view a folder record names is gone after a sweep")
	}
}

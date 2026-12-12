package engine

// A folder on an OVERLAY base (OVERLAY-DESIGN O2/O3): the create takes the
// base's current version from the base kind -- the version key and the layers
// of that version -- and never walks the git published line, which an overlay
// base does not have. Measured before this fix: `folder create` on an overlay
// base died with
//   published line: git rev-parse --verify refs/heads/published^{commit}:
//   fork/exec /usr/bin/git: no such file or directory
// because the create path resolved the base as a git commit unconditionally.

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestFolderCreateOnAnOverlayBaseTakesItsCurrentVersion(t *testing.T) {
	d := t.TempDir() // the pipeline's own directory (not a project path)
	cfg := &Config{Root: filepath.Join(d, "root"), State: filepath.Join(d, "state"), View: filepath.Join(d, "view"),
		Projects: filepath.Join(d, "projects"), ProjectPaths: []string{filepath.Dir(d)}, Socket: filepath.Join(d, "plugin.sock")}
	for _, dir := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects, cfg.folderStateDir(), cfg.lockDir()} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			t.Fatal(err)
		}
	}
	// The snapshotter the create dials: the engine's own, served in this process.
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	l, err := net.ListenUnix("unix", &net.UnixAddr{Name: cfg.Socket, Net: "unix"})
	if err != nil {
		t.Fatal(err)
	}
	served := make(chan error, 1)
	go func() { served <- serveOn(ctx, cfg, l) }()
	sn, closeSn, err := dial(cfg)
	if err != nil {
		t.Fatalf("dial the in-process snapshotter: %v", err)
	}
	defer closeSn()
	// The base: an overlay project with one version, ov.1.dir-1, in the store.
	// A project path of its own, beside the pipeline's directory and under the
	// allowed prefix, which may not be the pipeline's own.
	proj := filepath.Join(filepath.Dir(d), "proj-"+filepath.Base(d), "p")
	file := "version: 1\nproject: ov\npath: " + proj + "\n"
	if err := writeAtomic(filepath.Join(cfg.Projects, "ov.json"), mustJSON(t, map[string]any{"file": file, "epoch": 1, "kind": overlayKindName})); err != nil {
		t.Fatal(err)
	}
	if err := saveOverlayVersions(cfg, "ov", &overlayVersions{Versions: []overlayVersion{{N: 1, Key: "ov.1.dir-1"}}}); err != nil {
		t.Fatal(err)
	}
	// The version's snapshot: prepared under a key of its own, committed as
	// ov.1.dir-1 (the base kind's name for version 1 of ov).
	if _, err := sn.Prepare(ctx, "v1", ""); err != nil {
		t.Fatalf("prepare the version's snapshot: %v", err)
	}
	if err := sn.Commit(ctx, "ov.1.dir-1", "v1"); err != nil {
		t.Fatalf("commit the version's snapshot: %v", err)
	}
	// The resolution the create runs for an overlay base: the version key and its
	// layers, no repository, no published line. (folderCreate itself is not
	// driven here: its prepare job is a unit of the service's manager. The
	// acceptance mode --only overlay drives the whole create.)
	p, err := loadProject(cfg, "ov")
	if err != nil {
		t.Fatal(err)
	}
	bk, err := kindOf(p)
	if err != nil {
		t.Fatal(err)
	}
	if bk.Kind() != overlayKindName {
		t.Fatalf("the base's kind is %q, want overlay", bk.Kind())
	}
	t.Run("concurrent pins", func(t *testing.T) {
		// The fixture uses the same pin publication as folderCreate, without
		// the service user manager needed by its later mount job.
		cfg.LockTimeoutSeconds = 5
		const workers = 8
		start := make(chan struct{})
		for i := range workers {
			t.Run(fmt.Sprint(i), func(t *testing.T) {
				t.Parallel()
				<-start
				id := fmt.Sprintf("concurrent-%d", i)
				r := &folderRecord{ID: id, Project: "ov", Kind: overlayKindName, View: "folder-" + id + "-1", PathInContainer: proj}
				gen, err := pinOverlayFolder(ctx, cfg, sn, r, "")
				if err != nil || gen != "ov.1.dir-1" {
					t.Fatalf("pin overlay version: %q, %v", gen, err)
				}
				data, err := os.ReadFile(folderCreatePath(cfg, id))
				if err != nil {
					t.Fatal(err)
				}
				var journal folderRecord
				if err := json.Unmarshal(data, &journal); err != nil || journal.Generation != gen {
					t.Fatalf("durable pin: %q, %v", journal.Generation, err)
				}
			})
		}
		close(start)
	})
	r := &folderRecord{ID: "f1", Project: "ov", Kind: (overlayFolder{}).Kind(), Store: filepath.Join(cfg.Root, "folders", "f1"),
		Views: 1, View: "folder-f1-1", Parent: filepath.Join(cfg.foldersDir(), "f1")}
	gen, err := overlayCreateBase(ctx, cfg, sn, p, r, "")
	if err != nil {
		t.Fatalf("the create's base resolution for an overlay base: %v", err)
	}
	if gen != "ov.1.dir-1" || r.Generation != gen {
		t.Fatalf("the folder pins %q (record: %q), want the base's current version ov.1.dir-1", gen, r.Generation)
	}
	// The lowers are the version's layers as the store holds them: directories
	// under the store (the snapshotter names them by id, not by the record's key).
	if len(r.Lowers) == 0 {
		t.Fatalf("the folder has no lowers: the version's layers were not resolved")
	}
	for _, l := range r.Lowers {
		if st, err := os.Stat(l); err != nil || !st.IsDir() {
			t.Fatalf("layer %q: %v", l, err)
		}
		if !strings.HasPrefix(l, cfg.Root+string(os.PathSeparator)) {
			t.Fatalf("layer %q is not inside the store %s", l, cfg.Root)
		}
	}
	if r.Git != nil {
		t.Fatalf("an overlay folder's record carries a git part: %+v", r.Git)
	}
	if r.Pending == nil || r.Pending.Op != "prepare" || r.Pending.Base != gen {
		t.Fatalf("the folder's pending is %+v, want prepare on %s", r.Pending, gen)
	}
	// --base names a commit, which an overlay base has none of: refused by name.
	if _, err := overlayCreateBase(ctx, cfg, sn, p, r, strings.Repeat("a", 40)); err == nil ||
		!strings.Contains(err.Error(), "overlay base") {
		t.Fatalf("--base on an overlay base: %v, want a refusal naming the overlay base", err)
	}
	// The snapshotter stops before the test returns: its own goroutine still
	// walking the store while t.TempDir removes it left the cleanup with a
	// closed descriptor (measured: unlinkat EBADF, only when the suite ran).
	cancel()
	select {
	case err := <-served:
		if err != nil && !errors.Is(err, context.Canceled) {
			t.Fatalf("the snapshotter stopped: %v", err)
		}
	case <-time.After(5 * time.Second):
		t.Fatalf("the in-process snapshotter did not stop within 5 s")
	}
}

// TestOverlayPrepareReportsAndMakesTheStoreDirs: the prepare job of an overlay
// folder (folder-job, the child of every create) makes the store's directories
// and prints its report, as the git kind's does: the create unmarshals that
// report and treats ” as a failed job.
func TestOverlayPrepareReportsAndMakesTheStoreDirs(t *testing.T) {
	d := t.TempDir()
	cfg := &Config{Root: filepath.Join(d, "root"), State: filepath.Join(d, "state"), View: filepath.Join(d, "view"),
		Projects: filepath.Join(d, "projects"), ProjectPaths: []string{filepath.Dir(d)}, Folders: filepath.Join(d, "run-folders")}
	for _, dir := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects, cfg.foldersDir()} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			t.Fatal(err)
		}
	}
	store := filepath.Join(cfg.Root, "folders", "f")
	r := &folderRecord{ID: "f", Project: "ov", Kind: "overlay", Store: store,
		Parent: filepath.Join(cfg.foldersDir(), "f"), Mount: filepath.Join(cfg.foldersDir(), "f", "p"),
		Views: 1, View: "folder-f-1", Pending: &folderPending{Op: "prepare", Base: "ov.1.dir-1"}}
	if err := os.MkdirAll(store, 0700); err != nil {
		t.Fatal(err)
	}
	// The report goes to stdout, as the job's caller reads it from there. A file,
	// not a pipe: a pipe whose ends are juggled around os.Stdout has left the
	// testing package's own directory walk with a closed descriptor (measured:
	// TempDir cleanup, unlinkat EBADF).
	out, err := os.CreateTemp(d, "report")
	if err != nil {
		t.Fatal(err)
	}
	defer os.Remove(out.Name())
	old := os.Stdout
	os.Stdout = out
	jobErr := folderPrepare(cfg, r, "/bin/true")
	os.Stdout = old
	if _, err := out.Seek(0, 0); err != nil {
		t.Fatal(err)
	}
	var report map[string]any
	decodeErr := json.NewDecoder(out).Decode(&report)
	out.Close()
	if jobErr != nil {
		t.Fatalf("the overlay kind's prepare: %v", jobErr)
	}
	if decodeErr != nil || report["mode"] != "prepare" {
		t.Fatalf("the overlay kind's prepare printed %v (%v), want a prepare report", report, decodeErr)
	}
	for _, dir := range []string{r.upper(), r.work(), r.trash()} {
		if st, err := os.Stat(dir); err != nil || !st.IsDir() {
			t.Fatalf("the prepare did not make %s: %v", dir, err)
		}
	}
}

// TestAgentChannelSyncSkipsAFolderWithoutARepository: the daemon's post-request
// hook opens the agent channel of every folder after a create (daemon.go
// agentChannelsPtr.sync). An overlay folder has no repository and no git part,
// and the sync dereferenced r.Git.Repo there: the daemon died right after the
// create, so the client never got its reply (O5: "create ... closed the
// connection without an exit status: EOF", with the folder created in the log
// one line before).
func TestAgentChannelSyncSkipsAFolderWithoutARepository(t *testing.T) {
	d := t.TempDir()
	cfg := &Config{Root: filepath.Join(d, "root"), State: filepath.Join(d, "state"), View: filepath.Join(d, "view"),
		Projects: filepath.Join(d, "projects"), ProjectPaths: []string{d}, Folders: filepath.Join(d, "run-folders")}
	for _, dir := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects, cfg.folderStateDir(), cfg.foldersDir()} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			t.Fatal(err)
		}
	}
	// An overlay record as the create writes it: kind overlay, a version pin,
	// no git part at all.
	r := &folderRecord{ID: "fov", Project: "ov", OwnerUID: 1000, OwnerGID: 1000, Kind: (overlayFolder{}).Kind(),
		Generation: "ov.1.dir-1", Store: cfg.folderStore("fov"), Parent: filepath.Join(cfg.foldersDir(), "fov"),
		Mount: filepath.Join(cfg.foldersDir(), "fov", "p"), Views: 1, View: "folder-fov-1",
		MaxUpperBytes: 64 << 20, TrashMaxBytes: 4 << 20, Created: "2026-01-01T00:00:00Z"}
	if err := saveFolder(cfg, r); err != nil {
		t.Fatal(err)
	}
	// And a git folder beside it, which must still get its channel attempt (the
	// sync keeps its behaviour for a folder that has a repository).
	g := &folderRecord{ID: "fgit", Project: "g", OwnerUID: 1000, OwnerGID: 1000, Kind: gitFolder{}.Kind(),
		Store: cfg.folderStore("fgit"), Parent: filepath.Join(cfg.foldersDir(), "fgit"),
		Mount: filepath.Join(cfg.foldersDir(), "fgit", "p"), Views: 1, View: "folder-fgit-1",
		Git: &folderGit{Repo: filepath.Join(cfg.foldersDir(), "fgit.git")}, MaxUpperBytes: 64 << 20,
		TrashMaxBytes: 4 << 20, Created: "2026-01-01T00:00:00Z"}
	if err := saveFolder(cfg, g); err != nil {
		t.Fatal(err)
	}
	ch := newAgentChannels(context.Background(), cfg, "/bin/true", nil)
	ch.sync() // must not panic
	if _, ok := ch.open["fov"]; ok {
		t.Fatalf("an agent channel was opened for a folder without a repository")
	}
	if _, ok := ch.open["fgit"]; ok {
		t.Fatalf("a channel was opened for a git folder whose directories do not exist yet (retried next sync)")
	}
}

// TestOverlayRecordHasNoShadowOrGitView: the generic paths that run for a folder
// of any kind must answer "no repository" instead of dereferencing the git part.
// Measured before: the folder pass panicked on r.Git.Repo (runFolderPass), and
// printFolder read r.Git fields for the text form of a create.
func TestOverlayRecordHasNoShadowOrGitView(t *testing.T) {
	r := &folderRecord{ID: "fov", Project: "ov", Kind: (overlayFolder{}).Kind(), Generation: "ov.1.dir-1",
		Store: t.TempDir(), Parent: t.TempDir(), Mount: filepath.Join(t.TempDir(), "p"), Views: 1, View: "folder-fov-1"}
	if got := r.shadowRepo(); got != "" {
		t.Fatalf("shadowRepo = %q, want none for a folder without a repository", got)
	}
	if got := r.gitView(); got != "" {
		t.Fatalf("gitView = %q, want none for a folder without a repository", got)
	}
	// The text form of the record (create without --json) must not panic.
	out, err := os.CreateTemp(t.TempDir(), "print")
	if err != nil {
		t.Fatal(err)
	}
	defer out.Close()
	old := os.Stdout
	os.Stdout = out
	printErr := printFolder(&Config{}, r, false)
	os.Stdout = old
	if printErr != nil {
		t.Fatalf("printFolder: %v", printErr)
	}
}

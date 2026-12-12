package engine

// The overlay kind of a base (OVERLAY-DESIGN O3), as far as it needs no
// service: the tar a client streams (its declared length and sha256 checked
// before anything is recorded), the version key, and the versions a sweep and a
// re-seed must keep.

import (
	"archive/tar"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/containerd/containerd/v2/core/snapshots"
	"github.com/containerd/errdefs"
	"golang.org/x/sys/unix"
)

// overlayBaseTestConfig is a Config with the directories the kind uses and a
// request timeout readIdle can honour.
func overlayBaseTestConfig(t *testing.T) *Config {
	t.Helper()
	dir := t.TempDir()
	cfg := &Config{Root: filepath.Join(dir, "root"), State: filepath.Join(dir, "state"), View: filepath.Join(dir, "view"),
		Projects: filepath.Join(dir, "projects"), ProjectPaths: []string{dir}, RequestTimeoutSeconds: 5}
	for _, d := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects} {
		if err := os.MkdirAll(d, 0700); err != nil {
			t.Fatal(err)
		}
	}
	return cfg
}

func TestOverlayArchiveAdmission(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	dir := overlayBaseDir(cfg, "old")
	if err := os.Mkdir(dir, 0700); err != nil {
		t.Fatal(err)
	}
	for name, data := range map[string]string{"1.tar": "abc", ".incoming-orphan": "de", "1.seeded": "marker"} {
		if err := os.WriteFile(filepath.Join(dir, name), []byte(data), 0600); err != nil {
			t.Fatal(err)
		}
	}
	if err := checkOverlayArchiveBudget(cfg.Projects, 2, 7, 5); err != nil {
		t.Fatalf("exact byte and entry boundary: %v", err)
	}
	if err := checkOverlayArchiveBudget(cfg.Projects, 3, 7, 6); err == nil || !strings.Contains(err.Error(), "byte budget") {
		t.Fatalf("excess bytes: %v", err)
	}
	if err := checkOverlayArchiveBudget(cfg.Projects, 2, 7, 4); err == nil || !strings.Contains(err.Error(), "entry budget") {
		t.Fatalf("excess entries: %v", err)
	}
	lock, err := admitOverlayArchive(cfg, 2, 7, 6)
	if err != nil {
		t.Fatal(err)
	}
	defer lock.Close()
	if second, err := admitOverlayArchive(cfg, 2, 7, 6); err == nil {
		second.Close()
		t.Fatal("second admission acquired the archive lock")
	}
	lock.Close()
	if bad, err := admitOverlayArchive(cfg, 3, 7, 6); err == nil {
		bad.Close()
		t.Fatal("admission over budget succeeded")
	}
	retry, err := admitOverlayArchive(cfg, 2, 7, 6)
	if err != nil {
		t.Fatalf("refusal leaked the archive lock: %v", err)
	}
	retry.Close()
}

func TestOverlayStageSurvivesAtomicTempSweep(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	stage, err := stageOverlayArchive(cfg, 3, 3, 4)
	if err != nil {
		t.Fatal(err)
	}
	defer stage.Close()
	old := time.Now().Add(-2 * atomicTempAge)
	ordinary, err := os.CreateTemp(cfg.Projects, ".ordinary-")
	if err != nil {
		t.Fatal(err)
	}
	ordinary.Close()
	for _, path := range []string{stage.Name(), ordinary.Name()} {
		if err := os.Chtimes(path, old, old); err != nil {
			t.Fatal(err)
		}
	}
	sweepAtomicTemps(cfg)
	if _, err := os.Stat(ordinary.Name()); !os.IsNotExist(err) {
		t.Fatalf("ordinary temporary survived: %v", err)
	}
	if _, err := os.Stat(stage.Name()); err != nil {
		t.Fatalf("atomic temp sweep removed the active upload: %v", err)
	}
}

func TestOverlayConcurrentArchiveAdmission(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	cfg.LockTimeoutSeconds = 5
	const workers = 32
	start := make(chan struct{})
	t.Run("uploads", func(t *testing.T) {
		for range workers {
			t.Run("stage", func(t *testing.T) {
				t.Parallel()
				<-start
				stage, err := stageOverlayArchive(cfg, 1, workers, 2*workers)
				if err != nil {
					t.Fatal(err)
				}
				t.Cleanup(func() {
					os.Remove(stage.Name())
					stage.Close()
				})
			})
		}
		close(start)
	})
}

func TestOverlayStagesReclaimInterruptedReservations(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	first, err := stageOverlayArchive(cfg, 3, 6, 4)
	if err != nil {
		t.Fatal(err)
	}
	defer first.Close()
	// An upload in progress must not hold a base lock needed by down or restore.
	baseLock, err := upLock(cfg, "ov", "testing independent base operations")
	if err != nil {
		t.Fatal(err)
	}
	baseLock.Close()
	// The first upload has not written anything. Its reservation must count,
	// but its open lease must not block staging a second upload.
	second, err := stageOverlayArchive(cfg, 3, 6, 4)
	if err != nil {
		t.Fatal(err)
	}
	defer second.Close()
	if f, err := stageOverlayArchive(cfg, 1, 6, 6); err == nil {
		f.Close()
		t.Fatal("active reservations did not count against the byte limit")
	}
	if _, err := os.Stat(first.Name()); err != nil {
		t.Fatalf("active upload was removed: %v", err)
	}
	if err := first.Close(); err != nil { // process death drops the lease, not the file
		t.Fatal(err)
	}
	third, err := stageOverlayArchive(cfg, 3, 6, 4)
	if err != nil {
		t.Fatalf("abandoned reservation still charges admission: %v", err)
	}
	defer third.Close()
	if _, err := os.Stat(first.Name()); !os.IsNotExist(err) {
		t.Fatalf("abandoned stage remains: %v", err)
	}
}

type overlayArchiveTestStore struct{ snapshots.Snapshotter }

func (overlayArchiveTestStore) Stat(context.Context, string) (snapshots.Info, error) {
	return snapshots.Info{}, errdefs.ErrNotFound
}

func TestOverlayReclaimsUnpinnedArchiveCapacity(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	base := &project{name: "ov", cfg: cfg, file: &projectFile{Project: "ov"}}
	base.state = projectState{Epoch: 1, Kind: overlayKindName, File: "version: 1\nproject: ov\npath: " + filepath.Join(cfg.ProjectPaths[0], "ov") + "\n"}
	if err := base.saveState(); err != nil {
		t.Fatal(err)
	}
	v := &overlayVersions{}
	for n := 1; n <= 3; n++ {
		v.Versions = append(v.Versions, overlayVersion{N: n, Key: overlayVersionKey(base, n)})
	}
	if err := saveOverlayVersions(cfg, base.name, v); err != nil {
		t.Fatal(err)
	}
	for n := 1; n <= 4; n++ {
		if err := os.WriteFile(overlayTarPath(cfg, base.name, n), []byte("abc"), 0600); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(overlaySeededPath(cfg, base.name, n), []byte("marker"), 0600); err != nil {
			t.Fatal(err)
		}
	}
	if err := saveFolder(cfg, &folderRecord{ID: "f", Project: base.name, Kind: overlayKindName, Generation: v.Versions[0].Key}); err != nil {
		t.Fatal(err)
	}
	if err := checkOverlayArchiveBudget(cfg.Projects, 3, 9, 20); err == nil {
		t.Fatal("test fixture unexpectedly fits the byte budget before reclamation")
	}
	lock, err := upLock(cfg, base.name, "test archive reclamation")
	if err != nil {
		t.Fatal(err)
	}
	defer lock.Close()
	for range 2 {
		if err := reclaimOverlayBase(context.Background(), cfg, overlayArchiveTestStore{}, base.name); err != nil {
			t.Fatal(err)
		}
	}
	for _, n := range []int{1, 3} {
		if _, err := os.Stat(overlayTarPath(cfg, base.name, n)); err != nil {
			t.Errorf("current or pinned version %d lost its tar: %v", n, err)
		}
	}
	for _, n := range []int{2, 4} {
		for _, path := range []string{overlayTarPath(cfg, base.name, n), overlaySeededPath(cfg, base.name, n)} {
			if _, err := os.Stat(path); !os.IsNotExist(err) {
				t.Errorf("obsolete or unpublished archive remains at %s: %v", path, err)
			}
		}
	}
	if err := checkOverlayArchiveBudget(cfg.Projects, 3, 9, 20); err != nil {
		t.Fatalf("capacity was not reclaimed: %v", err)
	}
	v, err = loadOverlayVersions(cfg, base.name)
	if err != nil {
		t.Fatal(err)
	}
	if len(v.Versions) != 2 || v.Versions[0].N != 1 || v.Versions[1].N != 3 {
		t.Fatalf("registry did not retain exactly the pinned and current versions: %+v", v.Versions)
	}
	if n, _ := nextOverlayVersion(v, "new input"); n != 4 {
		t.Fatalf("next version = %d after pruning; want 4", n)
	}
}

func TestOverlayReseedWithUnreadablePins(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	p := &project{name: "ov", cfg: cfg, file: &projectFile{Project: "ov"}, state: projectState{Epoch: 1, Kind: overlayKindName, File: "version: 1\nproject: ov\npath: " + filepath.Join(cfg.ProjectPaths[0], "ov") + "\n"}}
	if err := p.saveState(); err != nil {
		t.Fatal(err)
	}
	v := &overlayVersions{Versions: []overlayVersion{{N: 1, Key: overlayVersionKey(p, 1)}, {N: 2, Key: overlayVersionKey(p, 2)}}}
	if err := saveOverlayVersions(cfg, p.name, v); err != nil {
		t.Fatal(err)
	}
	for _, ver := range v.Versions {
		fixture := writeTar(t, []*tar.Header{{Name: "a.txt", Typeflag: tar.TypeReg, Mode: 0644, Size: 5}})
		body, err := os.ReadFile(fixture)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(overlayTarPath(cfg, p.name, ver.N), body, 0600); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.MkdirAll(cfg.folderStateDir(), 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(cfg.folderStateDir(), "other.json"), []byte("{\n"), 0600); err != nil {
		t.Fatal(err)
	}
	var restored []string
	seed := func(_ context.Context, _ *Config, _ *project, key string, n int, _ string) error {
		if err := validateOverlayTar(overlayTarPath(cfg, p.name, n)); err != nil {
			return err
		}
		restored = append(restored, key)
		return nil
	}
	ctx := context.Background()
	if err := overlayReseedWith(ctx, cfg, p, seed); err != nil {
		t.Fatalf("unreadable pins blocked base recovery: %v", err)
	}
	if len(restored) != 2 || restored[0] != v.Versions[0].Key || restored[1] != v.Versions[1].Key {
		t.Fatalf("recovered %v, want both registered versions", restored)
	}
	lock, err := upLock(cfg, p.name, "test archive reclamation")
	if err != nil {
		t.Fatal(err)
	}
	defer lock.Close()
	if err := reclaimOverlayBase(ctx, cfg, overlayArchiveTestStore{}, p.name); err == nil {
		t.Fatal("reclamation accepted unreadable pins")
	}
	for _, ver := range v.Versions {
		if _, err := os.Stat(overlayTarPath(cfg, p.name, ver.N)); err != nil {
			t.Fatalf("reclamation lost recovery source %d: %v", ver.N, err)
		}
	}
	if err := os.Remove(overlayTarPath(cfg, p.name, 1)); err != nil {
		t.Fatal(err)
	}
	if err := overlayReseedWith(ctx, cfg, p, seed); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("missing recovery source must be an error: %v", err)
	}
	if err := os.WriteFile(overlayVersionsPath(cfg, p.name), []byte("{\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := overlayReseedWith(ctx, cfg, p, seed); err == nil || !strings.Contains(err.Error(), "versions.json") {
		t.Fatalf("corrupt registry must be an error: %v", err)
	}
}

func TestOverlayAdmissionRefusesBeforeCreatingPaths(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	path := filepath.Join(cfg.ProjectPaths[0], "ov")
	var spec, body [2]int
	if err := unix.Pipe(spec[:]); err != nil {
		t.Fatal(err)
	}
	if err := unix.Pipe(body[:]); err != nil {
		t.Fatal(err)
	}
	defer unix.Close(body[1])
	if _, err := unix.Write(spec[1], []byte("version: 1\nproject: ov\npath: "+path+"\n")); err != nil {
		t.Fatal(err)
	}
	unix.Close(spec[1])
	err := overlayUp(context.Background(), cfg, spec[0], body[0], maxSpoolBytes+1, strings.Repeat("0", 64), overlaySeed)
	if err == nil || !strings.Contains(err.Error(), "request may carry") {
		t.Fatalf("oversized declaration: %v", err)
	}
	for _, dir := range []string{path, overlayBaseDir(cfg, "ov")} {
		if _, err := os.Stat(dir); !os.IsNotExist(err) {
			t.Errorf("refused request created %s: %v", dir, err)
		}
	}
}

// TestOverlayTarReceive: the tar is accepted only when it is exactly the
// declared length and hashes to the declared sha256. The truncated case is the
// red team's: a cut transfer reads as a clean EOF, and only the declared length
// tells it from a complete tar.
func TestOverlayTarReceive(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	body := []byte("a tar of a quiescent directory\n")
	sum := sha256.Sum256(body)
	good := hex.EncodeToString(sum[:])
	for _, c := range []struct {
		name     string
		declared int64
		sha      string
		body     []byte
		want     string
	}{
		{"complete", int64(len(body)), good, body, ""},
		{"truncated", int64(len(body)) + 10, good, body, "truncated"},
		{"longer than declared", int64(len(body)) - 5, good, body, "longer than"},
		{"wrong hash", int64(len(body)), strings.Repeat("0", 64), body, "sha256"},
		{"no declaration", 0, good, body, "must declare"},
		{"short hash", int64(len(body)), "abc", body, "must declare"},
	} {
		t.Run(c.name, func(t *testing.T) {
			r, w, err := os.Pipe()
			if err != nil {
				t.Fatal(err)
			}
			go func() {
				_, _ = w.Write(c.body)
				w.Close()
			}()
			dst, err := os.CreateTemp(t.TempDir(), "tar-")
			if err != nil {
				t.Fatal(err)
			}
			defer dst.Close()
			err = receiveOverlayTar(cfg, int(r.Fd()), c.declared, c.sha, dst)
			r.Close()
			switch {
			case c.want == "" && err != nil:
				t.Fatalf("%s: %v, want accepted", c.name, err)
			case c.want != "" && (err == nil || !strings.Contains(err.Error(), c.want)):
				t.Fatalf("%s: %v, want a refusal naming %q", c.name, err, c.want)
			}
		})
	}
}

// TestOverlayVersionKeyAndGeneration: versions are <name>.<epoch>.dir-<N>, the
// current one is the generation, and a base without versions has none.
func TestOverlayVersionKeyAndGeneration(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	p := &project{name: "ov", cfg: cfg, file: &projectFile{Project: "ov"}}
	p.state = projectState{Epoch: 1, Kind: overlayKindName}
	if err := p.saveState(); err != nil {
		t.Fatal(err)
	}
	if got := overlayVersionKey(p, 2); got != "ov.1.dir-2" {
		t.Fatalf("version key %q", got)
	}
	b := overlayBase{}
	gen, err := b.Generation(context.Background(), p, nil)
	if err != nil || gen != "" {
		t.Fatalf("generation without versions: %q %v", gen, err)
	}
	v := &overlayVersions{Versions: []overlayVersion{
		{N: 1, Key: overlayVersionKey(p, 1), SHA256: "aa", Bytes: 1},
		{N: 2, Key: overlayVersionKey(p, 2), SHA256: "bb", Bytes: 2},
	}}
	if err := saveOverlayVersions(cfg, "ov", v); err != nil {
		t.Fatal(err)
	}
	loaded, err := loadOverlayVersions(cfg, "ov")
	if err != nil || loaded.current() == nil || loaded.current().N != 2 {
		t.Fatalf("loaded versions %+v: %v", loaded, err)
	}
	store := map[string]snapshots.Info{"ov.1.dir-2": {Name: "ov.1.dir-2", Kind: snapshots.KindCommitted}}
	gen, err = b.Generation(context.Background(), p, nil)
	if err != nil || gen != "" {
		t.Fatalf("generation with an empty store %q: %v, want none", gen, err)
	}
	gen, err = b.Generation(context.Background(), p, store)
	if err != nil || gen != "ov.1.dir-2" {
		t.Fatalf("generation with the version in the store %q: %v", gen, err)
	}
}

// TestOverlayRoots: the current version and every version a folder of the base
// still references survive a sweep; once the folder's record is gone the older
// version is collectable. A folder of another project or of the git kind does
// not count.
func TestOverlayRoots(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	p := &project{name: "ov", cfg: cfg, file: &projectFile{Project: "ov"}}
	p.state = projectState{Epoch: 1, Kind: overlayKindName}
	if err := p.saveState(); err != nil {
		t.Fatal(err)
	}
	v := &overlayVersions{Versions: []overlayVersion{
		{N: 1, Key: overlayVersionKey(p, 1)},
		{N: 2, Key: overlayVersionKey(p, 2)},
	}}
	if err := saveOverlayVersions(cfg, "ov", v); err != nil {
		t.Fatal(err)
	}
	b := overlayBase{}
	store := map[string]snapshots.Info{
		"ov.1.dir-1": {Name: "ov.1.dir-1", Kind: snapshots.KindCommitted},
		"ov.1.dir-2": {Name: "ov.1.dir-2", Kind: snapshots.KindCommitted},
	}
	roots := func() []string {
		t.Helper()
		got, err := b.Roots(context.Background(), p, store)
		if err != nil {
			t.Fatal(err)
		}
		return got
	}
	if got := roots(); len(got) != 1 || got[0] != "ov.1.dir-2" {
		t.Fatalf("roots without folders %v, want the current version alone", got)
	}
	// A folder on version 1 keeps it; a git-kind folder and a folder of another
	// project name a version too and must not keep it.
	for _, r := range []*folderRecord{
		{ID: "f1", Project: "ov", Kind: overlayKindName, Generation: "ov.1.dir-1", Git: &folderGit{}},
		{ID: "g1", Project: "ov", Kind: "git", Generation: "ov.1.dir-1", Git: &folderGit{}},
		{ID: "f2", Project: "other", Kind: overlayKindName, Generation: "ov.1.dir-1", Git: &folderGit{}},
	} {
		if err := saveFolder(cfg, r); err != nil {
			t.Fatal(err)
		}
	}
	got := roots()
	if len(got) != 2 || got[0] != "ov.1.dir-1" || got[1] != "ov.1.dir-2" {
		t.Fatalf("roots with a folder on version 1 %v, want both versions", got)
	}
	if err := os.Remove(folderRecordPath(cfg, "f1")); err != nil {
		t.Fatal(err)
	}
	if got := roots(); len(got) != 1 || got[0] != "ov.1.dir-2" {
		t.Fatalf("roots after the folder is gone %v, want the current version alone", got)
	}
}

// writeTar writes a tar of HEADERS (names and type flags; a regular member's
// body is its name) and returns its path.
func writeTar(t *testing.T, headers []*tar.Header) string {
	t.Helper()
	path := filepath.Join(t.TempDir(), "base.tar")
	f, err := os.Create(path)
	if err != nil {
		t.Fatal(err)
	}
	tw := tar.NewWriter(f)
	for _, h := range headers {
		if err := tw.WriteHeader(h); err != nil {
			t.Fatal(err)
		}
		if h.Typeflag == tar.TypeReg {
			if _, err := tw.Write([]byte(h.Name)); err != nil {
				t.Fatal(err)
			}
		}
	}
	if err := tw.Close(); err != nil {
		t.Fatal(err)
	}
	if err := f.Close(); err != nil {
		t.Fatal(err)
	}
	return path
}

// TestOverlayValidateTar: a base takes regular files, directories and symlinks
// at names inside the tree, and names what it refuses.
func TestOverlayValidateTar(t *testing.T) {
	reg := &tar.Header{Name: "a.txt", Typeflag: tar.TypeReg, Mode: 0644, Size: int64(len("a.txt"))}
	dir := &tar.Header{Name: "sub/", Typeflag: tar.TypeDir, Mode: 0755}
	link := &tar.Header{Name: "sub/l", Typeflag: tar.TypeSymlink, Linkname: "../a.txt", Mode: 0777}
	fifo := &tar.Header{Name: "pipe", Typeflag: tar.TypeFifo, Mode: 0644}
	dev := &tar.Header{Name: "dev", Typeflag: tar.TypeBlock, Mode: 0644}
	abs := &tar.Header{Name: "/etc/passwd", Typeflag: tar.TypeReg, Mode: 0644, Size: int64(len("/etc/passwd"))}
	up := &tar.Header{Name: "../out", Typeflag: tar.TypeReg, Mode: 0644, Size: int64(len("../out"))}
	for _, c := range []struct {
		name    string
		headers []*tar.Header
		want    string
	}{
		{"regular, dir and symlink", []*tar.Header{dir, reg, link}, ""},
		{"fifo", []*tar.Header{fifo}, "pipe"},
		{"device", []*tar.Header{dev}, "dev"},
		{"absolute", []*tar.Header{abs}, "leaves the tree"},
		{"dot-dot", []*tar.Header{up}, "leaves the tree"},
	} {
		err := validateOverlayTar(writeTar(t, c.headers))
		switch {
		case c.want == "" && err != nil:
			t.Errorf("%s: %v, want accepted", c.name, err)
		case c.want != "" && (err == nil || !strings.Contains(err.Error(), c.want)):
			t.Errorf("%s: %v, want a refusal naming %q", c.name, err, c.want)
		}
	}
}

// TestNextOverlayVersion: the same hash is the current version (a no-op), a
// different one is the next number; there is no rebase.
func TestNextOverlayVersion(t *testing.T) {
	v := &overlayVersions{}
	if n, noop := nextOverlayVersion(v, strings.Repeat("a", 64)); n != 1 || noop {
		t.Fatalf("first version: n=%d noop=%v", n, noop)
	}
	v.Versions = []overlayVersion{{N: 1, Key: "ov.1.dir-1", SHA256: strings.Repeat("a", 64)}}
	if n, noop := nextOverlayVersion(v, strings.Repeat("a", 64)); n != 1 || !noop {
		t.Fatalf("same hash: n=%d noop=%v, want the current version and a no-op", n, noop)
	}
	if n, noop := nextOverlayVersion(v, strings.Repeat("b", 64)); n != 2 || noop {
		t.Fatalf("new hash: n=%d noop=%v, want version 2", n, noop)
	}
}

// TestOverlayPurgePaths: an overlay base's purge takes its versions and tars,
// never a canonical repository or mirrors; a git base's takes those.
func TestOverlayPurgePaths(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	p := &project{name: "ov", cfg: cfg, repo: filepath.Join(cfg.Projects, "ov.git")}
	ov := overlayBase{}.PurgePaths(cfg, p)
	joined := strings.Join(ov, "\n")
	if !strings.Contains(joined, overlayBaseDir(cfg, "ov")) || !strings.Contains(joined, p.recordPath()) {
		t.Fatalf("overlay purge paths %v, want the tars' directory and the record", ov)
	}
	if strings.Contains(joined, p.repo) || strings.Contains(joined, p.modulesDir()) {
		t.Fatalf("overlay purge paths %v name a repository it does not have", ov)
	}
	git := strings.Join(gitBase{}.PurgePaths(cfg, p), "\n")
	if !strings.Contains(git, p.repo) || !strings.Contains(git, p.modulesDir()) {
		t.Fatalf("git purge paths %q, want the repository and its mirrors", git)
	}
	if strings.Contains(git, overlayBaseDir(cfg, "ov")) {
		t.Fatalf("git purge paths %q name the overlay tars", git)
	}
}

// TestOverlayUpClosesTheTarDescriptor: the request's tar descriptor is the
// engine's once it has read it to its end, whether the tar is taken or refused.
func TestOverlayUpClosesTheTarDescriptor(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	spec := "version: 1\nproject: ov\npath: " + filepath.Join(cfg.ProjectPaths[0], "ov") + "\n"
	// Transfer the read descriptors without leaving competing os.File owners.
	var filePipe, tarPipe [2]int
	if err := unix.Pipe(filePipe[:]); err != nil {
		t.Fatal(err)
	}
	if err := unix.Pipe(tarPipe[:]); err != nil {
		unix.Close(filePipe[0])
		unix.Close(filePipe[1])
		t.Fatal(err)
	}
	body := []byte("not a tar\n")
	go func() { _, _ = unix.Write(filePipe[1], []byte(spec)); unix.Close(filePipe[1]) }()
	go func() { _, _ = unix.Write(tarPipe[1], body); unix.Close(tarPipe[1]) }()
	tarFD := tarPipe[0]
	err := overlayUp(context.Background(), cfg, filePipe[0], tarFD, int64(len(body)), strings.Repeat("0", 64), overlaySeed)
	if err == nil || !strings.Contains(err.Error(), "sha256") {
		t.Fatalf("a wrong hash: %v, want the sha256 refusal", err)
	}
	var st unix.Stat_t
	if ferr := unix.Fstat(tarFD, &st); ferr == nil {
		t.Fatalf("the tar descriptor %d is still open after the refusal", tarFD)
	}
	matches, err := filepath.Glob(filepath.Join(cfg.Projects, overlayStagePrefix+"*"+overlayStageSuffix))
	if err != nil || len(matches) != 0 {
		t.Fatalf("failed transfer left staging files: %v (%v)", matches, err)
	}
	retry, err := admitOverlayArchive(cfg, int64(len(body)), int64(len(body)), 3)
	if err != nil {
		t.Fatalf("failed transfer did not release archive admission: %v", err)
	}
	retry.Close()
}

// TestIsolationExposesForAnOverlaySeed: an overlay seed names no repository and
// no modules, so nothing empty is bound, and the tar's directory is exposed
// read-only beside the writable path.
func TestIsolationExposesForAnOverlaySeed(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	tar := filepath.Join(cfg.Projects, "ov.overlay", "1.tar")
	t.Setenv("OVERLAY_LAND_PROJECT", "ov")
	t.Setenv("OVERLAY_LAND_PATH", filepath.Join(cfg.ProjectPaths[0], "ov"))
	t.Setenv("OVERLAY_LAND_REPO", "")
	t.Setenv("OVERLAY_LAND_MODULES", "")
	t.Setenv("OVERLAY_LAND_TAR", tar)
	iso := cfg.isolation()
	seen := map[string]bool{}
	for _, c := range iso.Exposes {
		if c.Dir == "" {
			t.Fatalf("an empty cover is bound: %+v", iso.Exposes)
		}
		seen[c.Dir] = true
	}
	if !seen[filepath.Dir(tar)] {
		t.Fatalf("exposes %v, want the tar's directory %s", iso.Exposes, filepath.Dir(tar))
	}
}

// TestProjectGenerationsForAnOverlayBase: the sweep's roots for an overlay base
// are the versions the base's kind names - the current one, plus any a folder
// still references - and not every committed snapshot whose name starts with
// the project's: that is what a project whose record does not load gets, and an
// overlay base must load. An unreferenced older version is therefore eligible.
func TestProjectGenerationsForAnOverlayBase(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	bp := filepath.Join(cfg.ProjectPaths[0], "ov")
	if err := os.MkdirAll(bp, 0700); err != nil {
		t.Fatal(err)
	}
	p := &project{name: "ov", cfg: cfg, file: &projectFile{Project: "ov", Path: bp}}
	p.state = projectState{File: "version: 1\nproject: ov\npath: " + bp + "\n", Epoch: 1, Kind: overlayKindName}
	if err := p.saveState(); err != nil {
		t.Fatal(err)
	}
	if err := saveOverlayVersions(cfg, "ov", &overlayVersions{Versions: []overlayVersion{
		{N: 1, Key: overlayVersionKey(p, 1)},
		{N: 2, Key: overlayVersionKey(p, 2)},
	}}); err != nil {
		t.Fatal(err)
	}
	records := map[string]snapshots.Info{
		"ov.1.dir-1": {Name: "ov.1.dir-1", Kind: snapshots.KindCommitted},
		"ov.1.dir-2": {Name: "ov.1.dir-2", Kind: snapshots.KindCommitted},
	}
	got, err := projectGenerations(context.Background(), cfg, records)
	if err != nil {
		t.Fatal(err)
	}
	if len(got) != 1 || got[0] != "ov.1.dir-2" {
		t.Fatalf("sweep roots %v, want the current version alone (an unloadable project protects every ov.* snapshot)", got)
	}
}

// TestOverlayGenerationFollowsTheStore: the versions list names the current
// version, but only the store can say the base has it. After a store loss the
// generation is none, which is what the restore policy acts on; the versions
// list alone would claim the base is whole.
func TestOverlayGenerationFollowsTheStore(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	p := &project{name: "ov", cfg: cfg, file: &projectFile{Project: "ov"}}
	p.state = projectState{Epoch: 1, Kind: overlayKindName}
	if err := p.saveState(); err != nil {
		t.Fatal(err)
	}
	if err := saveOverlayVersions(cfg, "ov", &overlayVersions{Versions: []overlayVersion{
		{N: 1, Key: overlayVersionKey(p, 1)}, {N: 2, Key: overlayVersionKey(p, 2)},
	}}); err != nil {
		t.Fatal(err)
	}
	b := overlayBase{}
	if gen, err := b.Generation(context.Background(), p, map[string]snapshots.Info{}); err != nil || gen != "" {
		t.Fatalf("generation of a lost store %q: %v, want none", gen, err)
	}
	if gen, err := b.Generation(context.Background(), p, map[string]snapshots.Info{
		"ov.1.dir-1": {Name: "ov.1.dir-1", Kind: snapshots.KindCommitted},
		"ov.1.dir-2": {Name: "ov.1.dir-2", Kind: snapshots.KindCommitted},
	}); err != nil || gen != "ov.1.dir-2" {
		t.Fatalf("generation of a whole store %q: %v", gen, err)
	}
}

// TestOverlaySeededFrom: a committed snapshot is reused only when the marker
// the seed writes proves it was made from this input's sha256 - absent or a
// different hash means the snapshot is a killed attempt's, not this tar's.
func TestOverlaySeededFrom(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	sha := strings.Repeat("ab", 32)
	if err := os.MkdirAll(overlayBaseDir(cfg, "ov"), 0700); err != nil {
		t.Fatal(err)
	}
	if overlaySeededFrom(cfg, "ov", 1, sha) {
		t.Fatal("no marker: reused")
	}
	if err := os.WriteFile(overlaySeededPath(cfg, "ov", 1), []byte(strings.Repeat("cd", 32)+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if overlaySeededFrom(cfg, "ov", 1, sha) {
		t.Fatal("a marker of another input: reused")
	}
	if err := os.WriteFile(overlaySeededPath(cfg, "ov", 1), []byte(strings.ToUpper(sha)+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if !overlaySeededFrom(cfg, "ov", 1, sha) {
		t.Fatal("a marker of this input (same hash, other case): not reused")
	}
}

func TestOverlayUpPinsSnapshotThroughPublication(t *testing.T) {
	ctx := context.Background()
	cfg := overlayBaseTestConfig(t)
	body, err := os.ReadFile(writeTar(t, []*tar.Header{{Name: "a.txt", Typeflag: tar.TypeReg, Mode: 0644, Size: 5}}))
	if err != nil {
		t.Fatal(err)
	}
	spec := "version: 1\nproject: ov\npath: " + filepath.Join(cfg.ProjectPaths[0], "ov") + "\n"
	pipe := func(body []byte) int {
		t.Helper()
		var fds [2]int
		if err := unix.Pipe(fds[:]); err != nil {
			t.Fatal(err)
		}
		go func() {
			defer unix.Close(fds[1])
			_, _ = unix.Write(fds[1], body)
		}()
		return fds[0]
	}
	sum := sha256.Sum256(body)
	store := &viewSweepFake{infos: map[string]snapshots.Info{}}
	const key = "ov.1.dir-1"
	check := func(want string) {
		t.Helper()
		maint, err := lockMaintenance(cfg, unix.LOCK_EX)
		if err != nil {
			t.Fatal(err)
		}
		defer maint.Close()
		plan, err := planSweep(ctx, cfg, store, nil, true)
		if err != nil {
			t.Fatal(err)
		}
		defer plan.close()
		if plan.keep[key] != want {
			t.Fatalf("snapshot %q: sweep keep reason = %q, want %q (eligible: %v)", key, plan.keep[key], want, plan.order)
		}
	}
	seed := func(_ context.Context, _ *Config, _ *project, name string, _ int, _ string) error {
		if name != key {
			t.Fatalf("seed %q, want %q", name, key)
		}
		// Model the committed snapshot after runBuild drops its own lease.
		store.infos[name] = snapshots.Info{Name: name, Kind: snapshots.KindCommitted}
		check("lease held")
		return nil
	}
	if err := overlayUp(ctx, cfg, pipe([]byte(spec)), pipe(body), int64(len(body)), hex.EncodeToString(sum[:]), seed); err != nil {
		t.Fatal(err)
	}
	check("root " + key)
	if held, file, err := probeLease(leasePath(cfg, key)); err != nil || held {
		t.Fatalf("publication did not release caller lease: held=%t err=%v", held, err)
	} else if file != nil {
		file.Close()
	}
}

// TestOverlayUpFailsClosedOnAnUnreadableRecord: a record that will not parse is
// not an absent base. Up refuses before it records anything, and the record it
// could not read is still there, byte for byte.
func TestOverlayUpFailsClosedOnAnUnreadableRecord(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	record := filepath.Join(cfg.Projects, "ov.json")
	if err := os.WriteFile(record, []byte("{not json\n"), 0600); err != nil {
		t.Fatal(err)
	}
	before, err := os.ReadFile(record)
	if err != nil {
		t.Fatal(err)
	}
	tar := writeTar(t, []*tar.Header{{Name: "a.txt", Typeflag: tar.TypeReg, Mode: 0644, Size: 5}})
	tarBody, err := os.ReadFile(tar)
	if err != nil {
		t.Fatal(err)
	}
	sum := sha256.Sum256(tarBody)
	spec := "version: 1\nproject: ov\npath: " + filepath.Join(cfg.ProjectPaths[0], "ov") + "\n"
	// overlayUp owns both read descriptors. Closing either again can close a
	// different file that has already reused the descriptor number.
	var filePipe, tarPipe [2]int
	if err := unix.Pipe(filePipe[:]); err != nil {
		t.Fatal(err)
	}
	if err := unix.Pipe(tarPipe[:]); err != nil {
		t.Fatal(err)
	}
	go func() { _, _ = unix.Write(filePipe[1], []byte(spec)); unix.Close(filePipe[1]) }()
	go func() { _, _ = unix.Write(tarPipe[1], tarBody); unix.Close(tarPipe[1]) }()
	err = overlayUp(context.Background(), cfg, filePipe[0], tarPipe[0], int64(len(tarBody)), hex.EncodeToString(sum[:]), overlaySeed)
	if err == nil || !strings.Contains(err.Error(), "read its record") {
		t.Fatalf("up over an unreadable record: %v, want a refusal naming the record", err)
	}
	after, err := os.ReadFile(record)
	if err != nil || string(after) != string(before) {
		t.Fatalf("the unreadable record was changed: %q -> %q (%v)", before, after, err)
	}
	if v, err := loadOverlayVersions(cfg, "ov"); err != nil || len(v.Versions) != 0 {
		t.Fatalf("a version was recorded over an unreadable record: %+v %v", v, err)
	}
}

// TestOverlayPinned: the versions a re-seed and a sweep must keep are the ones
// an overlay folder of the base was created on; a git folder or a folder of
// another base names a version too and keeps nothing of this base.
func TestOverlayPinned(t *testing.T) {
	cfg := overlayBaseTestConfig(t)
	for _, r := range []*folderRecord{
		{ID: "f1", Project: "ov", Kind: overlayKindName, Generation: "ov.1.dir-1", Git: &folderGit{}},
		{ID: "g1", Project: "ov", Kind: "git", Generation: "ov.1.dir-1", Git: &folderGit{}},
		{ID: "f2", Project: "other", Kind: overlayKindName, Generation: "ov.1.dir-1", Git: &folderGit{}},
		{ID: "f3", Project: "ov", Kind: overlayKindName, Generation: "ov.1.dir-3", Git: &folderGit{}},
	} {
		if err := saveFolder(cfg, r); err != nil {
			t.Fatal(err)
		}
	}
	pinned, err := overlayPinned(cfg, "ov")
	if err != nil {
		t.Fatal(err)
	}
	if len(pinned) != 2 || !pinned["ov.1.dir-1"] || !pinned["ov.1.dir-3"] {
		t.Fatalf("pinned %v, want the two overlay folders' versions", pinned)
	}
}

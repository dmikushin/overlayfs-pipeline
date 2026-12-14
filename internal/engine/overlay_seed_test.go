package engine

// The seed's side of an overlay version (overlaySeed, overlayExtract): what the
// extraction leaves on disk under the service's umask, the marker a committed
// snapshot is reused by, and what a failed seed leaves behind. The C++ seed
// (cpp/core/overlay_seed.cpp) is held to the same rules by cpp/tests/
// overlay_seed_test.cpp.

import (
	"archive/tar"
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

// seedTestSnapshotter serves the engine's own snapshotter in this process, as
// the pipeline's daemon does (overlay_create_test.go the same way), and returns
// the config that dials it. The server stops before the test returns: its
// goroutine still walking the store while t.TempDir removes it failed the
// cleanup with EBADF (measured there).
func seedTestSnapshotter(t *testing.T) *Config {
	t.Helper()
	d := t.TempDir()
	cfg := &Config{Root: filepath.Join(d, "root"), State: filepath.Join(d, "state"), View: filepath.Join(d, "view"),
		Projects: filepath.Join(d, "projects"), ProjectPaths: []string{filepath.Dir(d)},
		Socket: filepath.Join(d, "plugin.sock"), LockTimeoutSeconds: 5}
	for _, dir := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects, cfg.leaseDir(), cfg.lockDir(), cfg.folderStateDir()} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			t.Fatal(err)
		}
	}
	ctx, cancel := context.WithCancel(context.Background())
	l, err := net.ListenUnix("unix", &net.UnixAddr{Name: cfg.Socket, Net: "unix"})
	if err != nil {
		t.Fatal(err)
	}
	served := make(chan error, 1)
	go func() { served <- serveOn(ctx, cfg, l) }()
	t.Cleanup(func() {
		cancel()
		select {
		case err := <-served:
			if err != nil && !errors.Is(err, context.Canceled) {
				t.Errorf("the in-process snapshotter stopped: %v", err)
			}
		case <-time.After(5 * time.Second):
			t.Errorf("the in-process snapshotter did not stop within 5 s")
		}
	})
	return cfg
}

// seedTestProject writes TAR (HEADERS; a regular member's body is its name) as
// version N's tar of project NAME, whose path is PATH, and returns the tar's
// sha256 in hex.
func seedTestProject(t *testing.T, cfg *Config, name, path string, n int, headers []*tar.Header) string {
	t.Helper()
	var buf bytes.Buffer
	tw := tar.NewWriter(&buf)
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
	if err := os.MkdirAll(overlayBaseDir(cfg, name), 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(overlayTarPath(cfg, name, n), buf.Bytes(), 0600); err != nil {
		t.Fatal(err)
	}
	sum := sha256.Sum256(buf.Bytes())
	if err := os.MkdirAll(path, 0755); err != nil {
		t.Fatal(err)
	}
	// The record up writes before its tar: project NAME at PATH, epoch 1.
	file := "version: 1\nproject: " + name + "\npath: " + path + "\n"
	record, err := json.Marshal(map[string]any{"file": file, "epoch": 1, "kind": overlayKindName, "down": false})
	if err != nil {
		t.Fatal(err)
	}
	if err := writeAtomic(filepath.Join(cfg.Projects, name+".json"), record); err != nil {
		t.Fatal(err)
	}
	return hex.EncodeToString(sum[:])
}

// seedTestProjectOf is the overlayVersions record of a project seeded by
// seedTestProject (epoch 1, the test config's default).
func seedTestProjectOf(cfg *Config, name, path string) *project {
	return &project{name: name, cfg: cfg, file: &projectFile{Path: path},
		state: projectState{Epoch: 1, Kind: overlayKindName}}
}

// seedTestExtractRunsHere makes the seed's extraction run from this test
// instead of re-executing the test binary as the engine: under `go test`
// engineBin() is the test binary, and the binary TestMain starts runs the suite
// again, whose daemon waits on this store's boot lock - the seed never returned
// (measured: a 10-minute timeout). The command is the production seedExtractTree
// with the same tar, path and environment overlayExtractRun gives the whole
// script; only the sandbox's initial bind is left out, because without its user
// namespace `mount` is refused ("must be superuser"), and with $PWD set to the
// path it binds a directory onto itself.
func seedTestExtractRunsHere(t *testing.T) {
	t.Helper()
	saved := overlayExtractCommand
	t.Cleanup(func() { overlayExtractCommand = saved })
	overlayExtractCommand = func(ctx context.Context, _ string, argv ...string) *exec.Cmd {
		cmd := sessionCommandContext(ctx, "bash", "-euc", seedExtractTree, "seed", argv[len(argv)-2], argv[len(argv)-1])
		cmd.Dir = argv[len(argv)-1]
		return cmd
	}
}

// umaskTest sets the process umask to MASK for the test and restores it.
func umaskTest(t *testing.T, mask int) {
	t.Helper()
	old := syscall.Umask(mask)
	t.Cleanup(func() { syscall.Umask(old) })
}

// TestOverlaySeedKeepsHeaderModesUnderServiceUmask: ruling R15. The service runs
// under umask 0027, and a non-root extraction creates each member 0777 & ~umask,
// restoring the header bits only when the owner may chmod - measured: GNU tar
// under 0027 leaves d/ 0750, d/f.txt 0640, d/sub/run.sh 0750. overlayExtract's
// explicit chmod is what makes the modes the tar's; without it every 0644 below
// would be 0640. The tree is compared whole, so an implicit parent's own mode is
// covered too: the oracle's usr/ (no header) is 0750, mkdir's 0755 masked.
func TestOverlaySeedKeepsHeaderModesUnderServiceUmask(t *testing.T) {
	seedTestExtractRunsHere(t)
	umaskTest(t, 0o027)
	cfg := seedTestSnapshotter(t)
	dir := t.TempDir()
	const name = "ov"
	path := filepath.Join(dir, "ov")
	p := seedTestProjectOf(cfg, name, path)
	headers := []*tar.Header{
		{Name: "d/", Typeflag: tar.TypeDir, Mode: 0o755},
		{Name: "d/f.txt", Typeflag: tar.TypeReg, Mode: 0o644, Size: int64(len("d/f.txt"))},
		{Name: "d/sub/", Typeflag: tar.TypeDir, Mode: 0o700},
		{Name: "d/sub/run.sh", Typeflag: tar.TypeReg, Mode: 0o755, Size: int64(len("d/sub/run.sh"))},
		{Name: "d/sub/shared.txt", Typeflag: tar.TypeReg, Mode: 0o664, Size: int64(len("d/sub/shared.txt"))},
		{Name: "ro.txt", Typeflag: tar.TypeReg, Mode: 0o400, Size: int64(len("ro.txt"))},
		{Name: "abs", Typeflag: tar.TypeSymlink, Linkname: "/etc/hostname"},
		// A member whose parents the tar does not list: usr/ and usr/bin are
		// made 0755 and masked by the umask, as the extraction makes them.
		{Name: "usr/bin/bash", Typeflag: tar.TypeSymlink, Linkname: "/usr/bin/bash"},
	}
	sha := seedTestProject(t, cfg, name, path, 1, headers)
	key := overlayVersionKey(p, 1)

	if err := overlaySeed(context.Background(), cfg, p, key, 1, sha); err != nil {
		t.Fatalf("seed: %v", err)
	}
	if _, err := os.Stat(overlaySeededPath(cfg, name, 1)); err != nil {
		t.Fatalf("the seed did not mark version 1: %v", err)
	}
	want := []struct {
		rel  string
		mode os.FileMode
	}{
		{"d", 0o755},
		{"d/f.txt", 0o644},
		{"d/sub", 0o700},
		{"d/sub/run.sh", 0o755},
		{"d/sub/shared.txt", 0o664},
		{"ro.txt", 0o400},
		{"usr", 0o755},
		{"usr/bin", 0o755},
	}
	for _, w := range want {
		fi, err := os.Lstat(filepath.Join(path, w.rel))
		if err != nil {
			t.Fatalf("lstat %s: %v", w.rel, err)
		}
		if got := fi.Mode() & os.ModePerm; got != w.mode {
			t.Errorf("%s: mode %04o, want the tar's %04o (umask 0027 masked it)", w.rel, got, w.mode)
		}
	}
}

// TestOverlaySeedReusesACommittedSnapshotOnlyWhenMarked: a committed snapshot is
// this input's only when <N>.seeded holds this tar's sha256; then the seed
// returns without extracting (a canary file in the tree survives). Otherwise the
// snapshot is removed and seeded again - a killed attempt's tree, or one that
// another tar made, is never kept.
func TestOverlaySeedReusesACommittedSnapshotOnlyWhenMarked(t *testing.T) {
	cfg := seedTestSnapshotter(t)
	dir := t.TempDir()
	const name = "ov"
	path := filepath.Join(dir, "ov")
	p := seedTestProjectOf(cfg, name, path)
	headers := []*tar.Header{
		{Name: "seed.txt", Typeflag: tar.TypeReg, Mode: 0o644, Size: int64(len("seed.txt"))},
		{Name: "f.txt", Typeflag: tar.TypeReg, Mode: 0o644, Size: int64(len("f.txt"))},
	}
	sha := seedTestProject(t, cfg, name, path, 1, headers)
	key := overlayVersionKey(p, 1)
	if err := overlaySeed(context.Background(), cfg, p, key, 1, sha); err != nil {
		t.Fatalf("seed: %v", err)
	}
	seeded, err := os.ReadFile(overlaySeededPath(cfg, name, 1))
	if err != nil || strings.TrimSpace(string(seeded)) != sha {
		t.Fatalf("the seed wrote the marker = %q (err %v), want %s", seeded, err, sha)
	}
	// The marker proves it: the seed must not extract again.
	if err := os.WriteFile(filepath.Join(path, "canary"), nil, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := overlaySeed(context.Background(), cfg, p, key, 1, sha); err != nil {
		t.Fatalf("reseed of a marked snapshot: %v", err)
	}
	if _, err := os.Lstat(filepath.Join(path, "canary")); err != nil {
		t.Fatalf("a marked snapshot was seeded again (canary gone: %v)", err)
	}
	// A marker of another input is no proof: the snapshot goes and is seeded
	// again, and the canary with it.
	if err := os.WriteFile(overlaySeededPath(cfg, name, 1), []byte(strings.Repeat("ab", 32)+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := overlaySeed(context.Background(), cfg, p, key, 1, sha); err != nil {
		t.Fatalf("reseed over another input's marker: %v", err)
	}
	if _, err := os.Lstat(filepath.Join(path, "canary")); err == nil {
		t.Fatal("a snapshot marked with another input's sha256 was reused")
	}
	if _, err := os.Lstat(filepath.Join(path, "seed.txt")); err != nil {
		t.Fatalf("the reseeded tree lacks the tar's member: %v", err)
	}
	// Without a marker the snapshot is a killed attempt's: seeded again.
	if err := os.Remove(overlaySeededPath(cfg, name, 1)); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(path, "canary"), nil, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := overlaySeed(context.Background(), cfg, p, key, 1, sha); err != nil {
		t.Fatalf("reseed of an unmarked snapshot: %v", err)
	}
	if _, err := os.Lstat(filepath.Join(path, "canary")); err == nil {
		t.Fatal("an unmarked committed snapshot was reused")
	}
}

// TestOverlaySeedFailureAfterPrepareLeavesNothing: the extraction fails after
// the project path was prepared and before anything was marked - the tar's
// second member names a directory where the first wrote a file, which the
// script's mkdir refuses. No snapshot is committed under the key, no active
// snapshot is left for the sweep to find, and no marker claims the version.
func TestOverlaySeedFailureAfterPrepareLeavesNothing(t *testing.T) {
	cfg := seedTestSnapshotter(t)
	dir := t.TempDir()
	const name = "ov"
	path := filepath.Join(dir, "ov")
	p := seedTestProjectOf(cfg, name, path)
	headers := []*tar.Header{
		{Name: "a", Typeflag: tar.TypeReg, Mode: 0o644, Size: int64(len("a"))},
		{Name: "a/b", Typeflag: tar.TypeReg, Mode: 0o644, Size: int64(len("a/b"))},
	}
	sha := seedTestProject(t, cfg, name, path, 1, headers)
	key := overlayVersionKey(p, 1)
	err := overlaySeed(context.Background(), cfg, p, key, 1, sha)
	if err == nil {
		t.Fatal("a tar whose member a/b follows file a was seeded")
	}
	if _, err := os.Stat(overlaySeededPath(cfg, name, 1)); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("a failed seed left <N>.seeded (err %v), want none", err)
	}
	sn, closeConn, err := dial(cfg)
	if err != nil {
		t.Fatal(err)
	}
	defer closeConn()
	if _, err := sn.Stat(context.Background(), key); !isNotFound(err) {
		t.Fatalf("a failed seed left %s: %v", key, err)
	}
	t.Logf("seed at key %s failed: %v", key, err)
	var active []string
	if err := sn.Walk(context.Background(), func(_ context.Context, info Info) error {
		if info.Kind == KindActive || info.Kind == KindView {
			active = append(active, info.Name)
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	if len(active) != 0 {
		t.Fatalf("a failed seed left active snapshots %v, want none", active)
	}
	// The failure is the one the fixture names, not something earlier.
	if !strings.Contains(err.Error(), "a/b") {
		t.Fatalf("the seed failed for another reason: %v", err)
	}
}

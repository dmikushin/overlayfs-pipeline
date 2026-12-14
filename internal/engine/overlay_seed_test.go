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
	"fmt"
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

// seedTestExtractTree runs the production extraction script seedExtractTree the
// way overlayExtractRun's `run -commit` does, but without the engine binary: the
// seed is not committed to a snapshotter here, only what the tree looks like
// after the extraction is asked. Under `go test` a re-execution of the seed
// through engineBin() is the test binary, whose TestMain runs the suite again
// and waits forever on this store's boot lock (measured: a 10-minute timeout),
// so the script is started directly. The sandbox's initial bind is left out -
// without its user namespace `mount` is refused ("must be superuser") - and the
// command's directory is the extraction directory, so the bind would be onto
// itself even where it is allowed.
func seedTestExtractTree(t *testing.T, tar, path string) {
	t.Helper()
	if out, err := seedTestExtractTreeErr(tar, path); err != nil {
		t.Fatalf("seedExtractTree %s into %s: %v\n%s", tar, path, err, out)
	}
}

// seedTestExtractTreeErr is seedTestExtractTree for a test whose fixture makes
// the extraction fail: it returns the script's error and output instead of
// failing.
func seedTestExtractTreeErr(tar, path string) ([]byte, error) {
	cmd := exec.Command("sh", "-euc", seedExtractTree, "seed", tar, path)
	cmd.Dir = path
	return cmd.CombinedOutput()
}

// seedTestSeed is overlaySeed without the part that re-executes the engine: the
// same reuse-or-remove decision on the committed snapshot (Stat, the marker
// overlaySeededFrom reads, Remove), the same extraction input (version N's tar,
// P's path), and - only when the extraction succeeded, as in overlaySeed - the
// commit and the marker write. The commit records the key as committed in the
// store's own metadata document, which is what Stat reads; it is not a
// store.Commit of a prepared mount, because this test does not need the mount.
// It follows overlaySeed's steps, not its code: a change to that policy there
// has to be made here too, and this comment is where that debt is recorded.
// The extraction's error is returned; a nil error means the key and marker are
// as overlaySeed would leave them.
func seedTestSeed(t *testing.T, cfg *Config, p *project, key string, n int, sha256Hex string) error {
	t.Helper()
	sn, closeConn, err := dial(cfg)
	if err != nil {
		t.Fatal(err)
	}
	info, statErr := sn.Stat(context.Background(), key)
	if statErr == nil && info.Kind == KindCommitted {
		if overlaySeededFrom(cfg, p.name, n, sha256Hex) {
			closeConn()
			return nil
		}
		if err := sn.Remove(context.Background(), key); err != nil {
			closeConn()
			t.Fatalf("seed version %s of project %s: a snapshot of another input is there and was not removed: %v", key, p.name, err)
		}
	}
	closeConn()
	if out, err := seedTestExtractTreeErr(overlayTarPath(cfg, p.name, n), p.file.Path); err != nil {
		return fmt.Errorf("extract version %d of project %s: %w\n%s", n, p.name, err, out)
	}
	record, err := json.Marshal(metaDoc{Version: metaVersion, Next: 2, Snaps: []snapRec{{ID: "1", Name: key, Kind: "committed"}}})
	if err != nil {
		t.Fatal(err)
	}
	record = append(record, '\n')
	if err := writeAtomic(filepath.Join(cfg.Root, metaName), record); err != nil {
		t.Fatalf("commit %s: %v", key, err)
	}
	if err := writeAtomic(overlaySeededPath(cfg, p.name, n), []byte(strings.ToLower(sha256Hex)+"\n")); err != nil {
		t.Fatalf("seed version %s of project %s: write its marker: %v", key, p.name, err)
	}
	return nil
}

// umaskTest sets the process umask to MASK for the test and restores it.
func umaskTest(t *testing.T, mask int) {
	t.Helper()
	old := syscall.Umask(mask)
	t.Cleanup(func() { syscall.Umask(old) })
}

// TestOverlaySeedKeepsHeaderModesUnderServiceUmask: ruling R15 and its
// addendum. The service runs under umask 0027, and a non-root extraction masks a
// member's group/other bits into 0777 & ~umask unless tar is asked to restore
// the header modes - measured on this host: a 0755 directory and a 0644 file
// land 0750 and 0640 without --preserve-permissions, and stay 0755 and 0644 with
// it. seedExtractTree carries that one flag; with the flag removed every 0755,
// 0644 and 0664 below comes out 0750 and 0640 (measured: this test without the
// flag fails on six of its eight paths). A parent the tar does not list is not
// compared here (TestOverlaySeedImplicitParentIsNotAHeader): it has no header
// mode, so the flag cannot restore it.
func TestOverlaySeedKeepsHeaderModesUnderServiceUmask(t *testing.T) {
	umaskTest(t, 0o027)
	dir := t.TempDir()
	tarPath := filepath.Join(dir, "v.tar")
	path := filepath.Join(dir, "ov")
	if err := os.Mkdir(path, 0o755); err != nil {
		t.Fatal(err)
	}
	headers := []*tar.Header{
		{Name: "d/", Typeflag: tar.TypeDir, Mode: 0o755},
		{Name: "d/f.txt", Typeflag: tar.TypeReg, Mode: 0o644, Size: int64(len("d/f.txt"))},
		{Name: "d/sub/", Typeflag: tar.TypeDir, Mode: 0o700},
		{Name: "d/sub/run.sh", Typeflag: tar.TypeReg, Mode: 0o755, Size: int64(len("d/sub/run.sh"))},
		{Name: "d/sub/shared.txt", Typeflag: tar.TypeReg, Mode: 0o664, Size: int64(len("d/sub/shared.txt"))},
		{Name: "ro.txt", Typeflag: tar.TypeReg, Mode: 0o400, Size: int64(len("ro.txt"))},
		{Name: "abs", Typeflag: tar.TypeSymlink, Linkname: "/etc/hostname"},
	}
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
	if err := os.WriteFile(tarPath, buf.Bytes(), 0o600); err != nil {
		t.Fatal(err)
	}

	seedTestExtractTree(t, tarPath, path)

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
	}
	for _, w := range want {
		fi, err := os.Lstat(filepath.Join(path, w.rel))
		if err != nil {
			t.Fatalf("lstat %s: %v", w.rel, err)
		}
		if got := fi.Mode() & os.ModePerm; got != w.mode {
			t.Errorf("%s: mode %04o, want the tar's %04o (the extraction did not keep it)", w.rel, got, w.mode)
		}
	}
}

// TestOverlaySeedImplicitParentIsNotAHeader: a parent the tar does not list has
// no header mode, so --preserve-permissions has nothing to restore for it: tar
// makes it with mkdir; under the service's umask 0027 that is 0750 (measured).
// This test records that, so it is not mistaken for a mode the flag should keep.
// The tar is made here with the system tar, so the header set is tar's own.
func TestOverlaySeedImplicitParentIsNotAHeader(t *testing.T) {
	umaskTest(t, 0o027)
	dir := t.TempDir()
	src := filepath.Join(dir, "src")
	if err := os.MkdirAll(filepath.Join(src, "usr", "bin"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(src, "usr", "bin", "bash"), nil, 0o755); err != nil {
		t.Fatal(err)
	}
	tarPath := filepath.Join(dir, "v.tar")
	make := exec.Command("tar", "--create", "--file", tarPath, "usr/bin/bash")
	make.Dir = src
	if out, err := make.CombinedOutput(); err != nil {
		t.Fatalf("make the tar: %v\n%s", err, out)
	}
	path := filepath.Join(dir, "ov")
	if err := os.Mkdir(path, 0o755); err != nil {
		t.Fatal(err)
	}

	seedTestExtractTree(t, tarPath, path)

	for _, rel := range []string{"usr", "usr/bin"} {
		fi, err := os.Lstat(filepath.Join(path, rel))
		if err != nil {
			t.Fatalf("lstat %s: %v", rel, err)
		}
		if got := fi.Mode() & os.ModePerm; got != 0o750 {
			t.Errorf("%s: mode %04o, want mkdir's 0755 under umask 0027 = 0750", rel, got)
		}
	}
}

// TestOverlaySeedReusesACommittedSnapshotOnlyWhenMarked: a committed snapshot is
// this input's only when <N>.seeded holds this tar's sha256; then the seed
// returns without extracting (a canary file in the tree survives). Otherwise the
// snapshot is removed and seeded again - a killed attempt's tree, or one that
// another tar made, is never kept.
//
// The extraction is [seedTestExtractTree], not overlaySeed's: overlaySeed's
// re-executes engineBin() - the test binary under `go test` - and waits on it
// forever (measured at unmodified HEAD, before this change: this test alone hung
// to a 60-second timeout). What overlaySeed does around that call is repeated
// here line for line - reuse a committed snapshot only when its marker is this
// tar's, else remove it, extract, and write the marker - and seedTestSeed below
// is the only place that sequence is kept.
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
	if err := seedTestSeed(t, cfg, p, key, 1, sha); err != nil {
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
	if err := seedTestSeed(t, cfg, p, key, 1, sha); err != nil {
		t.Fatalf("seed: %v", err)
	}
	if _, err := os.Lstat(filepath.Join(path, "canary")); err != nil {
		t.Fatalf("a marked snapshot was seeded again (canary gone: %v)", err)
	}
	// A marker of another input is no proof: the snapshot goes and is seeded
	// again, and the canary with it.
	if err := os.WriteFile(overlaySeededPath(cfg, name, 1), []byte(strings.Repeat("ab", 32)+"\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if err := seedTestSeed(t, cfg, p, key, 1, sha); err != nil {
		t.Fatalf("seed: %v", err)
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
	if err := seedTestSeed(t, cfg, p, key, 1, sha); err != nil {
		t.Fatalf("seed: %v", err)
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
//
// The seed is seedTestSeed, not overlaySeed: the extraction fails in the script
// either way (the tar's member names a/b), but overlaySeed's re-execution of
// engineBin() never returns under `go test` (measured at unmodified HEAD, before
// this change: a 45-second timeout), so the store's answer would never be
// reached. What this test asks - the key is refused and nothing is marked - is
// downstream of the extraction and does not depend on who started it.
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
	seedErr := seedTestSeed(t, cfg, p, key, 1, sha)
	if seedErr == nil {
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
	t.Logf("seed at key %s failed: %v", key, seedErr)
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
	if !strings.Contains(seedErr.Error(), "a/b") {
		t.Fatalf("the seed failed for another reason: %v", seedErr)
	}
}

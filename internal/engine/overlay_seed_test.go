package engine

// The seed's side of an overlay version (overlaySeed, overlayExtract): the
// marker a committed snapshot is reused by, what a failed seed leaves behind,
// and the script's rule on header modes (ruling R15). The extraction's `run
// -commit` needs a config file and an absolute -config, which a unit test does
// not have (measured: `plugin socket is missing`, and with -config "" a child
// that never exits), so these tests pass overlaySeedWith an extraction of their
// own and run the script itself; cpp/tests/overlay_seed_test.cpp drives the
// whole in-process seed, preparing, extracting and committing.

import (
	"archive/tar"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
)

// seedTestConfig is the pipeline's directories for a seed test: the store the
// seed prepares in, the projects directory with its overlay base, and the
// leases for version keys.
func seedTestConfig(t *testing.T) *Config {
	t.Helper()
	d := t.TempDir()
	cfg := &Config{Root: filepath.Join(d, "root"), State: filepath.Join(d, "state"), View: filepath.Join(d, "view"),
		Projects: filepath.Join(d, "projects"), ProjectPaths: []string{filepath.Dir(d)}, LockTimeoutSeconds: 5}
	for _, dir := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects, cfg.leaseDir(), cfg.lockDir(), cfg.folderStateDir()} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			t.Fatal(err)
		}
	}
	return cfg
}

// seedTestTar writes HEADERS as a tar (a regular member's body is BODIES[name],
// or its name) at PATH.
func seedTestTar(t *testing.T, path string, headers []*tar.Header, bodies map[string]string) {
	t.Helper()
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
			body, ok := bodies[h.Name]
			if !ok {
				body = h.Name
			}
			if _, err := tw.Write([]byte(body)); err != nil {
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
}

// seedTestProject writes HEADERS as version N's tar of project NAME, whose path
// is PATH, records the project as up does, and returns the tar's sha256 in hex.
func seedTestProject(t *testing.T, cfg *Config, name, path string, n int, headers []*tar.Header) string {
	t.Helper()
	if err := os.MkdirAll(overlayBaseDir(cfg, name), 0700); err != nil {
		t.Fatal(err)
	}
	tarPath := overlayTarPath(cfg, name, n)
	seedTestTar(t, tarPath, headers, nil)
	data, err := os.ReadFile(tarPath)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(path, 0755); err != nil {
		t.Fatal(err)
	}
	file := "version: 1\nproject: " + name + "\npath: " + path + "\n"
	record, err := json.Marshal(map[string]any{"file": file, "epoch": 1, "kind": overlayKindName, "down": false})
	if err != nil {
		t.Fatal(err)
	}
	if err := writeAtomic(filepath.Join(cfg.Projects, name+".json"), record); err != nil {
		t.Fatal(err)
	}
	sum := sha256.Sum256(data)
	return hex.EncodeToString(sum[:])
}

// seedTestProjectOf is the project record seedTestProject writes (epoch 1).
func seedTestProjectOf(cfg *Config, name, path string) *project {
	return &project{name: name, cfg: cfg, file: &projectFile{Path: path},
		state: projectState{Epoch: 1, Kind: overlayKindName}}
}

// seedTestStore opens the store the seed and the test share, as dial does past
// its plugin-socket probe (a unit test serves no plugin).
func seedTestStore(t *testing.T, cfg *Config) (Snapshotter, func()) {
	t.Helper()
	sn, err := openStoreShared(cfg.Root)
	if err != nil {
		t.Fatal(err)
	}
	return backend{sn, cfg.Root}, func() { sn.Close() }
}

// seedTree is what overlaySeed does with the tree a successful extraction
// left: Prepare, Commit, the commit's usage (a committed snapshot without it
// fails usage in the store), then the marker.
func seedTree(t *testing.T, cfg *Config, p *project, key, sha256Hex string) error {
	t.Helper()
	ctx := context.Background()
	sn, closeConn := seedTestStore(t, cfg)
	defer closeConn()
	active := "build-" + newID()
	if _, err := sn.Prepare(ctx, active, ""); err != nil {
		return err
	}
	if err := sn.Commit(ctx, key, active); err != nil {
		_ = sn.Remove(ctx, active)
		return err
	}
	if _, err := sn.Usage(ctx, key); err != nil {
		_ = sn.Remove(ctx, key)
		return err
	}
	return writeAtomic(overlaySeededPath(cfg, p.name, 1), []byte(strings.ToLower(sha256Hex)+"\n"))
}

// TestOverlaySeedReusesACommittedSnapshotOnlyWhenMarked: a committed snapshot is
// this input's only when <N>.seeded holds this tar's sha256, then the seed
// returns without extracting. A marker of another input, or no marker, is a
// killed attempt's or another tar's: the snapshot goes and the tar is extracted
// again.
func TestOverlaySeedReusesACommittedSnapshotOnlyWhenMarked(t *testing.T) {
	cfg := seedTestConfig(t)
	path := filepath.Join(filepath.Dir(cfg.Projects), "ov")
	p := seedTestProjectOf(cfg, "ov", path)
	sha := seedTestProject(t, cfg, "ov", path, 1, []*tar.Header{
		{Name: "f.txt", Typeflag: tar.TypeReg, Mode: 0o644, Size: int64(len("f.txt"))},
	})
	key := overlayVersionKey(p, 1)
	calls := 0
	extract := func(ctx context.Context) error {
		calls++
		return seedTree(t, cfg, p, key, sha)
	}
	if err := overlaySeedWith(context.Background(), cfg, p, key, 1, sha, extract); err != nil {
		t.Fatalf("seed: %v", err)
	}
	if calls != 1 {
		t.Fatalf("the seed extracted %d times, want once", calls)
	}
	if !overlaySeededFrom(cfg, p.name, 1, sha) {
		t.Fatal("the seed's marker does not name its own input")
	}
	// This input's marker: reused, no extraction.
	if err := overlaySeedWith(context.Background(), cfg, p, key, 1, sha, extract); err != nil {
		t.Fatalf("reseed over this input's marker: %v", err)
	}
	if calls != 1 {
		t.Fatalf("this input's marker did not prove the snapshot: extracted %d times, want once", calls)
	}
	for _, other := range []string{strings.Repeat("ab", 32), ""} {
		if other == "" {
			if err := os.Remove(overlaySeededPath(cfg, p.name, 1)); err != nil {
				t.Fatal(err)
			}
		} else if err := os.WriteFile(overlaySeededPath(cfg, p.name, 1), []byte(other+"\n"), 0600); err != nil {
			t.Fatal(err)
		}
		before := calls
		if err := overlaySeedWith(context.Background(), cfg, p, key, 1, sha, extract); err != nil {
			t.Fatalf("reseed over [%s]: %v", other, err)
		}
		if calls != before+1 {
			t.Fatalf("reseed over [%s] did not extract again", other)
		}
	}
}

// TestOverlaySeedFailureAfterPrepareLeavesNothing: the extraction fails after
// the project path was prepared and before the marker. The seed names the
// failure with the version and its tar, and no snapshot is committed under the
// key, no active snapshot is left for the sweep to find, and no marker claims
// the version. The C++ seed is held to the same rule on a real mid-extraction
// failure (cpp/tests/overlay_seed_test.cpp).
func TestOverlaySeedFailureAfterPrepareLeavesNothing(t *testing.T) {
	cfg := seedTestConfig(t)
	path := filepath.Join(filepath.Dir(cfg.Projects), "ov")
	p := seedTestProjectOf(cfg, "ov", path)
	sha := seedTestProject(t, cfg, "ov", path, 1, []*tar.Header{
		{Name: "a", Typeflag: tar.TypeReg, Mode: 0o644, Size: int64(len("a"))},
		{Name: "a/b", Typeflag: tar.TypeReg, Mode: 0o644, Size: int64(len("a/b"))},
	})
	key := overlayVersionKey(p, 1)
	extraction := errors.New("mkdir " + path + "/a: File exists")
	err := overlaySeedWith(context.Background(), cfg, p, key, 1, sha, func(context.Context) error { return extraction })
	if !errors.Is(err, extraction) {
		t.Fatalf("the seed returned %v, want the extraction's failure", err)
	}
	if !strings.Contains(err.Error(), key) || !strings.Contains(err.Error(), overlayTarPath(cfg, "ov", 1)) {
		t.Fatalf("the seed's failure %q does not name the version and its tar", err)
	}
	if _, err := os.Stat(overlaySeededPath(cfg, p.name, 1)); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("a failed seed left a marker (err %v), want none", err)
	}
	sn, closeConn := seedTestStore(t, cfg)
	defer closeConn()
	if _, err := sn.Stat(context.Background(), key); !isNotFound(err) {
		t.Fatalf("a failed seed left %s: %v", key, err)
	}
	var left []string
	if err := sn.Walk(context.Background(), func(_ context.Context, info Info) error {
		if info.Kind == KindActive || info.Kind == KindView {
			left = append(left, info.Name)
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}
	if len(left) != 0 {
		t.Fatalf("a failed seed left active snapshots %v, want none", left)
	}
}

// TestOverlayExtractKeepsHeaderModesUnderServiceUmask is the script's rule, run
// with no overlay layer in PWD (the sandbox is not there in a unit test, so the
// bind step is left out and the script writes into the project path itself). A
// non-root extraction creates each member 0777 & ~umask and restores the header
// bits only when the owner may chmod - measured: under 0027 GNU tar alone
// leaves d/ 0750 and d/f.txt 0640 - so the script's chmod is what makes them
// the tar's. The implicit parent usr/ (no header) keeps mkdir's 0755 masked,
// 0750, as before.
//
// The listing runs after the extraction with the same umask and records the
// modes BEFORE it relaxes any directory: d (0750) and d/sub (0700) lack group
// search, and this test's own process searches them only as their owner (see
// evalAsOwner on why this host's effective groups make an ordinary Go lstat a
// different measurement).
func TestOverlayExtractKeepsHeaderModesUnderServiceUmask(t *testing.T) {
	d := t.TempDir()
	bodies := map[string]string{"d/f.txt": "hello\n", "d/sub/run.sh": "#!/bin/sh\n", "d/sub/shared.txt": "shared\n", "ro.txt": "x"}
	tarPath := filepath.Join(d, "base.tar")
	seedTestTar(t, tarPath, []*tar.Header{
		{Name: "d/", Typeflag: tar.TypeDir, Mode: 0o755},
		{Name: "d/f.txt", Typeflag: tar.TypeReg, Mode: 0o644, Size: int64(len(bodies["d/f.txt"]))},
		{Name: "d/sub/", Typeflag: tar.TypeDir, Mode: 0o700},
		{Name: "d/sub/run.sh", Typeflag: tar.TypeReg, Mode: 0o755, Size: int64(len(bodies["d/sub/run.sh"]))},
		{Name: "d/sub/shared.txt", Typeflag: tar.TypeReg, Mode: 0o664, Size: int64(len(bodies["d/sub/shared.txt"]))},
		{Name: "ro.txt", Typeflag: tar.TypeReg, Mode: 0o400, Size: int64(len(bodies["ro.txt"]))},
		{Name: "abs", Typeflag: tar.TypeSymlink, Linkname: "/etc/hostname"},
		// A member whose parents the tar does not list, with a backslash and a
		// space in its name: tar -tv (and --quoting-style=escape) prints the
		// backslash escaped and the space plain, and a symlink's target after
		// its name (measured) - none of which the script may take for the
		// file's name. A PAX header is what Go's archive/tar writes for such a
		// name (FormatGNU is binary and refuses it); the members above are
		// plain ustar, as the engine's own test tars are.
		{Name: "usr/bin/a\\b c", Typeflag: tar.TypeReg, Mode: 0o600, Size: int64(len("usr/bin/a\\b c")), Format: tar.FormatPAX},
	}, bodies)
	if !strings.Contains(overlayExtract, `mount --bind "$PWD" "$2"`) {
		t.Fatal("overlayExtract no longer binds the view; this test must take the step out")
	}
	script := strings.Replace(overlayExtract, `mount --bind "$PWD" "$2"`, `:`, 1)
	cwd := filepath.Join(d, "cwd")
	target := filepath.Join(d, "target")
	if err := os.Mkdir(cwd, 0700); err != nil {
		t.Fatal(err)
	}
	run := func() error {
		cmd := exec.Command("/bin/bash", "-euc", script, "seed", tarPath, target)
		cmd.Dir = cwd
		cmd.Stdout, cmd.Stderr = os.Stderr, os.Stderr
		return cmd.Run()
	}
	old := syscall.Umask(0o027)
	defer syscall.Umask(old)
	if err := run(); err != nil {
		t.Fatalf("the extraction: %v", err)
	}
	// The modes as the extraction left them, read as the owner before any
	// directory is relaxed for this test's walk (its own process searches
	// 0750/0700 directories as their owner; see evalAsOwner).
	list := `T=$1
stat -c '%A %n' "$T/d" "$T/d/sub" "$T/usr" "$T/usr/bin"
chmod 755 "$T/d" "$T/d/sub" "$T/usr"
chmod 750 "$T/usr/bin"
stat -c '%A %n' "$T/d/f.txt" "$T/d/sub/run.sh" "$T/d/sub/shared.txt" "$T/ro.txt" "$T/usr/bin/a\\b c"
chmod 755 "$T/d" "$T/d/sub" "$T/usr"
chmod 750 "$T/usr/bin"
`
	cmd := exec.Command("/bin/bash", "-euc", list, "list", target)
	cmd.Stderr = os.Stderr
	out, err := cmd.Output()
	if true {
		t.Logf("list script:\n%s", list)
	}
	if err != nil {
		t.Fatalf("list the tree: %v", err)
	}
	got := map[string]string{}
	for _, line := range strings.Split(strings.TrimSpace(string(out)), "\n") {
		fields := strings.SplitN(line, " ", 2)
		got[strings.TrimPrefix(fields[1], target+"/")] = fields[0]
	}
	want := map[string]string{
		"d":                "0755",
		"d/f.txt":          "0644",
		"d/sub":            "0700",
		"d/sub/run.sh":     "0755",
		"d/sub/shared.txt": "0664",
		"ro.txt":           "0400",
		"usr":              "0750",
		"usr/bin":          "0750",
		"usr/bin/a\\b c":   "0600",
	}
	for rel, mode := range want {
		if g, ok := got[rel]; !ok || !strings.HasSuffix(g, mode) {
			t.Errorf("%s: %q, want the tar's %s (umask 0027 masked it)", rel, g, mode)
		}
	}
	if len(got) != len(want) {
		t.Errorf("listed %d entries %v, want %d", len(got), got, len(want))
	}
	// The script again over the tree as the extractor left it: it clears the
	// target first (find -mindepth 1 -delete), which the owner does through a
	// 0750 directory and another account would not.
	if err := run(); err != nil {
		t.Fatalf("the extraction, again over the tree it left: %v", err)
	}
}

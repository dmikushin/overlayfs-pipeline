package main

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

const breakdownTmpfsEnv = "BS_TEST_BREAKDOWN_TMPFS"

// TestSpaceBreakdownSums lays out every consumer the engine writes on a
// private tmpfs (its own mount namespace, no sudo) with known sizes, plus one
// file outside the engine, and checks that status's breakdown attributes each
// consumer exactly, names the largest worktree, and that consumers plus
// outside_engine equal the filesystem's usage: outside_engine is exactly the
// foreign file (within E would hide an omitted consumer smaller than E).
func TestSpaceBreakdownSums(t *testing.T) {
	dir := os.Getenv(breakdownTmpfsEnv)
	if dir == "" {
		mnt := t.TempDir()
		cmd := exec.Command("unshare", "-Um", "--map-current-user", "--keep-caps", "sh", "-c",
			`mount -t tmpfs -o size=64m none "$0" && exec "$@"`, mnt, os.Args[0], "-test.run", "^TestSpaceBreakdownSums$", "-test.v")
		cmd.Env = append(os.Environ(), breakdownTmpfsEnv+"="+mnt)
		out, err := cmd.CombinedOutput()
		if err != nil || !strings.Contains(string(out), "--- PASS: TestSpaceBreakdownSums") {
			t.Fatalf("breakdown on a private tmpfs failed: %v\n%s", err, out)
		}
		t.Log(string(out))
		return
	}
	const k = 1024
	write := func(path string, size int) {
		t.Helper()
		if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, make([]byte, size), 0600); err != nil {
			t.Fatal(err)
		}
	}
	cfg := Config{Root: filepath.Join(dir, "root"), State: filepath.Join(dir, "state"), View: filepath.Join(dir, "view"),
		Projects: filepath.Join(dir, "projects"), WorktreeLayers: filepath.Join(dir, "layers"),
		LogFile: filepath.Join(dir, "log", "audit.jsonl"), ProjectPaths: []string{dir}, LogMaxBytes: 1 << 20, LogKeep: 2}
	wtRoot := filepath.Join(dir, "wt")
	yml := fmt.Sprintf("version: 1\nproject: p\nworktree:\n  root: %s\n  name: w-{name}\nlanding:\n  path: %s\n  seed: s.sh\n  verify: v.sh\n  caches:\n    cc: %s\n",
		wtRoot, filepath.Join(dir, "land"), filepath.Join(dir, "cache", "cc"))
	if _, err := parseProjectFile(&cfg, []byte(yml)); err != nil {
		t.Fatal(err)
	}
	record := fmt.Sprintf(`{"file":%q,"epoch":1}`, yml)
	write(filepath.Join(cfg.Projects, "p.json"), 0)
	if err := os.WriteFile(filepath.Join(cfg.Projects, "p.json"), []byte(record), 0600); err != nil {
		t.Fatal(err)
	}
	write(filepath.Join(cfg.Projects, "p.git", "objects", "pack"), 12*k) // + one page of record
	write(filepath.Join(cfg.Root, "snapshots", "1", "fs", "a"), 100*k)
	write(filepath.Join(cfg.Root, "metadata.db"), 32*k)
	obj := filepath.Join(cfg.WorktreeLayers, "p", "objects", "ab", "cdef")
	write(obj, 200*k)
	layer := filepath.Join(cfg.WorktreeLayers, "p", "layers", "L1")
	if err := os.MkdirAll(layer, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.Link(obj, filepath.Join(layer, "linked")); err != nil {
		t.Fatal(err)
	}
	write(filepath.Join(layer, "own"), 48*k)
	write(filepath.Join(cfg.View, "v", "x"), 4*k)
	write(filepath.Join(execDir(&cfg), "p", "req", "x"), 28*k)
	write(filepath.Join(cfg.State, "head"), 4*k)
	write(cfg.LogFile, 16*k)
	write(filepath.Join(dir, "cache", "cc", "blob"), 72*k)
	uppers := filepath.Join(wtRoot, fmt.Sprintf(".overlayfs-pipeline-wt-%d", os.Getuid()), "p")
	write(filepath.Join(uppers, "big", "upper", "f"), 300*k)
	write(filepath.Join(uppers, "big", "trash", "1-1", "t"), 40*k)
	write(filepath.Join(uppers, "small", "upper", "f"), 8*k)
	write(filepath.Join(dir, "foreign"), 120*k)
	fillReserve(&cfg)
	reserveBytes := uint64(reserveSpares*reserveSpareBytes + 4096)

	var got *spaceFS
	for _, f := range spaceBreakdown(&cfg) {
		if f.Mount == dir {
			got = f
		}
	}
	if got == nil {
		t.Fatalf("no report for the filesystem at %s", dir)
	}
	want := map[string]uint64{
		"engine.reserve":        reserveBytes,
		"store.blob_objects":    200 * k,
		"store.worktree_layers": 48 * k,
		"store.snapshots":       132 * k,
		"store.temporary":       32 * k,
		"store.repositories":    16 * k,
		"engine.state":          4 * k,
		"engine.logs":           16 * k,
		"cache_volumes":         72 * k,
		"worktree.uppers":       308 * k,
		"worktree.trash":        40 * k,
	}
	var sum uint64
	seen := map[string]bool{}
	for _, c := range got.Consumers {
		seen[c.Consumer] = true
		sum += c.Bytes
		if c.Bytes != want[c.Consumer] {
			t.Errorf("consumer %s: %d bytes, want %d (paths %v)", c.Consumer, c.Bytes, want[c.Consumer], c.Paths)
		}
		if c.Reclaim == "" {
			t.Errorf("consumer %s has no reclaim hint", c.Consumer)
		}
		if c.Consumer == "worktree.uppers" {
			if len(c.Top) != 2 || c.Top[0].Name != fmt.Sprintf("%d/big", os.Getuid()) || c.Top[0].Bytes != 300*k {
				t.Errorf("top worktrees: %+v", c.Top)
			}
		}
	}
	for name := range want {
		if !seen[name] {
			t.Errorf("consumer %s missing from the breakdown", name)
		}
	}
	if got.OutsideB != 120*k {
		t.Errorf("outside_engine=%d bytes, want exactly the foreign file's %d", got.OutsideB, 120*k)
	}
	if diff := int64(got.UsedBytes) - int64(sum) - 120*k; diff < 0 || uint64(diff) > reserveBytes {
		t.Errorf("consumers %d + foreign %d differ from used %d by %d, more than E=%d", sum, 120*k, got.UsedBytes, diff, reserveBytes)
	}
	t.Logf("used=%d consumers=%d outside=%d inodes used=%d outside=%d", got.UsedBytes, sum, got.OutsideB, got.UsedInodes, got.OutsideI)
}

// TestMaintenanceLockNoStarvation: shared holders that overlap without a
// gap (builds around Prepare and Commit) must not keep an exclusive taker (a
// sweep) out; review B-2 measured 5 s of starvation without the gate.
func TestMaintenanceLockNoStarvation(t *testing.T) {
	cfg := &Config{State: t.TempDir(), LockTimeoutSeconds: 3}
	stop := make(chan struct{})
	done := make(chan struct{})
	for i := range 4 {
		go func() {
			defer func() { done <- struct{}{} }()
			time.Sleep(time.Duration(i) * 7 * time.Millisecond) // staggered: always one holder
			for {
				select {
				case <-stop:
					return
				default:
				}
				lock, err := lockMaintenance(cfg, unix.LOCK_SH)
				if err != nil {
					continue
				}
				time.Sleep(30 * time.Millisecond)
				lock.Close()
			}
		}()
	}
	time.Sleep(100 * time.Millisecond)
	started := time.Now()
	lock, err := lockMaintenance(cfg, unix.LOCK_EX)
	took := time.Since(started)
	close(stop)
	if err == nil {
		lock.Close()
	}
	for range 4 {
		<-done
	}
	if err != nil || took > time.Second {
		t.Fatalf("exclusive maintenance lock under overlapping shared holders: took %s, error %v", took, err)
	}
	t.Logf("exclusive lock taken after %s", took)
}

// TestSpaceUnreadableNamed: uppers the caller cannot read (an agent's 0700
// directory seen by the service) are named with their owner's uid, and the
// line says who can see inside (review B-3).
func TestSpaceUnreadableNamed(t *testing.T) {
	root := t.TempDir()
	private := filepath.Join(root, fmt.Sprintf(".overlayfs-pipeline-wt-%d", os.Getuid()), "p")
	if err := os.MkdirAll(filepath.Join(private, "w"), 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(private, 0); err != nil {
		t.Fatal(err)
	}
	defer os.Chmod(private, 0700)
	if _, err := os.ReadDir(private); err == nil {
		t.Skip("this caller reads a mode-0 directory (CAP_DAC_OVERRIDE): nothing is unreadable")
	}
	w := newSpaceWalker()
	w.uppers("p", root)
	clientStdout.mu.Lock()
	clientStdout.buf.Reset()
	clientStdout.mu.Unlock()
	var fss []*spaceFS
	for _, dev := range w.devs {
		fss = append(fss, w.fss[dev])
	}
	printSpace(fss)
	clientStdout.mu.Lock()
	out := clientStdout.buf.String()
	clientStdout.buf.Reset()
	clientStdout.mu.Unlock()
	want := fmt.Sprintf("uid %d: %s", os.Getuid(), private)
	if !strings.Contains(out, "unreadable=1 ") || !strings.Contains(out, want) || !strings.Contains(out, "as that uid, or as root") {
		t.Fatalf("unreadable uppers not named (want %q):\n%s", want, out)
	}
}

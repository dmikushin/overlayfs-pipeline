package engine

import (
	"context"
	"fmt"
	"io"
	"net"
	"os"
	"path/filepath"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// stale ages a file past atomicTempAge, as a killed writer leaves it.
func stale(t *testing.T, path string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte("x"), 0600); err != nil {
		t.Fatal(err)
	}
	old := time.Now().Add(-2 * time.Hour)
	if err := os.Chtimes(path, old, old); err != nil {
		t.Fatal(err)
	}
}

// R4 (slice r4-none): spool killed between CreateTemp and its unlink leaves
// projects/.incoming/<what>-<n>; recoveryPass's sweepIncoming removes it, a
// fresh one (a live spool) stays, and a second pass is a no-op.
func TestSweepIncomingAfterKilledSpool(t *testing.T) {
	cfg := &Config{State: t.TempDir(), Projects: t.TempDir()}
	left := filepath.Join(cfg.Projects, ".incoming", "objects-123456")
	stale(t, left)
	fresh := filepath.Join(cfg.Projects, ".incoming", "modules-654321")
	if err := os.WriteFile(fresh, nil, 0600); err != nil {
		t.Fatal(err)
	}
	for range 2 {
		sweepIncoming(cfg)
		if _, err := os.Stat(left); !os.IsNotExist(err) {
			t.Fatalf("killed spool file %s kept: %v", left, err)
		}
		if _, err := os.Stat(fresh); err != nil {
			t.Fatalf("live spool file %s removed: %v", fresh, err)
		}
	}
}

// R4 (slice r4-none): receiveObjectsFrom killed outright leaves its
// quarantine objects/incoming-* (its defer skipped), or, killed between its
// renames, a pack without its .idx in objects/pack. sweepQuarantines (every
// recoveryPass) removes both in canonical repositories and mirrors; a
// fresh quarantine (a live index-pack) and an indexed pack stay; rerun is a
// no-op.
func TestSweepQuarantinesAfterKilledReceive(t *testing.T) {
	cfg := &Config{State: t.TempDir(), Projects: t.TempDir()}
	repo := filepath.Join(cfg.Projects, "p.git")
	mirror := filepath.Join(cfg.Projects, "p.modules", "sub.git")
	deadQ := filepath.Join(repo, "objects", "incoming-AAAA")
	stale(t, filepath.Join(deadQ, "pack", "tmp_pack_1"))
	old := time.Now().Add(-2 * time.Hour)
	_ = os.Chtimes(filepath.Join(deadQ, "pack"), old, old)
	_ = os.Chtimes(deadQ, old, old)
	liveQ := filepath.Join(mirror, "objects", "incoming-BBBB")
	if err := os.MkdirAll(filepath.Join(liveQ, "pack"), 0700); err != nil {
		t.Fatal(err)
	}
	orphan := filepath.Join(mirror, "objects", "pack", "pack-1.pack")
	stale(t, orphan)
	stale(t, filepath.Join(mirror, "objects", "pack", "pack-1.rev"))
	indexed := filepath.Join(repo, "objects", "pack", "pack-2.pack")
	stale(t, indexed)
	stale(t, filepath.Join(repo, "objects", "pack", "pack-2.idx"))
	for range 2 {
		sweepQuarantines(cfg)
		for _, p := range []string{deadQ, orphan, filepath.Join(mirror, "objects", "pack", "pack-1.rev")} {
			if _, err := os.Stat(p); !os.IsNotExist(err) {
				t.Fatalf("left by a killed receive: %s kept: %v", p, err)
			}
		}
		for _, p := range []string{liveQ, indexed} {
			if _, err := os.Stat(p); err != nil {
				t.Fatalf("%s removed: %v", p, err)
			}
		}
	}
}

// R4 (slice r4-none): prepared spools into an O_TMPFILE file, which never has
// a name in TMPDIR: a client killed at any point leaves nothing there (before,
// a kill between CreateTemp and its unlink left a named file no pass sweeps).
// The test holds the spool open while it inspects TMPDIR, as a kill would.
func TestPreparedLeavesNoName(t *testing.T) {
	dir := t.TempDir()
	t.Setenv("TMPDIR", dir)
	r, w, err := os.Pipe()
	if err != nil {
		t.Fatal(err)
	}
	go func() { w.WriteString("pack-bytes"); w.Close() }()
	file, err := prepared(r, func() error {
		if names, _ := os.ReadDir(dir); len(names) != 0 {
			return fmt.Errorf("TMPDIR holds %v while spooling", names)
		}
		return nil
	}, "objects")
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	if names, _ := os.ReadDir(dir); len(names) != 0 {
		t.Fatalf("TMPDIR holds %v with the spool open", names)
	}
	data, err := io.ReadAll(file)
	if err != nil || string(data) != "pack-bytes" {
		t.Fatalf("spool content %q, %v", data, err)
	}
}

// R4 (slice r4-none): archiveSnapshot killed at archive-partial leaves
// <output>.partial-<id> in the caller's directory and its journal;
// finishArchives removes both once the transient's lease is free, keeps a
// live archive's (lease held), and a rerun is a no-op.
func TestFinishArchivesAfterKill(t *testing.T) {
	cfg := &Config{State: t.TempDir()}
	out := t.TempDir()
	dead, live := "arch-dead", "arch-live"
	deadPartial := filepath.Join(out, "a.tar.partial-"+dead)
	livePartial := filepath.Join(out, "b.tar.partial-"+live)
	for id, p := range map[string]string{dead: deadPartial, live: livePartial} {
		if err := beginArchive(cfg, id, p); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(p, []byte("tar"), 0600); err != nil {
			t.Fatal(err)
		}
	}
	lease, err := acquireLease(cfg, live, unix.LOCK_EX)
	if err != nil {
		t.Fatal(err)
	}
	defer lease.Close()
	for range 2 {
		finishArchives(cfg)
		for _, p := range []string{deadPartial, filepath.Join(archiveDir(cfg), dead+".json")} {
			if _, err := os.Stat(p); !os.IsNotExist(err) {
				t.Fatalf("killed archive's %s kept: %v", p, err)
			}
		}
		for _, p := range []string{livePartial, filepath.Join(archiveDir(cfg), live+".json")} {
			if _, err := os.Stat(p); err != nil {
				t.Fatalf("live archive's %s removed: %v", p, err)
			}
		}
	}
}

// R4 (slice adoptfix): serviceRequest's reply and stderr files are O_TMPFILE,
// so a client killed while it waits for the daemon leaves no name anywhere
// (before, CreateTemp put .reply-*/.stderr-* in <uppers> for adopt-state and
// nothing reclaimed them). A fake daemon inspects TMPDIR while it holds the
// request, as a kill would find it, and answers through the passed descriptors.
func TestServiceRequestLeavesNoName(t *testing.T) {
	dir := t.TempDir()
	t.Setenv("TMPDIR", dir)
	sock := filepath.Join(t.TempDir(), "control.sock")
	t.Setenv(controlEnv, sock)
	l, err := net.ListenUnix("unix", &net.UnixAddr{Name: sock, Net: "unix"})
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	seen := make(chan string, 1)
	go func() {
		c, err := l.AcceptUnix()
		if err != nil {
			seen <- err.Error()
			return
		}
		defer c.Close()
		buf, oob := make([]byte, 65536), make([]byte, 4096)
		_, oobn, _, _, err := c.ReadMsgUnix(buf, oob)
		if err != nil {
			seen <- err.Error()
			return
		}
		msgs, _ := unix.ParseSocketControlMessage(oob[:oobn])
		fds, _ := unix.ParseUnixRights(&msgs[0])
		names, _ := os.ReadDir(dir)
		seen <- fmt.Sprint(len(names))
		unix.Write(fds[1], []byte("{\"state\":\"pending\"}\n"))
		unix.Write(fds[2], []byte("err-text"))
		for _, fd := range fds {
			unix.Close(fd)
		}
		c.Write([]byte("{\"exit\":3}\n"))
	}()
	code, out, errb, err := serviceRequest(context.Background(), []string{"folder", "-op", "adopt-state", "-id", "x"})
	if err != nil {
		t.Fatal(err)
	}
	if n := <-seen; n != "0" {
		t.Fatalf("TMPDIR held %s names while the request waited", n)
	}
	if code != 3 || string(out) != "{\"state\":\"pending\"}\n" || string(errb) != "err-text" {
		t.Fatalf("reply code=%d out=%q err=%q", code, out, errb)
	}
	if names, _ := os.ReadDir(dir); len(names) != 0 {
		t.Fatalf("TMPDIR holds %v after the request", names)
	}
}

// R4/B6 (slice adoptfix): a kill between unregisterWorktree's rename into
// <common>/overlayfs-pipeline-unregistered and its delete left the
// registration there; the rerun (journal still present, registration already
// gone: admin "") removes it. Without the sweep the seeded leftover stays.
func TestUnregisterWorktreeSweepsKilledAside(t *testing.T) {
	repo := t.TempDir()
	for _, a := range [][]string{{"init", "-q"}, {"-c", "user.name=x", "-c", "user.email=x@x", "commit", "-q", "--allow-empty", "-m", "b"}} {
		if _, err := adoptGit(repo, nil, nil, a...); err != nil {
			t.Fatal(err)
		}
	}
	wt := filepath.Join(t.TempDir(), "w-a")
	if _, err := adoptGit(repo, nil, nil, "worktree", "add", "-q", "--detach", wt); err != nil {
		t.Fatal(err)
	}
	common := filepath.Join(repo, ".git")
	aside := filepath.Join(common, "overlayfs-pipeline-unregistered")
	left := filepath.Join(aside, "w-old-1700000000000000000")
	if err := os.MkdirAll(left, 0755); err != nil {
		t.Fatal(err)
	}
	os.WriteFile(filepath.Join(left, "gitdir"), []byte("x"), 0644)
	w := &adoptWorktree{repo: repo}
	if err := unregisterWorktree(w, ""); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Lstat(aside); !os.IsNotExist(err) {
		t.Fatalf("the rerun left %s (%v)", aside, err)
	}
	// The normal path: the registration is renamed away and nothing stays.
	admin := filepath.Join(common, "worktrees", "w-a")
	if err := unregisterWorktree(w, admin); err != nil {
		t.Fatal(err)
	}
	for _, p := range []string{admin, aside} {
		if _, err := os.Lstat(p); !os.IsNotExist(err) {
			t.Fatalf("%s is left (%v)", p, err)
		}
	}
}

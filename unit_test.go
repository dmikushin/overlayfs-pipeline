package main

import (
	"bytes"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// Synthetic /proc/self/mountinfo lines; layout per proc_pid_mountinfo(5):
// id parent major:minor root mountpoint mount-options [optional...] - fstype source super-options
const mountinfo = `21 1 0:20 / /dev/shm rw,nosuid,nodev shared:3 - tmpfs tmpfs rw,inode64,usrquota
22 1 8:1 / /data rw,relatime,usrquota shared:4 master:1 - ext4 /dev/sda1 rw
23 1 8:2 / /plain rw,relatime shared:5 - ext4 /dev/sda2 rw,quota_not_an_option
24 1 8:3 / /jq rw - ext4 /dev/sda3 rw,usrjquota=aquota.user,jqfmt=vfsv1
25 1 8:4 / /noopt rw - ext4 /dev/sda4 rw
26 1 8:5 / /broken rw shared:6
`

func TestQuotaInMountinfo(t *testing.T) {
	for id, want := range map[string]bool{"21": true, "22": true, "23": false, "24": true, "25": false} {
		got, err := quotaInMountinfo(mountinfo, id)
		if err != nil || got != want {
			t.Errorf("mount %s: got %v, %v; want %v", id, got, err, want)
		}
	}
	if _, err := quotaInMountinfo(mountinfo, "99"); err == nil {
		t.Error("missing mount id: want error")
	}
	if _, err := quotaInMountinfo(mountinfo+"27 1 8:6 / /x rw a b c d - \n", "27"); err == nil {
		t.Error("malformed line: want error")
	}
}

func TestInterpretQuota(t *testing.T) {
	valid := uint32(63)
	cases := []struct {
		name        string
		q           ifDqblk
		limit, used uint64
		fails       bool
	}{
		{"tmpfs reading measured on this host", ifDqblk{BHardLimit: 211288566, BSoftLimit: 211288566, CurSpace: 174592524288, Valid: valid}, 211288566 * 1024, 174592524288, false},
		{"zeroed reply measured on bcachefs", ifDqblk{Valid: valid}, 0, 0, true},
		{"no valid block limits", ifDqblk{BHardLimit: 10, CurSpace: 5, Valid: 8}, 0, 0, true},
		{"unlimited with accounting", ifDqblk{CurSpace: 4096, Valid: valid}, 0, 4096, false},
		{"soft below hard wins", ifDqblk{BHardLimit: 100, BSoftLimit: 60, CurSpace: 1, Valid: valid}, 60 * 1024, 1, false},
		{"soft only", ifDqblk{BSoftLimit: 60, CurSpace: 1, Valid: valid}, 60 * 1024, 1, false},
	}
	for _, c := range cases {
		limit, used, err := interpretQuota(c.q)
		if (err != nil) != c.fails || limit != c.limit || used != c.used {
			t.Errorf("%s: got %d %d %v", c.name, limit, used, err)
		}
	}
}

func validConfig() Config {
	return Config{Root: "/p/backend", Socket: "/p/run/s.sock", State: "/p/state", View: "/p/view", LogFile: "/p/log/audit.jsonl",
		LogMaxBytes: 4096, LogKeep: 1, CheckpointDepth: 2, UserQuota: "off", MaintenanceEvery: 1,
		LockTimeoutSeconds: 1, PublicationWaitSeconds: 1, PublicationQueueMax: 1, SpeculationDepth: 1, CleanupTimeoutSeconds: 1,
		MaxClients: 1, RequestTimeoutSeconds: 1, ReapIntervalSeconds: 1, SweepTimeoutSeconds: 1, MaxAttempts: 1, ModulePinRetentionSeconds: 1, Control: "/run/c/control.sock"}
}

func TestValidateNesting(t *testing.T) {
	ok := validConfig()
	if err := ok.validate(); err != nil {
		t.Fatalf("valid config rejected: %v", err)
	}
	bad := map[string]func(*Config){
		"state inside view":    func(c *Config) { c.State = "/p/view/state" },
		"view inside state":    func(c *Config) { c.View = "/p/state/v" },
		"root inside state":    func(c *Config) { c.Root = "/p/state/b" },
		"socket inside root":   func(c *Config) { c.Socket = "/p/backend/s.sock" },
		"socket inside view":   func(c *Config) { c.Socket = "/p/view/s.sock" },
		"socket inside state":  func(c *Config) { c.Socket = "/p/state/s.sock" },
		"log inside root":      func(c *Config) { c.LogFile = "/p/backend/a.log" },
		"log inside view":      func(c *Config) { c.LogFile = "/p/view/a.log" },
		"log inside state":     func(c *Config) { c.LogFile = "/p/state/a.log" },
		"publication wait < 1": func(c *Config) { c.PublicationWaitSeconds = 0 },
	}
	for name, mutate := range bad {
		c := validConfig()
		mutate(&c)
		if err := c.validate(); err == nil {
			t.Errorf("%s: accepted", name)
		}
	}
}

func TestAcquireLeaseBounded(t *testing.T) {
	cfg := validConfig()
	cfg.State = t.TempDir()
	defer func() { leaseRaceHook = nil }()
	replaced := 0
	leaseRaceHook = func(path string) { replaced++; os.Remove(path) } // a sweep prunes every time
	if _, err := acquireLease(&cfg, "x", unix.LOCK_SH); err == nil || !strings.Contains(err.Error(), "replaced 6 times") {
		t.Fatalf("want bounded failure, got %v", err)
	}
	if replaced != leaseAttempts {
		t.Fatalf("attempts=%d want %d", replaced, leaseAttempts)
	}
	replaced = 0
	leaseRaceHook = func(path string) {
		if replaced++; replaced == 1 {
			os.Remove(path) // one prune, then the retry wins
		}
	}
	file, err := acquireLease(&cfg, "y", unix.LOCK_SH)
	if err != nil || replaced != 2 {
		t.Fatalf("want success on attempt 2, got attempts=%d err=%v", replaced, err)
	}
	defer file.Close()
	if _, err := os.Stat(filepath.Join(cfg.State, "leases", "y.lease")); err != nil {
		t.Fatalf("held lease file missing: %v", err)
	}
}

// Only /run/systemd/resolve is ever exposed for name resolution, whatever
// /etc/resolv.conf points to (release review: a target /run/systemd/x would
// have bound all of /run/systemd).
func TestResolverDirs(t *testing.T) {
	for _, target := range []string{"/run/systemd/resolve/stub-resolv.conf", "/run/systemd/resolv.conf", "../run/systemd/resolv.conf",
		"/run/systemd/x/resolv.conf", "/run/NetworkManager/resolv.conf", "/run/resolv.conf", "resolv.conf.local", ""} {
		if got := resolverDirs(target); len(got) != 1 || got[0] != "/run/systemd/resolve" {
			t.Errorf("resolverDirs(%q) = %v, want only /run/systemd/resolve", target, got)
		}
	}
}

// The kept tail is exact, and writing is O(len): 256 MiB in 4 KiB writes
// into a 1 MiB tail takes well under a second (a copy of the whole buffer on
// every write took 15 s for 64 MiB).
func TestTailBuffer(t *testing.T) {
	const max = 1 << 20
	b := newTailBuffer(max)
	chunk := make([]byte, 4096)
	start := time.Now()
	var total int64
	for i := 0; total < 256<<20; i++ {
		for j := range chunk {
			chunk[j] = byte(i + j)
		}
		b.Write(chunk)
		total += int64(len(chunk))
	}
	if d := time.Since(start); d > 2*time.Second {
		t.Fatalf("256 MiB into the tail took %s", d)
	}
	kept, dropped := b.tail()
	if int64(len(kept)) != max || dropped != total-max {
		t.Fatalf("kept %d dropped %d of %d", len(kept), dropped, total)
	}
	// The kept bytes are the last max bytes written.
	last := (256<<20)/4096 - 1
	for j := range chunk {
		if kept[len(kept)-4096+j] != byte(last+j) {
			t.Fatalf("tail byte %d is %d, want %d", j, kept[len(kept)-4096+j], byte(last+j))
		}
	}
	// A single write larger than the cap keeps its own last max bytes.
	big := make([]byte, 3*max)
	for j := range big {
		big[j] = byte(j / 7)
	}
	b.Write(big)
	kept, _ = b.tail()
	if !bytes.Equal(kept, big[2*max:]) {
		t.Fatal("a write larger than the cap did not keep its last bytes")
	}
}

// gpt P2: a write that races the flush at process end (a daemon goroutine
// logging while the daemon stops) must not panic with "send on closed
// channel".
func TestAsyncWriterWriteAfterFlush(t *testing.T) {
	for i := 0; i < 200; i++ {
		var out bytes.Buffer
		w := newAsyncWriter("test", &out, 4)
		stop := make(chan struct{})
		done := make(chan struct{})
		go func() {
			defer close(done)
			for {
				select {
				case <-stop:
					return
				default:
					_, _ = w.Write([]byte("line\n"))
				}
			}
		}()
		time.Sleep(time.Millisecond)
		w.flush()
		_, _ = w.Write([]byte("after the flush\n"))
		close(stop)
		<-done
	}
}

// Red-team finding 7: the daemon is the authority on worktree names; an
// agent can call wtchain through the socket without the Python client.
func TestWorktreeNameRules(t *testing.T) {
	bad := []string{"x.lock", "a..b", "x.orphan-1", "x.reaping.json", "x.reaping-12", "x.rechain", "x.json", "x.",
		".x", "../x", "a/b", "", "x y", "abc\n", "abc\n\n", strings.Repeat("a", 65)}
	good := []string{"k", "ok-1.v2_b", "lock", "x.lockfile", "a.b.c", "json-x", strings.Repeat("a", 64)}
	for _, n := range bad {
		if why := worktreeNameProblem(n); why == "" {
			t.Errorf("%q accepted", n)
		}
		if err := checkRequest([]string{"wtchain", "-project", "p", "-op", "register", "-name", n}, 0); err == nil {
			t.Errorf("checkRequest accepted -name %q", n)
		}
	}
	for _, n := range good {
		if why := worktreeNameProblem(n); why != "" {
			t.Errorf("%q refused: %s", n, why)
		}
		if err := checkRequest([]string{"wtchain", "-project", "p", "-op", "register", "-name", n}, 0); err != nil {
			t.Errorf("checkRequest refused -name %q: %v", n, err)
		}
	}
	// The ref rules agree with git itself on every name of both lists.
	for _, n := range append(append([]string{}, bad...), good...) {
		if worktreeName.MatchString(n) && worktreeNameProblem(n) == "" {
			for _, ref := range []string{"refs/heads/" + n, "refs/worktree/" + n} {
				if out, err := exec.Command("git", "check-ref-format", ref).CombinedOutput(); err != nil {
					t.Errorf("%q accepted but git check-ref-format %s rejects it: %s", n, ref, out)
				}
			}
		}
	}
	// wtchain refuses before it loads anything, for every op that takes -name.
	for _, op := range []string{"info", "ensure", "register", "unregister", "release", "rechain", "switch", "event", "recover"} {
		err := wtchain(&Config{}, "p", op, "", "x.lock", "", false, false, "trash-evicted", "", "")
		if err == nil || !strings.Contains(err.Error(), "invalid worktree name") {
			t.Errorf("wtchain -op %s -name x.lock: %v", op, err)
		}
		// -legacy-name opens unregister only (the owner's ruling of 2026-12-08).
		req := []string{"wtchain", "-project", "p", "-op", op, "-name", "x.lock", "-legacy-name"}
		if err := checkRequest(req, 0); (err == nil) != (op == "unregister") {
			t.Errorf("checkRequest %v: %v", req, err)
		}
		if op != "unregister" {
			if err := wtchain(&Config{}, "p", op, "", "x.lock", "", false, true, "trash-evicted", "", ""); err == nil ||
				!strings.Contains(err.Error(), "-legacy-name is accepted only with -op unregister") {
				t.Errorf("wtchain -op %s -legacy-name: %v", op, err)
			}
		}
	}
	// release drops <uid>/<name>.rechain: never without a name.
	if err := checkRequest([]string{"wtchain", "-project", "p", "-op", "release"}, 0); err == nil ||
		!strings.Contains(err.Error(), "-op release needs -name") {
		t.Errorf("checkRequest release without -name: %v", err)
	}
	if err := wtchain(&Config{}, "p", "release", "", "", "", false, false, "", "", ""); err == nil ||
		!strings.Contains(err.Error(), "-op release needs -name") {
		t.Errorf("wtchain release without -name: %v", err)
	}
	// Even with -legacy-name the pattern holds: no separators, no leading dot.
	for _, n := range []string{"../x", ".x", "a/b", "", "abc\n"} {
		if err := checkRequest([]string{"wtchain", "-project", "p", "-op", "unregister", "-name", n, "-legacy-name"}, 0); err == nil {
			t.Errorf("-legacy-name accepted -name %q", n)
		}
	}
}

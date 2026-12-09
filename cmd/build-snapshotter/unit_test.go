package main

import (
	"bytes"
	"fmt"
	"go/ast"
	"go/parser"
	"go/token"
	"os"
	"os/exec"
	"path/filepath"
	"reflect"
	"runtime/debug"
	"slices"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// TestMain runs the package's tests under a hard memory ceiling: incident
// 2026-12-09, a WIP TestTailBuffer whose baseline loop never advanced its
// counter appended 4 KiB forever and was OOM-killed at 421 GB and 367 GB
// (comm build-snapshott), taking the agents' tmux scope with it. Unless its
// cgroup already has a memory.max, the test binary re-executes itself in a
// transient scope with MemoryMax=BS_TEST_MEMORY_MAX (default 8G) and no swap;
// without systemd-run only a soft runtime limit (GOMEMLIMIT) applies.
func TestMain(m *testing.M) {
	fsReadTestHelper()
	limit := os.Getenv("BS_TEST_MEMORY_MAX")
	if limit == "" {
		limit = "8G"
	}
	capped := os.Getenv("BS_TEST_MEMORY_CAPPED") != ""
	if cg := selfCgroup(); cg != "" {
		if data, err := os.ReadFile(filepath.Join(cg, "memory.max")); err == nil && strings.TrimSpace(string(data)) != "max" {
			capped = true
		}
	}
	if !capped {
		run, err := exec.LookPath("systemd-run")
		if err == nil && exec.Command(run, "--user", "--scope", "--quiet", "-p", "MemoryMax="+limit, "true").Run() == nil {
			exe, _ := os.Executable()
			argv := append([]string{run, "--user", "--scope", "--quiet", "-p", "MemoryMax=" + limit, "-p", "MemorySwapMax=0", exe}, os.Args[1:]...)
			err = unix.Exec(run, argv, append(os.Environ(), "BS_TEST_MEMORY_CAPPED="+limit))
			fmt.Fprintf(os.Stderr, "unit_test TestMain: exec %s under MemoryMax=%s failed: %v\n", run, limit, err)
			os.Exit(2)
		}
		if n, perr := parseBytes(limit); perr == nil && os.Getenv("GOMEMLIMIT") == "" {
			fmt.Fprintf(os.Stderr, "unit_test TestMain: systemd-run --user unavailable; only a soft memory limit of %s applies\n", limit)
			debug.SetMemoryLimit(int64(n))
		}
	}
	os.Exit(m.Run())
}

// parseBytes reads a systemd-style size: digits with an optional K/M/G/T (1024-based).
func parseBytes(s string) (uint64, error) {
	shift := map[byte]uint{'K': 10, 'M': 20, 'G': 30, 'T': 40}
	if n := len(s); n > 0 {
		if sh, ok := shift[s[n-1]]; ok {
			v, err := strconv.ParseUint(s[:n-1], 10, 64)
			return v << sh, err
		}
	}
	return strconv.ParseUint(s, 10, 64)
}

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
		MaxClients: 1, RequestTimeoutSeconds: 1, ReapIntervalSeconds: 1, SweepTimeoutSeconds: 1, RestoreTimeoutSeconds: 1, MaxAttempts: 1, ModulePinRetentionSeconds: 1, Control: "/run/c/control.sock"}
}

func TestValidateNesting(t *testing.T) {
	ok := validConfig()
	if err := ok.validate(); err != nil {
		t.Fatalf("valid config rejected: %v", err)
	}
	bad := map[string]func(*Config){
		"state inside view":           func(c *Config) { c.State = "/p/view/state" },
		"view inside state":           func(c *Config) { c.View = "/p/state/v" },
		"root inside state":           func(c *Config) { c.Root = "/p/state/b" },
		"socket inside root":          func(c *Config) { c.Socket = "/p/backend/s.sock" },
		"socket inside view":          func(c *Config) { c.Socket = "/p/view/s.sock" },
		"socket inside state":         func(c *Config) { c.Socket = "/p/state/s.sock" },
		"log inside root":             func(c *Config) { c.LogFile = "/p/backend/a.log" },
		"log inside view":             func(c *Config) { c.LogFile = "/p/view/a.log" },
		"log inside state":            func(c *Config) { c.LogFile = "/p/state/a.log" },
		"publication wait < 1":        func(c *Config) { c.PublicationWaitSeconds = 0 },
		"readonly plugin timeout < 0": func(c *Config) { c.ReadonlyPluginTimeoutSeconds = -1 },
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

// slice-linebuf: the pending line an asyncWriter keeps is bounded. A command
// that prints 1 GiB without a newline must not make the writer hold more than
// the bound plus one chunk: past the bound it flushes what it has as one line
// ending in the truncation marker and keeps going, so no byte is silently
// dropped; a stream with newlines is unchanged.
func TestAsyncWriterLineBound(t *testing.T) {
	const bound = 1 << 20 // 1 MiB, the default (line_max_bytes)
	const chunk = 64 << 10
	// sampler watches the writer's own memory while it is fed: partial's
	// capacity, read under the writer's lock, is what it holds.
	var out bytes.Buffer
	w := newAsyncWriter("test", &out, 1<<20)
	w.setLineMax(bound)
	// The queue depth 1<<20 given to newAsyncWriter keeps every write:
	// nothing is dropped, so every cut line reaches the output directly.
	// (Never replace w.queue here: the writer goroutine ranges the channel
	// it was started with, so flush would close a channel nobody reads and
	// wait on done forever.)
	stop := make(chan struct{})
	sampled := make(chan int, 1)
	var sampleWG sync.WaitGroup
	sampleWG.Add(1)
	go func() {
		defer sampleWG.Done()
		for {
			select {
			case <-stop:
				return
			default:
			}
			w.mu.Lock()
		n := cap(w.partial)
		w.mu.Unlock()
			select {
			case sampled <- n:
			default:
			}
			time.Sleep(time.Millisecond)
		}
	}()
	total := int64(64 << 20) // 64 MiB without a newline (fast; the bound is what matters)
	piece := make([]byte, chunk)
	for i := range piece {
		piece[i] = 'a' + byte(i%26) // no '\n': the stream is one endless line
	}
	for off := int64(0); off < total; off += chunk {
		if _, err := w.Write(piece); err != nil {
			t.Fatal(err)
		}
	}
	close(stop)
	sampleWG.Wait()
	w.mu.Lock()
	held := cap(w.partial)
	cut := 0
	var firstCut []byte
	for _, line := range w.decisive {
		if cutLine(line) {
			cut++
			if firstCut == nil {
				firstCut = line
			}
		}
	}
	w.mu.Unlock()
	w.flush()
	close(sampled)
	peak := held
	for n := range sampled {
		if n > peak {
			peak = n
		}
	}
	if peak > bound+chunk {
		t.Fatalf("writer held %d bytes of pending line, bound is %d plus one chunk %d", peak, bound, chunk)
	}
	if held > bound+chunk {
		t.Fatalf("after %d bytes without newline the writer holds %d bytes, bound is %d plus one chunk %d", total, held, bound, chunk)
	}
	// The bound held: the writer never held more than the bound plus one chunk.
	// The markers reached the flushed output (the cut lines are decisive, so
	// flush re-writes them even when queue slots were dropped), and the first
	// cut line is one bound of payload ending in the marker.
	marker := lineTruncationMarker(bound)
	got := out.Bytes()
	if bytes.Count(got, marker) < 1 {
		t.Fatalf("no truncation marker in the flushed output (cut=%d dropped=%d)", cut, w.dropped.Load())
	}
	if cut >= 1 {
		if !bytes.HasSuffix(firstCut, marker) {
			t.Fatalf("first flushed line does not end in the truncation marker %q", marker)
		}
		if !bytes.Equal(firstCut[:bound], bytes.Repeat(piece, bound/chunk)) {
			t.Fatal("first flushed line's payload is not the stream's first bound bytes")
		}
	}
}

// slice-linebuf: a stream that has newlines is unchanged by the bound: every
// line arrives whole and in order, and a final partial line is left pending
// (not flushed) until the next write or the process's end.
func TestAsyncWriterLineBoundNormalStream(t *testing.T) {
	var out bytes.Buffer
	w := newAsyncWriter("test", &out, 1<<20)
	w.setLineMax(1 << 20)
	lines := []string{"first\n", "second\n", "third\n"}
	for _, l := range lines {
		if _, err := w.Write([]byte(l)); err != nil {
			t.Fatal(err)
		}
	}
	w.Write([]byte("tail without newline"))
	w.flush()
	if got := out.String(); got != "first\nsecond\nthird\ntail without newline" {
		t.Fatalf("output %q, want the lines unchanged and the tail unflushed-but-queued", got)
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

// TestLossJournalRotatesAndOrders: the store-loss journal keeps the newest
// lossJournalKeep records, in time order; a record older than the last one
// takes its time and keeps its own as observed_time.
func TestLossJournalRotatesAndOrders(t *testing.T) {
	cfg := &Config{State: t.TempDir()}
	base := time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC)
	for i := 0; i < lossJournalKeep+5; i++ {
		rec := lossRecord{Time: base.Add(time.Duration(i) * time.Second).Format(time.RFC3339), Cause: lossMismatch, RecordedID: strconv.Itoa(i)}
		if err := appendLoss(cfg, rec); err != nil {
			t.Fatal(err)
		}
	}
	losses, err := readLosses(cfg)
	if err != nil {
		t.Fatal(err)
	}
	if len(losses) != lossJournalKeep || losses[0].RecordedID != "5" || losses[len(losses)-1].RecordedID != strconv.Itoa(lossJournalKeep+4) {
		t.Fatalf("rotation: %d records, first %q last %q", len(losses), losses[0].RecordedID, losses[len(losses)-1].RecordedID)
	}
	last := losses[len(losses)-1].Time
	if err := appendLoss(cfg, lossRecord{Time: base.Add(-time.Hour).Format(time.RFC3339), Cause: lossMismatch, RecordedID: "late"}); err != nil {
		t.Fatal(err)
	}
	losses, _ = readLosses(cfg)
	got := losses[len(losses)-1]
	if got.RecordedID != "late" || got.Time != last || got.ObservedTime != base.Add(-time.Hour).Format(time.RFC3339) {
		t.Fatalf("out-of-order record: %+v (last %s)", got, last)
	}
}

// A hung filesystem call: callers are refused after the bound naming the
// operation, and callers arriving while it hangs share the one in-flight call
// (no goroutine per request) and are refused at once.
func TestBoundedFSHung(t *testing.T) {
	release := make(chan struct{})
	var calls atomic.Int32
	hung := func() (int, error) { calls.Add(1); <-release; return 1, nil }
	start := time.Now()
	if _, err := boundedFS("stat /hung", 200*time.Millisecond, hung); err == nil || !strings.Contains(err.Error(), "filesystem unresponsive: stat /hung") {
		t.Fatalf("first call: %v", err)
	}
	if took := time.Since(start); took < 150*time.Millisecond || took > 2*time.Second {
		t.Fatalf("first call took %s", took)
	}
	start = time.Now()
	for i := 0; i < 50; i++ {
		if _, err := boundedFS("stat /hung", 200*time.Millisecond, hung); err == nil {
			t.Fatal("a call while hung succeeded")
		}
	}
	if took := time.Since(start); took > 100*time.Millisecond {
		t.Fatalf("callers while hung waited %s", took)
	}
	if n := calls.Load(); n != 1 {
		t.Fatalf("%d in-flight calls for one hung operation", n)
	}
	close(release)
	for deadline := time.Now().Add(2 * time.Second); ; {
		if v, err := boundedFS("stat /hung", time.Second, func() (int, error) { return 2, nil }); err == nil && v == 2 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("the operation stayed refused after the hung call returned")
		}
		time.Sleep(10 * time.Millisecond)
	}
}

// TestCheckState: a release accepts state without a format record (format
// 1) and of its own format, refuses a newer format and a corrupt record and a
// missing state directory; the daemon's migrateState records its format and
// refuses newer state without overwriting it.
func TestCheckState(t *testing.T) {
	cfg := &Config{State: filepath.Join(t.TempDir(), "absent")}
	if _, err := checkState(cfg); err == nil || !strings.Contains(err.Error(), "no state found") {
		t.Fatalf("missing state directory accepted: %v", err)
	}
	cfg.State = t.TempDir()
	if v, err := checkState(cfg); err != nil || v != 1 {
		t.Fatalf("no record: %d %v", v, err)
	}
	if err := migrateState(cfg); err != nil {
		t.Fatal(err)
	}
	if v, err := checkState(cfg); err != nil || v != stateFormatVersion {
		t.Fatalf("recorded: %d %v", v, err)
	}
	newer := []byte(strconv.Itoa(stateFormatVersion+1) + "\n")
	if err := os.WriteFile(formatVersionPath(cfg), newer, 0600); err != nil {
		t.Fatal(err)
	}
	if _, err := checkState(cfg); err == nil || !strings.Contains(err.Error(), "state format "+strconv.Itoa(stateFormatVersion+1)+" is not supported") {
		t.Fatalf("newer format accepted: %v", err)
	}
	if err := migrateState(cfg); err == nil {
		t.Fatal("migrateState accepted newer state")
	}
	if got, _ := os.ReadFile(formatVersionPath(cfg)); string(got) != string(newer) {
		t.Fatalf("record changed: %q", got)
	}
	if err := os.WriteFile(formatVersionPath(cfg), []byte("x\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if _, err := checkState(cfg); err == nil {
		t.Fatal("corrupt record accepted")
	}
}

// TestAdmissionCaps: one uid holds at most max_clients_per_uid general slots,
// other uids still get the rest, read-only commands have their own pool, and a
// released slot is taken again.
func TestAdmissionCaps(t *testing.T) {
	a := newAdmission(&Config{MaxClients: 8, MaxClientsPerUID: 6, ReadOnlyClients: 2})
	var held []func()
	for i := 0; i < 300; i++ {
		if release, why := a.admit(1000, false); why == "" {
			held = append(held, release)
		} else if !strings.Contains(why, "per uid") {
			t.Fatalf("request %d of uid 1000 refused for another reason: %s", i, why)
		}
	}
	if len(held) != 6 {
		t.Fatalf("uid 1000 holds %d general slots, want 6", len(held))
	}
	for i := 0; i < 2; i++ {
		release, why := a.admit(uint32(2000+i), false)
		if why != "" {
			t.Fatalf("uid %d refused while uid 1000 is at its cap: %s", 2000+i, why)
		}
		held = append(held, release)
	}
	if _, why := a.admit(3000, false); !strings.Contains(why, "max_clients") {
		t.Fatalf("a 9th general request was not refused for max_clients: %q", why)
	}
	for i := 0; i < 2; i++ {
		if _, why := a.admit(1000, true); why != "" {
			t.Fatalf("read-only request %d refused with every general slot taken: %s", i, why)
		}
	}
	held[0]()
	held[0]() // idempotent
	if _, why := a.admit(1000, false); why != "" {
		t.Fatalf("the released slot was not taken again: %s", why)
	}
	if _, why := a.admit(1000, false); !strings.Contains(why, "per uid") {
		t.Fatalf("uid 1000 exceeded its cap after a release: %q", why)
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
		err := wtchain(&Config{}, "p", op, "", "x.lock", "", false, false, "trash-evicted", "", "", "", "", "", "")
		if err == nil || !strings.Contains(err.Error(), "invalid worktree name") {
			t.Errorf("wtchain -op %s -name x.lock: %v", op, err)
		}
		// -legacy-name opens unregister only (the owner's ruling of 2026-12-08).
		req := []string{"wtchain", "-project", "p", "-op", op, "-name", "x.lock", "-legacy-name"}
		if err := checkRequest(req, 0); (err == nil) != (op == "unregister") {
			t.Errorf("checkRequest %v: %v", req, err)
		}
		if op != "unregister" {
			if err := wtchain(&Config{}, "p", op, "", "x.lock", "", false, true, "trash-evicted", "", "", "", "", "", ""); err == nil ||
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
	if err := wtchain(&Config{}, "p", "release", "", "", "", false, false, "", "", "", "", "", "", ""); err == nil ||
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

// The service and its reaper units grant no capability (decision 2026-12-08:
// the daemon stays unprivileged; the reaper runs as each client user from a
// root-owned system timer, deploy/provision.sh).
func TestUnitsGrantNoCapabilities(t *testing.T) {
	// The units live in deploy/ at the repository root, two levels up from this package.
	for _, unit := range []string{"../../deploy/overlayfs-pipeline.service", "../../deploy/overlayfs-pipeline-reap@.service", "../../deploy/overlayfs-pipeline-reap@.timer"} {
		data, err := os.ReadFile(unit)
		if err != nil {
			t.Fatal(err)
		}
		for _, line := range strings.Split(string(data), "\n") {
			key, _, _ := strings.Cut(strings.TrimSpace(line), "=")
			switch strings.TrimSpace(key) {
			case "AmbientCapabilities", "CapabilityBoundingSet", "SecureBits":
				t.Errorf("%s: %q grants or changes capabilities", unit, line)
			}
			if strings.HasPrefix(strings.TrimSpace(line), "User=") && strings.Contains(line, "root") {
				t.Errorf("%s: %q runs as root", unit, line)
			}
		}
	}
}

// R5: a /proc with hidepid hides other users' namespaces; the mount scan is
// then incomplete and gc removes nothing.
func TestHidepidIn(t *testing.T) {
	line := func(opts string) string {
		return "26 31 0:24 / /proc rw,nosuid,nodev,noexec,relatime shared:5 - proc proc " + opts + "\n"
	}
	for opts, want := range map[string]bool{
		"rw": false, "rw,hidepid=0": false, "rw,hidepid=off": false,
		"rw,hidepid=2": true, "rw,hidepid=invisible": true, "rw,gid=10,hidepid=noaccess": true,
	} {
		if got := hidepidIn(line(opts)); got != want {
			t.Errorf("hidepidIn(%q) = %v, want %v", opts, got, want)
		}
	}
	other := "40 26 0:50 / /run/x/proc rw - proc proc rw,hidepid=2\n"
	if hidepidIn(other + line("rw")) {
		t.Error("a proc mounted elsewhere than /proc decided it")
	}
}

func TestGitFsyncCovers(t *testing.T) {
	for value, want := range map[string]bool{
		gitFsync: true, "committed": true, "all": true, "reference,added": true,
		"": false, "reference": false, "loose-object,pack": false, "objects,derived-metadata": false,
	} {
		if got := gitFsyncCovers(value); got != want {
			t.Errorf("gitFsyncCovers(%q) = %t, want %t", value, got, want)
		}
	}
}

// configStructs are the structs of configuration keys a reader sets: the
// daemon's JSON config (config.go) and the project file (project.go). A
// settings struct added to either must be listed here: engineConfigKeys fails
// on a struct it cannot find, and TestSettingsAreDocumented could not tell a
// struct left out of the map at all.
var configStructs = map[string]string{
	"Config":      "config.go",
	"projectFile": "project.go", "landingSpec": "project.go", "limitsSpec": "project.go", "worktreeSpec": "project.go", "cacheVolume": "project.go",
}

// configPrefix is how a struct's keys are written in SKILL.md: the project
// file's sections are dotted paths ("landing.limits.quota").
var configPrefix = map[string]string{
	"landingSpec": "landing.", "limitsSpec": "landing.limits.", "worktreeSpec": "worktree.", "cacheVolume": "landing.caches.",
}

// customKeys: keys a struct reads in its own UnmarshalYAML, not through tags.
var customKeys = map[string][]string{"cacheVolume": {"path", "soft_bytes"}}

// settingsSection names the SKILL.md section that documents the settings of
// each source.
var settingsSection = map[string]string{
	"config.go": "Daemon config keys", "project.go": "Project file keys", "worktree.py": "Caller environment keys",
}

// callerEnvKeys: the environment keys worktree.py reads (its Client and
// Service classes take the caller's environment), and where their defaults
// are decided.
var callerEnvKeys = []string{"WTP_PROJECT", "WTP_REPO", "WTP_PRIVATE_REPO", "WTP_REF", "WTP_LAYERS", "WTP_ROOT", "WTP_NAME",
	"WTP_QUOTA", "WTP_MIN_FREE", "WTP_LOCK_TIMEOUT", "WTP_IDLE_REAP_HOURS", "WTP_DURABLE_REFS", "WTP_REAP_INTERVAL",
	"WTP_TRASH_HOURS", "WTP_TRASH_MAX_BYTES", "WTP_DISCARD_HOURS", "WTP_LAST_SWEEP", "WTP_STORE_LOSSES_FILE",
	"WTP_WORKTREES_LOST_FILE", "WTP_PROJECT_STATE", "WTP_PEER_UID", "WTP_PEER_PID", "WTP_SHADOW_MAX_BYTES",
	"WTP_SHADOW_WORKTREE_MAX_BYTES", "WTP_TEST_FREE_BYTES"}

// engineConfigKeys reads the configuration keys the engine declares: the
// json tags of configStructs in config.go, their yaml tags in project.go,
// and callerEnvKeys. Each key maps to its struct and file, so its section
// can be decided.
func engineConfigKeys(root string) (map[string][2]string, error) {
	fset := token.NewFileSet()
	keys := map[string][2]string{}
	seen := map[string]bool{}
	var untagged []string
	for _, file := range []string{"config.go", "project.go"} {
		parsed, err := parser.ParseFile(fset, filepath.Join(root, file), nil, 0)
		if err != nil {
			return nil, err
		}
		tag := "json"
		if file == "project.go" {
			tag = "yaml"
		}
		ast.Inspect(parsed, func(n ast.Node) bool {
			ts, ok := n.(*ast.TypeSpec)
			if !ok || configStructs[ts.Name.Name] == "" {
				return true
			}
			st, ok := ts.Type.(*ast.StructType)
			if !ok {
				return true
			}
			seen[ts.Name.Name] = true
			for _, name := range customKeys[ts.Name.Name] {
				keys[configPrefix[ts.Name.Name]+name] = [2]string{ts.Name.Name, file}
			}
			for _, field := range st.Fields.List {
				// The tag through reflect.StructTag, whatever its layout: the
				// old split on spaces kept the backtick before a field's only
				// tag, so no key of a single-tag field was ever seen.
				if len(field.Names) == 1 && !field.Names[0].IsExported() {
					continue // internal state, not a key
				}
				if customKeys[ts.Name.Name] != nil {
					continue
				}
				if field.Tag == nil {
					untagged = append(untagged, fmt.Sprintf("%s.%v", ts.Name.Name, field.Names))
					continue
				}
				raw, err := strconv.Unquote(field.Tag.Value)
				if err != nil {
					untagged = append(untagged, fmt.Sprintf("%s.%v: %v", ts.Name.Name, field.Names, err))
					continue
				}
				value, ok := reflect.StructTag(raw).Lookup(tag)
				name := strings.SplitN(value, ",", 2)[0]
				if !ok || name == "" {
					untagged = append(untagged, fmt.Sprintf("%s.%v (no %s key)", ts.Name.Name, field.Names, tag))
					continue
				}
				if name != "-" {
					keys[configPrefix[ts.Name.Name]+name] = [2]string{ts.Name.Name, file}
				}
			}
			return true
		})
	}
	if len(untagged) != 0 {
		return nil, fmt.Errorf("configuration fields without a readable %s key: %s", "json/yaml", strings.Join(untagged, ", "))
	}
	var missing []string
	for name, file := range configStructs {
		if !seen[name] {
			missing = append(missing, name+" in "+file)
		}
	}
	if len(missing) != 0 {
		return nil, fmt.Errorf("configStructs lists structs the sources do not declare: %s", strings.Join(missing, ", "))
	}
	for _, key := range callerEnvKeys {
		keys[key] = [2]string{"worktree.py", "worktree.py"}
	}
	return keys, nil
}

// documentedSettings reads the settings tables of SKILL.md: a row is
// | `key` | default | effect...; the key is a whole key, not a command with
// arguments. The key maps to its default (the second cell, up to a code span
// that opens in it: after that comes the effect's own text) and to the
// section its table sits in.
func documentedSettings(doc string) (defaults, sections map[string]string) {
	defaults, sections = map[string]string{}, map[string]string{}
	section := ""
	tick := "\x00"
	doc = strings.ReplaceAll(strings.ReplaceAll(doc, "\r", ""), "`", tick)
	for _, line := range strings.Split(doc, "\n") {
		if strings.HasPrefix(line, "##") {
			section = strings.TrimSpace(strings.TrimLeft(line, "#"))
		}
		key, ok := strings.CutPrefix(line, "| "+tick)
		if !ok {
			continue
		}
		key, rest, _ := strings.Cut(key, tick)
		cell, ok := strings.CutPrefix(rest, " |")
		if !ok || strings.Contains(key, " ") {
			continue
		}
		cell = strings.TrimSpace(cell)
		def := strings.TrimSpace(strings.SplitN(cell, tick, 2)[0])
		if rest, ok := strings.CutPrefix(cell, tick); ok {
			def = strings.SplitN(rest, tick, 2)[0] // a default that is itself a code span (`""`, `null`)
		}
		defaults[key], sections[key] = def, section
	}
	return defaults, sections
}

// TestSettingsAreDocumented: every configuration key the engine reads is
// documented in skills/overlayfs-pipeline/SKILL.md, with a default, in the
// settings section of its source: "Daemon config keys" for config.go,
// "Project file keys" for project.go, "Caller environment keys" for
// worktree.py. A key added to the code without its entry fails here.
func TestSettingsAreDocumented(t *testing.T) {
	root, err := os.Getwd()
	if err != nil {
		t.Fatal(err)
	}
	keys, err := engineConfigKeys(root)
	if err != nil {
		t.Fatal(err)
	}
	doc, err := os.ReadFile(filepath.Join(root, "..", "..", "skills", "overlayfs-pipeline", "SKILL.md"))
	if err != nil {
		t.Fatal(err)
	}
	defaults, sections := documentedSettings(string(doc))
	if len(sections) == 0 {
		t.Fatal("SKILL.md has no settings tables")
	}
	var problems []string
	for key, where := range keys {
		want := settingsSection[where[1]]
		switch got, ok := sections[key]; {
		case !ok:
			problems = append(problems, fmt.Sprintf("%s (%s) is not documented", key, where[0]))
		case got != want:
			problems = append(problems, fmt.Sprintf("%s is documented under %q, not %q (%s)", key, got, want, where[1]))
		case defaults[key] == "":
			problems = append(problems, fmt.Sprintf("%s (%s) is documented without a default", key, where[0]))
		}
	}
	// The counts SKILL.md states are the counts the code declares.
	count := map[string]int{}
	for _, where := range keys {
		count[where[1]]++
	}
	stated := fmt.Sprintf("%d in the daemon's config, %d in the project file, %d in a client's environment",
		count["config.go"], count["project.go"], count["worktree.py"])
	if !strings.Contains(string(doc), stated) {
		problems = append(problems, fmt.Sprintf("SKILL.md does not state the key counts %q", stated))
	}
	slices.Sort(problems)
	for _, p := range problems {
		t.Error(p)
	}
}

// flagValue reads name/value pairs: a flag's value is never read as a flag
// name, booleans take no value, and parsing stops at the first non-flag.
func TestFlagValuePairs(t *testing.T) {
	cases := []struct {
		args       []string
		name, want string
	}{
		{[]string{"-op", "event", "-event", "X"}, "event", "X"},
		{[]string{"-op", "event", "-event", "X"}, "op", "event"},
		{[]string{"-legacy-name", "-project", "p", "-op", "ensure"}, "op", "ensure"},
		{[]string{"-tar-out", "-project", "p", "--", "-project", "q"}, "project", "p"},
		{[]string{"-project", "p", "positional", "-op", "x"}, "op", ""},
		{[]string{"--project=p"}, "project", "p"},
		{[]string{"-full-argv", "abcdef012345"}, "full-argv", ""},
	}
	for _, c := range cases {
		if got := flagValue(c.args, c.name); got != c.want {
			t.Errorf("flagValue(%q, %q) = %q, want %q", c.args, c.name, got, c.want)
		}
	}
}

// restore_timeout_seconds absent or 0 (a config older than the key) means
// 1800 and is accepted; a negative value is rejected.
func TestRestoreTimeoutDefault(t *testing.T) {
	c := validConfig()
	c.RestoreTimeoutSeconds = 0
	if err := c.validate(); err != nil {
		t.Fatalf("restore_timeout_seconds 0 rejected: %v", err)
	}
	if got := c.restoreTimeout(); got != 1800*time.Second {
		t.Errorf("restoreTimeout() with 0 = %v, want 30m", got)
	}
	c.RestoreTimeoutSeconds = -1
	if err := c.validate(); err == nil || !strings.Contains(err.Error(), "restore_timeout_seconds") {
		t.Errorf("restore_timeout_seconds -1: got %v, want a refusal naming the key", err)
	}
}

// slice-linebuf: the writer's output is the stream itself, in order, with the
// truncation marker inserted where a line reached the bound and went on; a
// line of exactly the bound is not cut, and no byte is dropped or repeated,
// whatever the write sizes.
func TestAsyncWriterLineBoundOutputOrder(t *testing.T) {
	const bound = 8
	in := "aaaaaaaabbbbbbbbcccc\nbb\n12345678\n\nxyz"
	m := string(lineTruncationMarker(bound))
	want := "aaaaaaaa" + m + "bbbbbbbb" + m + "cccc\nbb\n12345678\n\nxyz"
	for _, size := range []int{1, 2, 3, 5, 8, 9, len(in)} {
		var out bytes.Buffer
		w := newAsyncWriter("test", &out, 1<<10)
		w.setLineMax(bound)
		for off := 0; off < len(in); off += size {
			if _, err := w.Write([]byte(in[off:min(off+size, len(in))])); err != nil {
				t.Fatal(err)
			}
		}
		w.mu.Lock()
		cut := 0
		for _, line := range w.decisive {
			if cutLine(line) {
				cut++
			}
		}
		w.mu.Unlock()
		w.flush()
		if out.String() != want {
			t.Fatalf("write size %d: output %q, want %q", size, out.String(), want)
		}
		if cut != 2 {
			t.Fatalf("write size %d: %d cut lines kept as decisive, want 2", size, cut)
		}
	}
}

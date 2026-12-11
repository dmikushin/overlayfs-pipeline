package main

import (
	"bytes"
	"encoding/json"
	"fmt"
	"log/slog"
	"net"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// TestUnreadOversizedReply: a reply larger than the socket send buffer
// (212992 bytes by default) must not hold the handler when the client sends
// its request and never reads: the reply's write deadline
// (request_timeout_seconds) ends the write. Refusals no longer quote client
// text unclipped (TestSweepRootRefusalBounded), so the oversized reply here
// is the start gate's refusal with a 400 KB reason set by the test: it goes
// through handle's one reply path, the one the deadline guards, and does not
// depend on any message echoing the request.
func TestUnreadOversizedReply(t *testing.T) {
	pair, err := unix.Socketpair(unix.AF_UNIX, unix.SOCK_STREAM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		t.Fatal(err)
	}
	client := pair[1]
	defer unix.Close(client)
	f := os.NewFile(uintptr(pair[0]), "daemon-end")
	c, err := net.FileConn(f)
	f.Close()
	if err != nil {
		t.Fatal(err)
	}
	conn := c.(*net.UnixConn)
	null, err := os.Open(os.DevNull)
	if err != nil {
		t.Fatal(err)
	}
	defer null.Close()
	// The refusal is logged with its 400 KB reason; not into the test's output.
	savedLogger := logger
	logger = slog.New(slog.DiscardHandler)
	defer func() { logger = savedLogger }()
	startGate.Lock()
	saved := startGate.reason
	startGate.reason = strings.Repeat("x", 400000)
	startGate.Unlock()
	defer func() {
		startGate.Lock()
		startGate.reason = saved
		startGate.Unlock()
	}()
	line, err := json.Marshal(controlRequest{Argv: []string{"ps"}})
	if err != nil {
		t.Fatal(err)
	}
	fd := int(null.Fd())
	cfg := &Config{RequestTimeoutSeconds: 1}
	done := make(chan struct{})
	start := time.Now()
	go func() {
		defer close(done)
		handle(t.Context(), cfg, "", conn, &unix.Ucred{Pid: int32(os.Getpid()), Uid: uint32(os.Getuid())}, newAdmission(cfg), func() {})
	}()
	if err := unix.Sendmsg(client, append(line, '\n'), unix.UnixRights(fd, fd, fd), nil, 0); err != nil {
		t.Fatal(err)
	}
	select {
	case <-done:
	case <-time.After(10 * time.Second):
		t.Fatalf("handler still writing its reply to a client that never reads, %s after the request (request_timeout_seconds=1)", time.Since(start).Round(time.Millisecond))
	}
	// The reply did not fit: what reached the client is a cut prefix, so the
	// deadline (not a completed write) ended the handler.
	queued, err := unix.IoctlGetInt(client, unix.SIOCINQ)
	if err != nil {
		t.Fatal(err)
	}
	if queued < 100000 || queued >= 300000 {
		t.Fatalf("%d bytes of the reply reached the client: the refusal is not the ~400 KB reply cut at the send buffer, so the scenario shows nothing", queued)
	}
	t.Logf("handler returned after %s; %d bytes of the reply reached the client", time.Since(start).Round(time.Millisecond), queued)
}

// TestSweepRootRefusalBounded: a sweep root that fails snapshotName is
// quoted through clipClient, so a 60 KB root (360 KB once JSON escapes each
// '<') earns a refusal of bounded size that still shows the root's start
// and its length.
func TestSweepRootRefusalBounded(t *testing.T) {
	root := "ckpt-meant-this<" + strings.Repeat("<", 60000)
	err := checkRequest([]string{"sweep", root}, 0)
	if err == nil {
		t.Fatal("sweep with an invalid root was accepted")
	}
	msg := err.Error()
	data, _ := json.Marshal(controlReply{Exit: exitUsage, Error: msg})
	if len(data) > 1024 {
		t.Fatalf("refusal is %d bytes as JSON (want at most 1024): %.200s", len(data), data)
	}
	shown := cutUTF8(root, clientClip)
	want := fmt.Sprintf("root %q must match", shown+fmt.Sprintf("...(%d more bytes)", len(root)-len(shown)))
	if !strings.Contains(msg, want) || !strings.Contains(msg, "ckpt-meant-this") {
		t.Fatalf("refusal %q does not show the root's first %d bytes and the rest's length (want %q)", msg, clientClip, want)
	}
	t.Logf("refusal %d bytes as JSON: %s", len(data), data)
}

// TestProjectFileRefusalBounded: every value parseProjectFile quotes comes
// from the client's project file (up sends it on descriptor 3, up to
// maxRequest bytes), so each is quoted through clipClient: a 60 KB value,
// escape-heavy or not, earns a refusal under 1 KiB that still shows the
// value's start and its length.
func TestProjectFileRefusalBounded(t *testing.T) {
	cfg := &Config{Root: "/srv/p/root", State: "/srv/p/state", View: "/srv/p/view", Projects: "/srv/p/projects", ProjectPaths: []string{"/srv"}}
	long := func(start string) string { return start + strings.Repeat("<", 60000) }
	ctl := "marker-" + strings.Repeat("\x01", 60000)
	for _, c := range []struct{ name, yml, value, want string }{
		{"project", "project: %q\npath: /srv/x\n", long("marker-"), "project %q must match"},
		{"project_ctl", "project: %q\npath: /srv/x\n", ctl, "project %q must match"},
		{"project_reserved", "project: %q\npath: /srv/x\n", "build-marker-" + strings.Repeat("a", 60000), "project %q starts with build-"},
		{"restart", "project: p\npath: /srv/x\nrestart: %q\n", long("marker-"), "restart must be no or unless-stopped, got %q"},
		{"build_dirs", "project: p\npath: /srv/x\nfolder:\n  build_dirs: [%q]\n", long("marker:"), "folder.build_dirs entry %q must be"},
		{"max_upper_bytes", "project: p\npath: /srv/x\nfolder:\n  max_upper_bytes: %q\n", long("marker-"), "size %q must be"},
		{"path_relative", "project: p\npath: %q\n", long("marker-"), "path %q must be an absolute canonical path"},
		{"path_prefix", "project: p\npath: %q\n", long("/elsewhere/marker-"), "path %q is not under an allowed prefix"},
		{"path_overlap", "project: p\npath: %q\n", long("/srv/p/state/marker-"), "path %q overlaps the pipeline's directory /srv/p/state"},
	} {
		yml := "version: 1\n" + fmt.Sprintf(c.yml, c.value)
		_, err := parseProjectFile(cfg, []byte(yml))
		if err == nil {
			t.Errorf("%s: a project file with a 60 KB bad value was accepted", c.name)
			continue
		}
		msg := err.Error()
		data, _ := json.Marshal(controlReply{Exit: exitUsage, Error: msg})
		if len(data) > 1024 {
			t.Errorf("%s: refusal is %d bytes as JSON (want at most 1024): %.200s", c.name, len(data), data)
		}
		want := fmt.Sprintf(c.want, clipClient(c.value))
		if !strings.Contains(msg, want) || !strings.Contains(msg, "marker") || !strings.Contains(msg, "more bytes)") {
			t.Errorf("%s: refusal %.300q does not quote the value's start and the rest's length (want %.300q)", c.name, msg, want)
		}
	}
}

// clientBytes: the bytes a client receives for a refusal MSG, both ways it
// can: as the daemon's JSON reply, and as a request process's log line on
// the client's stderr (the id line, then the logger's text record with the
// attributes ops.go and main.go give it; pid at its widest).
func clientBytes(op, msg string) (reply, stderr int) {
	data, _ := json.Marshal(controlReply{Exit: exitUsage, Error: msg, Request: "0123456789ab"})
	var buf bytes.Buffer
	fmt.Fprintf(&buf, "build-snapshotter: request %s (explain: build-snapshotter explain %s)\n", "0123456789ab", "0123456789ab")
	slog.New(slog.NewTextHandler(&buf, nil)).With("component", componentName, "op", op, "request", "0123456789ab", "invocation", "0123456789ab", "pid", 4194304).Error(msg, "exit", exitUsage)
	return len(data), buf.Len()
}

func assertUnder1KiB(t *testing.T, what, op, msg string) {
	t.Helper()
	reply, stderr := clientBytes(op, msg)
	t.Logf("%s: reply %d bytes, stderr %d bytes", what, reply, stderr)
	if reply > 1024 || stderr > 1024 {
		t.Errorf("%s: the client receives %d bytes as a reply, %d on stderr (want at most 1024): %.200q", what, reply, stderr, msg)
	}
}

// TestProjectNameCapped (1): the 64/65 boundary of a project name, in the
// project file and in a request: 64 accepted, 65 refused with the limit
// stated. The request schema states it through its pattern and quotes no
// value; the project file quotes the name clipped and states it in words.
func TestProjectNameCapped(t *testing.T) {
	ok, over := strings.Repeat("a", maxProjectName), strings.Repeat("a", maxProjectName+1)
	for _, argv := range [][]string{{"down", "-project"}, {"config", "-project"}, {"project", "-project"}, {"logs", "-project"}, {"folder", "-op", "create", "-project"}} {
		if err := checkRequest(append(slices.Clone(argv), ok), 0); err != nil {
			t.Errorf("%v with a 64-character name refused: %v", argv, err)
		}
		err := checkRequest(append(slices.Clone(argv), over), 0)
		if err == nil || !strings.Contains(err.Error(), "-project needs a value matching ^[a-z0-9][a-z0-9-]{0,63}$") {
			t.Errorf("%v with a 65-character name: %v", argv, err)
			continue
		}
		assertUnder1KiB(t, fmt.Sprintf("request %s 65", argv[0]), argv[0], err.Error())
	}
	cfg := &Config{Root: "/srv/p/root", State: "/srv/p/state", Projects: "/srv/p/projects", ProjectPaths: []string{"/srv"}}
	if _, err := parseProjectFile(cfg, []byte("version: 1\nproject: "+ok+"\npath: /srv/x\n")); err != nil {
		t.Errorf("project file with a 64-character name refused: %v", err)
	}
	_, err := parseProjectFile(cfg, []byte("version: 1\nproject: "+over+"\npath: /srv/x\n"))
	if err == nil || !strings.Contains(err.Error(), fmt.Sprintf("project %q must match", clipClient(over))) || !strings.Contains(err.Error(), "at most 64 characters") {
		t.Fatalf("project file with a 65-character name: %v", err)
	}
	assertUnder1KiB(t, "project file 65", "up", err.Error())
	if _, err := loadProject(&Config{Projects: t.TempDir()}, over); err == nil || !strings.Contains(err.Error(), "at most 64 characters") {
		t.Errorf("loadProject of a 65-character name: %v", err)
	}
}

// listed counts the problems of a joined list (each carries MARK once).
func listed(msg, mark string) int { return strings.Count(msg, mark) }

// TestProblemListStops (2): both stop conditions of joinProblems. Ten short
// problems fit: ten are listed. Escape-heavy problems do not: the byte bound
// stops the list before ten. Either way the refusal the client receives is
// under 1 KiB.
func TestProblemListStops(t *testing.T) {
	var short []string
	for i := range 25 {
		short = append(short, fmt.Sprintf("problem #%d", i))
	}
	msg := "project file: " + joinProblems(short)
	if n := listed(msg, "problem #"); n != maxProblems {
		t.Errorf("short problems: %d listed, want %d (the count bound)", n, maxProblems)
	}
	assertUnder1KiB(t, "short problems", "up", msg)
	var heavy []string
	for i := range 25 {
		heavy = append(heavy, fmt.Sprintf("problem #%d %q", i, clipClient(strings.Repeat("<", 100))))
	}
	msg = "project file: " + joinProblems(heavy)
	if n := listed(msg, "problem #"); n < 1 || n >= maxProblems {
		t.Errorf("escape-heavy problems: %d listed, want 1..%d (the byte bound)", n, maxProblems-1)
	}
	assertUnder1KiB(t, "escape-heavy problems", "up", msg)
	// A first problem larger than the budget on its own is cut to it.
	big := []string{strings.Repeat("<", 2000), "second"}
	msg = "up: " + joinProblems(big)
	if !strings.Contains(msg, "...(cut); and 1 more") {
		t.Errorf("oversized first problem: %.200q", msg[max(0, len(msg)-200):])
	}
	assertUnder1KiB(t, "oversized first problem", "up", msg)
}

// TestProblemListOmittedCount (3): the omitted count is exact in both
// regimes, for every list length around and far past the bounds.
func TestProblemListOmittedCount(t *testing.T) {
	for _, value := range []string{"", strings.Repeat("<", 100), strings.Repeat("\x01", 100)} {
		for _, n := range []int{1, 2, 9, 10, 11, 12, 100, 7000} {
			var problems []string
			for i := range n {
				problems = append(problems, fmt.Sprintf("problem #%d %q", i, clipClient(value)))
			}
			msg := joinProblems(problems)
			got := listed(msg, "problem #")
			omitted := n - got
			if got < 1 || got > maxProblems {
				t.Errorf("n=%d value=%d bytes: %d listed", n, len(value), got)
			}
			if omitted == 0 && strings.Contains(msg, "; and ") || omitted > 0 && !strings.HasSuffix(msg, fmt.Sprintf("; and %d more", omitted)) {
				t.Errorf("n=%d value=%d bytes: %d listed, the count of the %d omitted is wrong: %.120q", n, len(value), got, omitted, msg[max(0, len(msg)-120):])
			}
			// The listed ones are the first ones, in order.
			for i := range got {
				if !strings.Contains(msg, fmt.Sprintf("problem #%d ", i)) {
					t.Errorf("n=%d: problem #%d not listed though %d are", n, i, got)
				}
			}
		}
	}
}

// TestProjectFileProblemsCapped: the bounds on real project files (the
// cases measured before: 7000 short entries, 7000 "marker:", 600
// escape-heavy): the refusal the client receives is under 1 KiB and quotes
// the entry's start.
func TestProjectFileProblemsCapped(t *testing.T) {
	cfg := &Config{Root: "/srv/p/root", State: "/srv/p/state", Projects: "/srv/p/projects", ProjectPaths: []string{"/srv"}}
	for _, c := range []struct {
		name, entry string
		n           int
	}{
		{"short", ":", 7000},
		{"marker", "marker:", 7000},
		{"escape_heavy", "marker:" + strings.Repeat("\x01", 60), 600},
		{"lt_heavy", "marker:" + strings.Repeat("<", 60), 600},
	} {
		yml := "version: 1\nproject: p\npath: /srv/x\nfolder:\n  build_dirs:\n" + strings.Repeat(fmt.Sprintf("  - %q\n", c.entry), c.n)
		_, err := parseProjectFile(cfg, []byte(yml))
		if err == nil {
			t.Fatalf("%s: %d bad build_dirs entries accepted", c.name, c.n)
		}
		msg := err.Error()
		got := listed(msg, "folder.build_dirs entry")
		if !strings.HasSuffix(msg, fmt.Sprintf("; and %d more", c.n-got)) || !strings.Contains(msg, fmt.Sprintf("%q", clipClient(c.entry))) {
			t.Errorf("%s: %d listed; no exact count of the rest or no quoted entry: %.200q", c.name, got, msg[max(0, len(msg)-200):])
		}
		assertUnder1KiB(t, fmt.Sprintf("%s (%d entries, %d listed)", c.name, c.n, got), "up", msg)
	}
}

// TestUpCollisionRefusalBounded: up's claim check refuses a path that
// collides with another project's claim, quoting the client's path, the
// claim and the other project clipped. Two projects: one whose path claim
// the new path lies in, one whose legacy worktree root it takes a worktree
// name in. The other project is named before its claim, so a cut to the
// list budget leaves it. (The list bound is TestProblemListStops'.)
func TestUpCollisionRefusalBounded(t *testing.T) {
	long := "/srv/" + strings.Repeat("<", 30000)
	path := long + "/marker-" + strings.Repeat("<", 30000)
	for _, c := range []struct{ name, claim, mark string }{
		{"path_claim", long, "overlaps the claim of project other: /srv/<"},
		{"worktree_claim", "worktree:marker-{name}" + strings.Repeat("<", 2000) + ":" + long, "collides with the worktree root of project other: /srv/<"},
	} {
		dir := t.TempDir()
		cfg := &Config{State: filepath.Join(dir, "state"), Projects: filepath.Join(dir, "projects"), LockWaitSeconds: 5}
		if err := os.MkdirAll(cfg.Projects, 0700); err != nil {
			t.Fatal(err)
		}
		data, _ := json.Marshal([]string{c.claim})
		if err := os.WriteFile(filepath.Join(cfg.Projects, "other.claim"), data, 0600); err != nil {
			t.Fatal(err)
		}
		err := claim(cfg, &projectFile{Project: "p", Path: path})
		if err == nil {
			t.Fatalf("%s: a path colliding with another project's claim was accepted", c.name)
		}
		msg := err.Error()
		if !strings.Contains(msg, clipClient(path)) || !strings.Contains(msg, c.mark) {
			t.Errorf("%s: refusal does not name the path's start and the other project: %.300q", c.name, msg)
		}
		assertUnder1KiB(t, c.name, "up", msg)
	}
}

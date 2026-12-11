package main

import (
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

// TestProjectNameCapped: a project name is at most maxProjectName characters,
// in the request schema and in the project file alike (one pattern), so a
// valid-looking 60000-character name is refused before it reaches the
// filesystem, under 1 KiB, still naming its start and the limit.
func TestProjectNameCapped(t *testing.T) {
	ok, over, huge := strings.Repeat("a", maxProjectName), strings.Repeat("a", maxProjectName+1), "marker-"+strings.Repeat("a", 60000)
	bounded := func(what, msg string) {
		t.Helper()
		data, _ := json.Marshal(controlReply{Exit: exitUsage, Error: msg})
		if len(data) > 1024 {
			t.Errorf("%s: refusal is %d bytes as JSON (want at most 1024): %.200s", what, len(data), data)
		}
		t.Logf("%s: refusal %d bytes as JSON", what, len(data))
	}
	for _, argv := range [][]string{{"down", "-project"}, {"config", "-project"}, {"project", "-project"}, {"logs", "-project"}, {"folder", "-op", "create", "-project"}} {
		if err := checkRequest(append(slices.Clone(argv), ok), 0); err != nil {
			t.Errorf("%v with a %d-character name refused: %v", argv, maxProjectName, err)
		}
		for _, name := range []string{over, huge} {
			err := checkRequest(append(slices.Clone(argv), name), 0)
			if err == nil || !strings.Contains(err.Error(), "-project needs a value matching "+projectName.String()) {
				t.Errorf("%v with a %d-character name: %v", argv, len(name), err)
				continue
			}
			bounded(fmt.Sprintf("%v %d", argv[0], len(name)), err.Error())
		}
	}
	cfg := &Config{Root: "/srv/p/root", State: "/srv/p/state", Projects: "/srv/p/projects", ProjectPaths: []string{"/srv"}}
	if _, err := parseProjectFile(cfg, []byte("version: 1\nproject: "+ok+"\npath: /srv/x\n")); err != nil {
		t.Errorf("project file with a %d-character name refused: %v", maxProjectName, err)
	}
	for _, name := range []string{over, huge} {
		_, err := parseProjectFile(cfg, []byte("version: 1\nproject: "+name+"\npath: /srv/x\n"))
		if err == nil {
			t.Errorf("project file with a %d-character name accepted", len(name))
			continue
		}
		want := fmt.Sprintf("project %q must match %s", clipClient(name), projectNameRule)
		if !strings.Contains(err.Error(), want) || !strings.Contains(err.Error(), "at most 64 characters") {
			t.Errorf("project file, %d-character name: %.300q does not contain %.300q", len(name), err.Error(), want)
		}
		bounded(fmt.Sprintf("project file %d", len(name)), err.Error())
	}
	_, err := loadProject(&Config{Projects: t.TempDir()}, huge)
	if err == nil || !strings.Contains(err.Error(), "at most 64 characters") || !strings.Contains(err.Error(), "marker-") {
		t.Errorf("loadProject of a 60007-character name: %v", err)
	} else {
		bounded("loadProject", err.Error())
	}
}

// TestProjectFileProblemsCapped: a project file's problems are listed until
// maxProblems are listed or the list reaches problemsBudget bytes as reply
// JSON, then counted, so neither the number of bad entries a client puts in
// its file nor their escapes set the size of the refusal (under 1 KiB).
func TestProjectFileProblemsCapped(t *testing.T) {
	// The count bound wins: twenty short problems.
	var short []string
	for i := range 20 {
		short = append(short, fmt.Sprintf("problem %d", i))
	}
	got := joinProblems(short)
	if want := strings.Join(short[:maxProblems], "; ") + "; and 10 more"; got != want {
		t.Errorf("twenty short problems: %q, want %q", got, want)
	}
	cfg := &Config{Root: "/srv/p/root", State: "/srv/p/state", Projects: "/srv/p/projects", ProjectPaths: []string{"/srv"}}
	worst := 0
	for _, c := range []struct {
		name, entry string
		n           int
	}{
		{"short", ":", 7000},
		{"marker", "marker:", 7000},
		{"escape_heavy", "marker:" + strings.Repeat("\x01", 60), 600},
		{"lt_heavy", "marker:" + strings.Repeat("<", 60), 600},
		{"lt_long", "marker:" + strings.Repeat("<", 60000), 1},
	} {
		yml := "version: 1\nproject: p\npath: /srv/x\nfolder:\n  build_dirs:\n" + strings.Repeat(fmt.Sprintf("  - %q\n", c.entry), c.n)
		_, err := parseProjectFile(cfg, []byte(yml))
		if err == nil {
			t.Fatalf("%s: %d bad build_dirs entries accepted", c.name, c.n)
		}
		msg := err.Error()
		data, _ := json.Marshal(controlReply{Exit: exitUsage, Error: msg, Request: "0123456789ab"})
		listed := strings.Count(msg, "folder.build_dirs entry")
		t.Logf("%s: file %d bytes, %d problems -> %d listed, reply %d bytes as JSON", c.name, len(yml), c.n, listed, len(data))
		worst = max(worst, len(data))
		if listed < 1 || listed > maxProblems {
			t.Errorf("%s: %d problems listed", c.name, listed)
		}
		if rest := c.n - listed; rest > 0 && !strings.HasSuffix(msg, fmt.Sprintf("; and %d more", rest)) {
			t.Errorf("%s: refusal does not end with the exact count of the rest (%d): %.200q", c.name, rest, msg[max(0, len(msg)-200):])
		}
		if !strings.Contains(msg, fmt.Sprintf("%q", clipClient(c.entry))) {
			t.Errorf("%s: refusal does not quote the entry's start: %.300q", c.name, msg)
		}
		if c.name == "escape_heavy" && listed >= maxProblems {
			t.Errorf("escape_heavy: %d listed: the byte bound did not win", listed)
		}
		if len(data) > 1024 {
			t.Errorf("%s: reply is %d bytes as JSON (want at most 1024)", c.name, len(data))
		}
	}
	t.Logf("worst reply: %d bytes", worst)
}

// TestUpCollisionRefusalBounded: up's claim check lists every other project
// whose claim the new path collides with; the path is the client's (its
// project file) and the claims are other projects' paths, so each value is
// clipped and the list is bounded like a project file's problems. Two
// projects whose paths collide, then two hundred.
func TestUpCollisionRefusalBounded(t *testing.T) {
	for _, c := range []struct {
		name   string
		others int
		mode   int // 0: path claims, 1: legacy worktree claims, 2: both alternating
	}{{"two_projects_path", 1, 0}, {"two_projects_worktree", 1, 1}, {"many_projects_path", 200, 0}, {"many_projects_worktree", 200, 1}, {"many_projects_mixed", 200, 2}} {
		dir := t.TempDir()
		cfg := &Config{State: filepath.Join(dir, "state"), Projects: filepath.Join(dir, "projects"), LockWaitSeconds: 5}
		if err := os.MkdirAll(cfg.Projects, 0700); err != nil {
			t.Fatal(err)
		}
		long := "/srv/" + strings.Repeat("<", 30000)
		for i := range c.others {
			claim := []string{long}
			if c.mode == 1 || c.mode == 2 && i%2 == 1 {
				claim = []string{"worktree:marker-{name}" + strings.Repeat("<", 2000) + ":" + long}
			}
			data, _ := json.Marshal(claim)
			if err := os.WriteFile(filepath.Join(cfg.Projects, fmt.Sprintf("other%03d.claim", i)), data, 0600); err != nil {
				t.Fatal(err)
			}
		}
		path := long + "/marker-" + strings.Repeat("<", 30000)
		err := claim(cfg, &projectFile{Project: "p", Path: path})
		if err == nil {
			t.Fatalf("%s: a path inside another project's claim was accepted", c.name)
		}
		msg := err.Error()
		data, _ := json.Marshal(controlReply{Exit: exitUsage, Error: msg, Request: "0123456789ab"})
		listed := strings.Count(msg, "claimed by project") + strings.Count(msg, "collides with the worktree root")
		t.Logf("%s: %d colliding projects -> %d listed, reply %d bytes as JSON", c.name, c.others, listed, len(data))
		if len(data) > 1024 {
			t.Errorf("%s: reply is %d bytes as JSON (want at most 1024): %.200s", c.name, len(data), data)
		}
		if !strings.Contains(msg, clipClient(path)) || !strings.Contains(msg, "claimed by project other") && !strings.Contains(msg, "of project other") {
			t.Errorf("%s: refusal does not name the path's start and a colliding project: %.300q", c.name, msg)
		}
		if rest := c.others - listed; listed < 1 || rest > 0 && !strings.HasSuffix(msg, fmt.Sprintf("; and %d more", rest)) {
			t.Errorf("%s: %d listed of %d, refusal does not end with the count of the rest: %.200q", c.name, listed, c.others, msg[max(0, len(msg)-200):])
		}
	}
}

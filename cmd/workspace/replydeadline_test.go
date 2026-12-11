package main

import (
	"encoding/json"
	"fmt"
	"log/slog"
	"net"
	"os"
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

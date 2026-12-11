package main

import (
	"bytes"
	"encoding/json"
	"net"
	"os"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

// TestUnreadOversizedReply: a refusal may quote client text unclipped (a
// sweep root that fails snapshotName is quoted whole by onlyNames, and JSON
// turns each '<' into six bytes), so a valid-length request earns a reply of
// about 360 KB, larger than the socket send buffer (212992 bytes by default).
// A client that sends it and never reads must not hold the handler: the
// reply's write deadline (request_timeout_seconds) ends the write.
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
	// Unescaped, as any client may send it (Python's json.dumps does): 60 KB on
	// the wire, under maxRequest.
	var buf bytes.Buffer
	enc := json.NewEncoder(&buf)
	enc.SetEscapeHTML(false)
	if err := enc.Encode(controlRequest{Argv: []string{"sweep", strings.Repeat("<", 60000)}}); err != nil {
		t.Fatal(err)
	}
	line := bytes.TrimSuffix(buf.Bytes(), []byte{'\n'})
	fd := int(null.Fd())
	cfg := &Config{RequestTimeoutSeconds: 1}
	done := make(chan struct{})
	start := time.Now()
	go func() {
		defer close(done)
		handle(t.Context(), cfg, "", conn, &unix.Ucred{Pid: int32(os.Getpid()), Uid: uint32(os.Getuid())}, newAdmission(cfg), func() {})
	}()
	// Sent while the handler reads: a 60 KB message with descriptors does not
	// fit the pair's buffer at once (measured: Sendmsg blocks before handle runs).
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
		t.Fatalf("%d bytes of the reply reached the client: the refusal is not the ~360 KB reply cut at the send buffer, so the scenario shows nothing", queued)
	}
	t.Logf("handler returned after %s; %d bytes of the reply reached the client", time.Since(start).Round(time.Millisecond), queued)
}

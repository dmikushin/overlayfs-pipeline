//go:build testhooks

package engine

import (
	"net"
	"strings"
	"testing"
)

// TestUnreadHoldEndsWithTheRead: the per-uid hold on a connection whose
// request is not read yet (max_clients_per_uid=1 in startCorpusDaemon) ends
// when the daemon's read of that request ends, not when its handler returns.
// A serial client that got its reply, or that hung up, and connects again at
// once must not be refused "not read yet". The daemon is the protocol
// corpus's workspaced (a separate process); each case repeats the serial
// pattern so the window between the reply and the handler's return is hit.
func TestUnreadHoldEndsWithTheRead(t *testing.T) {
	const rounds = 300
	d := startCorpusDaemon(t, t.TempDir())
	refused := corpusCase{name: "refuse-unknown", argv: []string{"frobnicate"}}
	next := func(t *testing.T, round int, after string) {
		t.Helper()
		res, err := d.roundTrip(t, refused)
		if err != nil {
			t.Fatalf("round %d: %v\ndaemon log:\n%s", round, err, d.logTail())
		}
		if strings.Contains(res.errText, "not read yet") {
			t.Fatalf("round %d: connection right after %s refused: exit %d: %s", round, after, res.exit, res.errText)
		}
		if res.exit != exitUsage {
			t.Fatalf("round %d: exit %d, want %d: %s", round, res.exit, exitUsage, res.errText)
		}
	}
	t.Run("after-refusal", func(t *testing.T) {
		for i := 0; i < rounds; i++ {
			next(t, i, "a refused request")
		}
	})
	t.Run("after-peer-close", func(t *testing.T) {
		for i := 0; i < rounds; i++ {
			conn, err := net.DialUnix("unix", nil, &net.UnixAddr{Name: d.sock, Net: "unix"})
			if err != nil {
				t.Fatal(err)
			}
			conn.Close()
			next(t, i, "a connection closed without a request")
		}
	})
}

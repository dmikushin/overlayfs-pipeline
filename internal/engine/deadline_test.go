package engine

import (
	"context"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// lateTimer is a context whose deadline passes before its own timer has run:
// the connection that carries the deadline times out while Err is still nil.
type lateTimer struct {
	context.Context
	at time.Time
}

func (c lateTimer) Deadline() (time.Time, bool) { return c.at, true }

// A server that accepts and never answers is named as such whichever of the
// two timers fires first (review_readonly_plugin_hang).
func TestHungPluginIsNamedWhicheverTimerFiresFirst(t *testing.T) {
	socket := filepath.Join(t.TempDir(), "p.sock")
	l, err := net.Listen("unix", socket)
	must(t, err)
	defer l.Close()
	late := func() context.Context { return lateTimer{context.Background(), time.Now().Add(20 * time.Millisecond)} }

	err = pluginAnswers(late(), &Config{Socket: socket, RequestTimeoutSeconds: 5})
	if err == nil || !strings.Contains(err.Error(), "did not answer a Stat within request_timeout_seconds=5") {
		t.Errorf("pluginAnswers: %v", err)
	}
	r := readOnly{timeout: 5 * time.Second}
	err = r.bound(late(), "Walk", func(ctx context.Context) error {
		if err := probeSnapshotter(ctx, socket); err != nil {
			return fmt.Errorf("walk: %w", err)
		}
		return nil
	})
	if err == nil || err.Error() != "plugin unresponsive: Walk timed out after 5 s" {
		t.Errorf("bound: %v", err)
	}
	// Any other failure keeps its own words.
	if err := r.bound(late(), "Walk", func(context.Context) error { return os.ErrNotExist }); err != os.ErrNotExist {
		t.Errorf("bound: %v", err)
	}
}

package main

import (
	"context"
	"os"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"

	"github.com/containerd/containerd/v2/core/snapshots"
)

// walkOnly is a snapshotter with no records; status calls only its Walk.
type walkOnly struct{ snapshots.Snapshotter }

func (walkOnly) Walk(context.Context, snapshots.WalkFunc, ...string) error { return nil }

// A hung read of the generation head (a FIFO without a writer: open never
// returns) does not hang status: it answers within the fsguard bound
// (request_timeout_seconds) with the fsguard's message naming the read.
func TestStatusHungHeadRead(t *testing.T) {
	dir := t.TempDir()
	cfg := &Config{Root: filepath.Join(dir, "root"), State: filepath.Join(dir, "state"), View: filepath.Join(dir, "view"),
		LockTimeoutSeconds: 3, RequestTimeoutSeconds: 1}
	for _, d := range []string{cfg.Root, cfg.State, cfg.View} {
		if err := os.MkdirAll(d, 0700); err != nil {
			t.Fatal(err)
		}
	}
	head := filepath.Join(cfg.State, "head")
	if err := syscall.Mkfifo(head, 0600); err != nil {
		t.Fatal(err)
	}
	defer func() { // release the hung reader: a writer opens and closes the FIFO
		if f, err := os.OpenFile(head, os.O_WRONLY|syscall.O_NONBLOCK, 0); err == nil {
			f.Close()
		}
	}()
	saved := clientStdout
	clientStdout = &lockedBuffer{}
	defer func() { clientStdout = saved }()
	done := make(chan error, 1)
	start := time.Now()
	go func() { done <- status(context.Background(), cfg, walkOnly{}, false) }()
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("status: %v", err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("status did not answer within 5 s with the head read hung (bound 1 s)")
	}
	if took := time.Since(start); took > 3*time.Second {
		t.Fatalf("status took %s with a bound of 1 s", took)
	}
	clientStdout.mu.Lock()
	out := clientStdout.buf.String()
	clientStdout.mu.Unlock()
	if !strings.Contains(out, "head_error=filesystem unresponsive: read generation head in "+cfg.State) {
		t.Fatalf("status output lacks the fsguard message:\n%s", out)
	}
}

// A hung project load (its record a FIFO without a writer) does not hang the
// runtime gate: it refuses within the bound with the fsguard's message.
func TestRuntimeGateHungProjectLoad(t *testing.T) {
	dir := t.TempDir()
	cfg := &Config{State: filepath.Join(dir, "state"), Projects: filepath.Join(dir, "projects"), LockTimeoutSeconds: 3, RequestTimeoutSeconds: 1}
	for _, d := range []string{cfg.State, cfg.Projects} {
		if err := os.MkdirAll(d, 0700); err != nil {
			t.Fatal(err)
		}
	}
	record := filepath.Join(cfg.Projects, "hungload.json")
	if err := syscall.Mkfifo(record, 0600); err != nil {
		t.Fatal(err)
	}
	defer func() {
		if f, err := os.OpenFile(record, os.O_WRONLY|syscall.O_NONBLOCK, 0); err == nil {
			f.Close()
		}
	}()
	verdict := make(chan string, 1)
	go func() { verdict <- runtimeGate(context.Background(), context.Background(), cfg, "hungload") }()
	select {
	case v := <-verdict:
		if !strings.Contains(v, "filesystem unresponsive: load project hungload") {
			t.Fatalf("gate verdict %q lacks the fsguard message", v)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("the runtime gate did not answer within 5 s with the project load hung (bound 1 s)")
	}
}

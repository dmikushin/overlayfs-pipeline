package engine

import (
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"testing"
	"time"
)

// status reads its "state" group from the fs-read helper, over JSON. A plain decode turns every
// number of the group's untyped map into a float64, and the plain-text status printer formats it
// with %v: daemon_pid came out as 1.126208e+06 (measured 2026-12-11), while -json hid it (the
// JSON encoder prints an integral float without an exponent). An integer fact has to stay an
// integer across that boundary.
func TestStatusStateKeepsDaemonPIDIntegralThroughHelper(t *testing.T) {
	dir := t.TempDir()
	state := filepath.Join(dir, "state")
	if err := os.MkdirAll(state, 0o700); err != nil {
		t.Fatal(err)
	}
	// The daemon's record: this test process's pid, which daemonFacts requires to be alive.
	record := fmt.Sprintf(`{"pid":%d,"started":%q,"release":"0123456789ab"}`,
		os.Getpid(), time.Now().UTC().Format(time.RFC3339))
	if err := os.WriteFile(filepath.Join(state, "daemon.json"), []byte(record), 0o600); err != nil {
		t.Fatal(err)
	}
	cfg := &Config{State: state}
	cfg.path = filepath.Join(dir, "config.json")

	var st statusStateFacts
	if err := fsRead(cfg, cfg.path, "state", 10*time.Second, &st); err != nil {
		t.Fatal(err)
	}
	want := strconv.Itoa(os.Getpid())
	// The plain-text status printer's format, on the same value it prints.
	if got := fmt.Sprintf("%v", st.Daemon["daemon_pid"]); got != want {
		t.Fatalf("status would print daemon_pid=%s, want %s: the helper's JSON turned the pid into %T", got, want, st.Daemon["daemon_pid"])
	}
}

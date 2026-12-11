package engine

import (
	"log/slog"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// auditFixture is a config with a state directory, a reserve counter and a
// log file, at a 1 s request bound (the fs-read tests' bound).
func auditFixture(t *testing.T) *Config {
	dir := t.TempDir()
	cfg := &Config{Root: filepath.Join(dir, "root"), State: filepath.Join(dir, "state"), View: filepath.Join(dir, "view"),
		LogFile: filepath.Join(dir, "log", "audit.jsonl"), LogMaxBytes: 1 << 20, LogKeep: 2,
		LockTimeoutSeconds: 3, RequestTimeoutSeconds: 1, path: filepath.Join(dir, "config.json")}
	for _, d := range []string{cfg.Root, cfg.State, cfg.View, filepath.Dir(cfg.LogFile)} {
		if err := os.MkdirAll(d, 0700); err != nil {
			t.Fatal(err)
		}
	}
	fillReserve(cfg)
	return cfg
}

func dropCount(t *testing.T, cfg *Config) (int, bool) {
	t.Helper()
	return (auditDrops{filepath.Join(reserveDir(cfg), reserveCounter)}).count()
}

// A helper that never answers makes the audit write return "dropped" within
// the bound, and the preallocated drop counter increases by one. The record
// itself never reaches the log.
func TestAuditAppendHelperNeverAnswers(t *testing.T) {
	cfg := auditFixture(t)
	t.Setenv("FSREAD_TEST_HANG", "audit-append")
	before, ok := dropCount(t, cfg)
	if !ok {
		t.Fatalf("the drop counter %s is missing", filepath.Join(reserveDir(cfg), reserveCounter))
	}
	sink := newAuditSink(cfg)
	start := time.Now()
	verdict := sink.appendOnce([]string{`{"time":"now","msg":"a record"}` + "\n"}, nil)
	took := time.Since(start)
	if verdict != "dropped" {
		t.Fatalf("a hung audit-append helper gave %q, want dropped", verdict)
	}
	if took > 1500*time.Millisecond {
		t.Fatalf("the audit write took %s with a 1 s bound", took)
	}
	after, _ := dropCount(t, cfg)
	if after != before+1 {
		t.Fatalf("drop counter %d -> %d, want +1 (before %d)", before, after, before)
	}
	if data, err := os.ReadFile(cfg.LogFile); err == nil && strings.Contains(string(data), "a record") {
		t.Fatalf("the dropped record reached the log: %s", data)
	}
	sink.Close()
}

// The healthy case: a record queued through Write reaches the log through the
// helper, in order, and the counter stays at zero.
func TestAuditAppendHealthyOrder(t *testing.T) {
	cfg := auditFixture(t)
	sink := newAuditSink(cfg)
	logger := newAuditLoggerForTest(sink, cfg)
	logger.Info("first")
	logger.Info("second")
	if err := sink.Close(); err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(cfg.LogFile)
	if err != nil {
		t.Fatalf("the audit log %s: %v", cfg.LogFile, err)
	}
	lines := strings.Split(strings.TrimSpace(string(data)), "\n")
	if len(lines) != 2 || !strings.Contains(lines[0], `"msg":"first"`) || !strings.Contains(lines[1], `"msg":"second"`) {
		t.Fatalf("audit log lines out of order or missing: %q", lines)
	}
	if n, _ := dropCount(t, cfg); n != 0 {
		t.Fatalf("drop counter %d after healthy appends, want 0", n)
	}
}

// newAuditLoggerForTest builds an audit logger over SINK (the production one
// is built in setupLogging).
func newAuditLoggerForTest(sink *auditBounded, cfg *Config) *slog.Logger {
	return slog.New(slog.NewJSONHandler(sink, nil)).With("component", componentName, "op", "test")
}

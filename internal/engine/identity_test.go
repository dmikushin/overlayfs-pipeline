package engine

import (
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func formatState(t *testing.T, recorded string) *Config {
	t.Helper()
	cfg := &Config{State: t.TempDir()}
	if recorded != "" {
		if err := os.WriteFile(formatVersionPath(cfg), []byte(recorded+"\n"), 0600); err != nil {
			t.Fatal(err)
		}
	}
	return cfg
}

func recordedFormat(t *testing.T, cfg *Config) string {
	t.Helper()
	data, err := os.ReadFile(formatVersionPath(cfg))
	if err != nil {
		t.Fatal(err)
	}
	return strings.TrimSpace(string(data))
}

// The daemon's start migrates forward one journaled step at a time, records
// each format only after its step, and refuses (75) a format it cannot reach
// without changing anything.
func TestStateFormatMigration(t *testing.T) {
	var ran []string
	step := func(name string, fail bool) func(*Config) error {
		return func(*Config) error {
			ran = append(ran, name)
			if fail {
				return errors.New("injected")
			}
			return nil
		}
	}

	cfg := formatState(t, "")
	if err := migrateStateTo(cfg, 1, nil); err != nil || recordedFormat(t, cfg) != "1" {
		t.Fatalf("a state without a record: err=%v, want format 1 recorded", err)
	}

	cfg = formatState(t, "1")
	ran = nil
	if err := migrateStateTo(cfg, 3, map[int]func(*Config) error{1: step("1to2", false), 2: step("2to3", false)}); err != nil {
		t.Fatalf("migration 1->3: %v", err)
	}
	journal, _ := os.ReadFile(filepath.Join(cfg.State, "format_migrations.log"))
	if recordedFormat(t, cfg) != "3" || strings.Join(ran, ",") != "1to2,2to3" ||
		!strings.Contains(string(journal), "from=1 to=2 done") || !strings.Contains(string(journal), "from=2 to=3 done") {
		t.Fatalf("migration 1->3: format=%s ran=%v journal=%q", recordedFormat(t, cfg), ran, journal)
	}

	cfg = formatState(t, "1")
	ran = nil
	err := migrateStateTo(cfg, 3, map[int]func(*Config) error{1: step("1to2", false), 2: step("2to3", true)})
	journal, _ = os.ReadFile(filepath.Join(cfg.State, "format_migrations.log"))
	if err == nil || recordedFormat(t, cfg) != "2" || !strings.Contains(string(journal), "from=2 to=3 failed") {
		t.Fatalf("failed step: err=%v format=%s journal=%q, want format 2 kept", err, recordedFormat(t, cfg), journal)
	}

	for _, c := range []struct{ recorded string }{{"5"}, {"garbage"}} {
		cfg = formatState(t, c.recorded)
		err := migrateStateTo(cfg, 3, map[int]func(*Config) error{1: step("x", false), 2: step("x", false)})
		var r refusal
		if !errors.As(err, &r) || !strings.Contains(err.Error(), "is not supported by this release") || recordedFormat(t, cfg) != c.recorded {
			t.Fatalf("format %s: err=%v format=%s, want a refusal and nothing changed", c.recorded, err, recordedFormat(t, cfg))
		}
	}

	cfg = formatState(t, "1")
	ran = nil
	err = migrateStateTo(cfg, 3, map[int]func(*Config) error{1: step("1to2", false)})
	var r refusal
	if !errors.As(err, &r) || len(ran) != 0 || recordedFormat(t, cfg) != "1" {
		t.Fatalf("missing step 2->3: err=%v ran=%v format=%s, want a refusal before any step", err, ran, recordedFormat(t, cfg))
	}
}

// B6 (slice b6-gaps): <state>/format_migrations.log is capped like the other
// logs: past migrations_log_max_bytes the next journalFormat rotates it to
// format_migrations.log.1 (one generation kept), so a step that keeps failing
// cannot grow it without bound. On the base branch the journal grows past
// every bound: this test fails there (no .1, size > cap).
func TestMigrationsLogCapped(t *testing.T) {
	cfg := formatState(t, "1")
	cfg.MigrationsLogMaxBytes = 4096
	fail := func(*Config) error { return errors.New("injected") }
	// A failing step journals "started" and "failed" at every attempt; run
	// enough attempts to write far past the cap.
	for i := 0; i < 200; i++ {
		if err := migrateStateTo(cfg, 2, map[int]func(*Config) error{1: fail}); err == nil {
			t.Fatalf("attempt %d: the failing step was not refused", i)
		}
	}
	journal, err := os.ReadFile(filepath.Join(cfg.State, "format_migrations.log"))
	if err != nil {
		t.Fatal(err)
	}
	rotated, rerr := os.ReadFile(filepath.Join(cfg.State, "format_migrations.log.1"))
	if rerr != nil {
		t.Fatalf("no rotation happened: format_migrations.log is %d bytes, cap %d (base branch behaviour): %v",
			len(journal), cfg.MigrationsLogMaxBytes, rerr)
	}
	if int64(len(journal)) > cfg.MigrationsLogMaxBytes+512 {
		t.Fatalf("format_migrations.log is %d bytes past the cap %d plus one line", len(journal), cfg.MigrationsLogMaxBytes)
	}
	if len(rotated) == 0 {
		t.Fatal("the kept generation format_migrations.log.1 is empty")
	}
	if _, err := os.Stat(filepath.Join(cfg.State, "format_migrations.log.2")); err == nil {
		t.Fatal("more than one generation kept")
	}
	// The journal still answers: the failing step is still journalled.
	if !strings.Contains(string(journal), "failed") {
		t.Fatalf("the current journal has no failed line: %q", journal)
	}
}

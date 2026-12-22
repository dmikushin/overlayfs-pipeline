package engine

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// TestFormatCorpusStoreIDKill is the child corpusStoreIDPending starts.
// killPoint("storeid-pending") inside writeStoreID SIGKILLs this process
// after the pending file is written and before the store id is. A release
// build's killPoint is a no-op, so the parent does not start this test then.
func TestFormatCorpusStoreIDKill(t *testing.T) {
	if os.Getenv("FORMAT_CORPUS_KILL_CHILD") != "1" {
		t.Skip("spawned by corpusStoreIDPending to interrupt writeStoreID")
	}
	cfg := &Config{Root: os.Getenv("FORMAT_CORPUS_KILL_ROOT"), State: os.Getenv("FORMAT_CORPUS_KILL_STATE")}
	err := writeStoreID(cfg)
	t.Fatalf("writeStoreID returned %v; killPoint storeid-pending should have killed this process", err)
}

func corpusDaemonRecord(t *testing.T, cfg *Config) []formatRecord {
	if err := writeDaemonRecord(cfg); err != nil {
		t.Fatal(err)
	}
	rec := corpusRec(t, "daemon-record", "<state>/daemon.json", daemonRecordPath(cfg))
	rec.volatileKeys = []formatVolatileKey{{"pid", "pid"}, {"started", "clock"}, {"release", "release"}}
	return []formatRecord{rec}
}

func corpusFormatVersion(t *testing.T, cfg *Config) []formatRecord {
	if err := migrateState(cfg); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "format-version", "<state>/format_version", formatVersionPath(cfg))}
}

func corpusFormatMigrations(t *testing.T, cfg *Config) []formatRecord {
	if err := journalFormat(cfg, 1, "started"); err != nil {
		t.Fatal(err)
	}
	rec := corpusRec(t, "format-migrations", "<state>/format_migrations.log", formatJournalPath(cfg))
	rec.volatileText = "migration-line"
	return []formatRecord{rec}
}

func corpusRestoreState(t *testing.T, cfg *Config) []formatRecord {
	since := time.Date(2026, 12, 8, 10, 0, 0, 0, time.UTC)
	next := time.Date(2026, 12, 8, 11, 0, 0, 0, time.UTC)
	if err := persistRestore(cfg, "demo", &restoreState{since: since, failed: "generation missing", attempts: 2, next: next}); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "restore-state", "<state>/restore/<name>.json", restoreStatePath(cfg, "demo"))}
}

func corpusRuntimeState(t *testing.T, cfg *Config) []formatRecord {
	showRuntime(cfg, "demo", "restoring", "the store was cleared")
	rec := corpusRec(t, "runtime-state", "<state>/runtime/<name>.json", runtimeStatePath(cfg, "demo"))
	rec.volatileKeys = []formatVolatileKey{{"time", "clock"}}
	return []formatRecord{rec}
}

func corpusUpMarker(t *testing.T, cfg *Config) []formatRecord {
	held, err := upLockWithin(cfg, "demo", "bringing up", 0)
	if err != nil {
		t.Fatal(err)
	}
	rec := corpusRec(t, "up-marker", "<state>/runtime/<name>.up.json", upMarkerPath(cfg, "demo"))
	rec.data = recData(t, rec.file)
	rec.volatileKeys = []formatVolatileKey{{"pid", "pid"}, {"since", "clock"}}
	held.Close()
	return []formatRecord{rec}
}

func corpusAdoptPending(t *testing.T, cfg *Config) []formatRecord {
	if err := recoverStore(cfg); err != nil {
		t.Fatal(err)
	}
	rec := corpusRec(t, "adopt-pending", "<state>/store-adopt-pending", adoptPendingPath(cfg))
	rec.volatileText = "adopt-mark"
	return []formatRecord{rec}
}

func corpusProjectClaim(t *testing.T, cfg *Config) []formatRecord {
	spec := &projectFile{Project: "demo", Path: filepath.Join(cfg.Projects, "tree")}
	if err := claim(cfg, spec); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "project-claim", "<projects>/<name>.claim", claimPath(cfg, "demo"))}
}

func corpusPublicationHead(t *testing.T, cfg *Config) []formatRecord {
	if err := publishHead(cfg.State, "", "published-1"); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "publication-head", "<state>/head", filepath.Join(cfg.State, "head"))}
}

func corpusSpaceView(t *testing.T, cfg *Config) []formatRecord {
	l := newSpaceLedger()
	l.statePath = spaceViewPath(cfg)
	l.delegation = "ok"
	l.sample.At = time.Now()
	l.sample.MemHeadroom = 4096
	l.sample.MemSource = "MemAvailable"
	l.sample.MemSize = 8192
	l.sample.PSIMem = 1.5
	l.sample.PSICPU = 0.25
	l.sample.FDs = 7
	l.sample.Procs = 3
	l.sample.FuseMounts = 1
	l.sample.FuseMountMax = 1000
	l.sample.FS = []fsView{{Dev: 1, Paths: []string{cfg.Root}, Size: 1 << 20, Free: 1 << 19, Inodes: 1000, FreeInodes: 900}}
	l.live[1] = &spaceJob{id: 1, kind: "folder", project: "demo", key: "fj", reserve: 4096, basis: "folder cap", dev: 1, created: true}
	l.publish()
	rec := corpusRec(t, "space-view", "<state>/space.json", spaceViewPath(cfg))
	rec.volatileKeys = []formatVolatileKey{{"at", "clock"}}
	return []formatRecord{rec}
}

func corpusWorkspaceRecord(t *testing.T, cfg *Config) []formatRecord {
	t.Setenv("XDG_STATE_HOME", filepath.Join(t.TempDir(), "xdg"))
	r := &workspaceRecord{
		Name:          "corpus",
		UID:           1000,
		Unit:          workspaceUnit("corpus"),
		ControlSocket: "/run/corpus/control.sock",
		Attachments:   []workspaceAttachment{{Kind: "git", Git: "demo", Target: "/workspace", Folder: "fj"}},
		Caches:        []workspaceCache{{Cache: "objects", Target: "/cache", Socket: "/run/corpus/objects.sock"}},
	}
	if err := saveWorkspaceRecord(r); err != nil {
		t.Fatal(err)
	}
	path, err := workspaceRecordPath("corpus")
	if err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "workspace-record", "$XDG_STATE_HOME/overlayfs-pipeline/workspaces/<name>.json", path)}
}

func corpusArchiveJournal(t *testing.T, cfg *Config) []formatRecord {
	partial := filepath.Join(cfg.Root, "out.tar.partial-sample")
	if err := beginArchive(cfg, "sample", partial); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "archive-journal", "<state>/archives/<id>.json", filepath.Join(archiveDir(cfg), "sample.json"))}
}

func corpusAuditDropped(t *testing.T, cfg *Config) []formatRecord {
	fillReserve(cfg)
	drops := auditDrops{filepath.Join(reserveDir(cfg), reserveCounter)}
	if _, err := drops.update(func(int) int { return 3 }); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "audit-dropped", "<state>/.reserve/audit-dropped", drops.path)}
}

func TestFormatCorpusReadmeAgrees(t *testing.T) {
	readme, err := os.ReadFile(filepath.Join(formatGoldensDir(), "README.md"))
	if err != nil {
		t.Fatal(err)
	}
	text := string(readme)
	entries, err := os.ReadDir(formatGoldensDir())
	if err != nil {
		t.Fatal(err)
	}
	for _, e := range entries {
		name, ok := strings.CutSuffix(e.Name(), ".golden")
		if !ok {
			continue
		}
		body, err := os.ReadFile(filepath.Join(formatGoldensDir(), e.Name()))
		if err != nil {
			t.Fatal(err)
		}
		source := ""
		for _, line := range strings.Split(string(body), "\n") {
			if strings.HasPrefix(line, "# source ") {
				source = strings.TrimPrefix(line, "# source ")
			}
		}
		if source != "real-writer" && source != "hand-built" {
			t.Errorf("%s header source is %q", e.Name(), source)
		}
		named := e.Name()
		if strings.HasPrefix(name, "admission-counter-after-") {
			named = "admission-counter-after-1..10.golden"
		}
		if !strings.Contains(text, named) {
			t.Errorf("README does not name %s", e.Name())
		}
		if !strings.Contains(text, "| "+source+" |") {
			t.Errorf("README has no %s column value", source)
		}
		if source == "hand-built" && !strings.Contains(text, e.Name()+":") && !strings.Contains(text, name+".golden:") {
			t.Errorf("hand-built %s is not in the Gaps section", e.Name())
		}
	}
	for _, excluded := range []string{
		"overlay seeded marker",
		"pid file",
		"handover record",
		"paused file",
		"git HEAD",
		"git config",
		"git alternates",
		"rechain marker",
		"request transcripts",
	} {
		if !strings.Contains(text, excluded) {
			t.Errorf("README Excluded does not name %q", excluded)
		}
	}
}

func corpusArgvLog(t *testing.T, cfg *Config) []formatRecord {
	// The audit case already drives the sink. This case drives it again so the
	// argv file has its own golden: one JSON line, the full command line.
	prevLogger, prevAudit := logger, auditLogger
	defer func() { logger, auditLogger = prevLogger, prevAudit }()
	closer := setupLogging(cfg, "corpus")
	auditLogger.Info("command", "argv", []string{"workspace", "--token", "s3cret"})
	flushAudit()
	if err := closer.Close(); err != nil {
		t.Fatal(err)
	}
	rec := corpusRec(t, "argv-log", "<log_file> with -argv.jsonl in place of .jsonl", argvFile(cfg))
	rec.volatileKeys = []formatVolatileKey{{"time", "clock"}, {"request", "short_id"}, {"ref", "short_id"}}
	return []formatRecord{rec}
}

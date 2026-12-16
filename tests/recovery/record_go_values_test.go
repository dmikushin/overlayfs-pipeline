// SPDX-License-Identifier: GPL-2.0-or-later

// This test is overlaid onto package engine by record.sh. It records recovery
// fixtures without changing internal/engine, so the Go implementation remains
// the byte-for-byte oracle for the C++ recovery pass.
package engine

import (
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

func TestRecordRecoveryGoValues(t *testing.T) {
	out := os.Getenv("RECOVERY_GOLDEN")
	if out == "" {
		t.Fatal("RECOVERY_GOLDEN is required")
	}
	root := t.TempDir()
	cfg := &Config{State: filepath.Join(root, "state"), Projects: filepath.Join(root, "projects")}
	must := func(err error) { if err != nil { t.Fatal(err) } }
	must(os.MkdirAll(cfg.mountDir(), 0700))
	must(os.MkdirAll(filepath.Join(cfg.State, "leases"), 0700))
	must(os.Mkdir(filepath.Join(cfg.mountDir(), "dead"), 0700))
	must(os.Mkdir(filepath.Join(cfg.mountDir(), "live"), 0700))
	must(os.Mkdir(filepath.Join(cfg.mountDir(), "eisdir"), 0700))
	must(os.Mkdir(filepath.Join(cfg.State, "leases", "eisdir.lease"), 0700))
	must(os.MkdirAll(cfg.folderStateDir(), 0700))
	must(os.WriteFile(filepath.Join(cfg.folderStateDir(), "f1.json"), []byte("{}\n"), 0600))
	live := leasePath(cfg, "live")
	must(os.WriteFile(live, nil, 0600))
	fd, err := os.OpenFile(live, os.O_RDWR, 0600)
	must(err)
	must(unix.Flock(int(fd.Fd()), unix.LOCK_EX|unix.LOCK_NB))

	repo := filepath.Join(cfg.Projects, "one.git")
	must(os.MkdirAll(filepath.Join(repo, "refs", "heads"), 0700))
	for _, path := range []string{filepath.Join(repo, "HEAD.lock"), filepath.Join(repo, "refs", "heads", "main.lock")} {
		must(os.WriteFile(path, nil, 0600))
		past := time.Now().Add(-2 * time.Hour)
		must(os.Chtimes(path, past, past))
	}
	fresh := filepath.Join(repo, "fresh.lock")
	must(os.WriteFile(fresh, nil, 0600))
	oldTarget := filepath.Join(root, "old-target")
	must(os.WriteFile(oldTarget, nil, 0600))
	past := time.Now().Add(-2 * time.Hour)
	must(os.Chtimes(oldTarget, past, past))
	must(os.Symlink(oldTarget, filepath.Join(repo, "refs", "heads", "link.lock")))
	nested := filepath.Join(cfg.Projects, "p.modules", "lib", "sub.git", "refs", "heads", "m.lock")
	must(os.MkdirAll(filepath.Dir(nested), 0700))
	must(os.WriteFile(nested, nil, 0600))
	must(os.Chtimes(nested, past, past))

	oldLogger, oldAudit, oldStderr := logger, auditLogger, os.Stderr
	logRead, logWrite, err := os.Pipe()
	must(err)
	os.Stderr = logWrite
	logger = newLogger()
	auditLogger = logger
	defer func() { logger, auditLogger, os.Stderr = oldLogger, oldAudit, oldStderr; _ = logRead.Close(); _ = logWrite.Close(); _ = fd.Close() }()
	// These are the states a kill after purge-removing and after beginRelease
	// leaves. The pass's first and fourth steps must finish both journals.
	purged := filepath.Join(root, "purged")
	must(os.MkdirAll(purged, 0700))
	must(os.WriteFile(filepath.Join(purged, "left"), []byte("crash residue"), 0600))
	must(writePurgeJournal(cfg, "purge", []string{purged}))
	must(beginRelease(cfg, "released"))

	sweepMountPoints(cfg)
	sweepGitLocks(cfg)
	finishPurges(cfg)
	finishReleases(t.Context(), cfg)

	var result strings.Builder
	for _, name := range []string{"mnt/dead", "mnt/live", "mnt/eisdir", "projects/one.git/HEAD.lock", "projects/one.git/refs/heads/main.lock", "projects/one.git/refs/heads/link.lock", "projects/one.git/fresh.lock", "projects/p.modules/lib/sub.git/refs/heads/m.lock", "state/folders/f1.json", "purged", "state/purges/purge.json", "state/releases/released"} {
		path := filepath.Join(root, "state", name)
		if strings.HasPrefix(name, "projects/") || name == "purged" || strings.HasPrefix(name, "state/") { path = filepath.Join(root, name) }
		_, err := os.Lstat(path)
		result.WriteString(name + "=")
		if os.IsNotExist(err) { result.WriteString("gone\n") } else if err == nil { result.WriteString("kept\n") } else { t.Fatal(err) }
	}
	must(logWrite.Close())
	log, err := io.ReadAll(logRead)
	must(err)
	result.WriteString("log=")
	result.WriteString(strings.ReplaceAll(string(log), root, "<root>"))
	must(os.WriteFile(out, []byte(result.String()), 0600))
}

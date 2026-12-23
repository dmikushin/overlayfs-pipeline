package engine

// The format corpus: every file format the engine writes on disk, produced by
// the REAL writer functions and recorded as a golden, so a port in another
// language can be checked for byte-for-byte (or field-for-field) equality with
// what the Go engine writes today. R10: the port keeps every JSON field name
// and every file name; this corpus is that contract.
//
// Each case builds a disposable Config in t.TempDir(), calls the writer the
// production code calls, and records what landed on disk. The goldens are
// tests/formats/<name>.golden; tests/formats/README.md is the table of every
// case: its path, its writer, its encoding, its fields and its gaps.
//
// Record: FORMAT_CORPUS_UPDATE=1 go test -tags testhooks ./internal/engine -run FormatCorpus
// Check:  go test -tags testhooks ./internal/engine -run FormatCorpus -count=1
//
// VOLATILE VALUES. Some writers take values the engine gives no caller a way
// to choose: the clock (time.Now()), randomness (newID, the audit-append
// sequence), and the process (the pid, the machine's boot id, the case's temp
// directory). The bytes on disk that hold them are recorded with a placeholder
// in their place, and the golden's header names every placeholder and the
// value it replaced, so a reader sees the shape the port must produce without
// having to guess what the run's value was. The file the writer wrote is not
// modified; only the copy the golden holds.
//
// GAPS. What a case cannot drive deterministically is a row of the "Gaps"
// section of tests/formats/README.md, not a change to production code. The
// test reads that section and fails when it and the case list disagree.
//
// SNAPSHOT STORE TIMES. snapRec.created/updated are set by finishCreateLocked
// from time.Now(). There is no testhooks stamp for them (no ioAtomicFingerprint,
// no formatCorpusStoreStamp). Both builds record those two keys as
// <volatile:unixns>.

import (
	"bytes"
	"context"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// formatCorpusRoot is the placeholder for the case's temp directory.
const formatCorpusRoot = "/corpus"

// formatCorpusMountBase is the placeholder for cfg.foldersDir(), which in
// production is /run/<name>-folders (the unit's runtime directory).
const formatCorpusMountBase = "/mount-base"

// The case inputs' fixed times and stamps: values the cases hand to writers
// that take them from their caller. Normalization is by JSON key, so these
// stay in the golden even when they look like a clock or a hex run.
const (
	formatCorpusFixedTime    = "2026-12-08T10:00:00Z"
	formatCorpusFixedTimeOld = "2026-12-08T09:00:00Z"
	formatCorpusFixedNanos   = int64(202612081000000000)
	// formatCorpusBootUUID is the stand-in boot id of the boot-id case.
	formatCorpusBootUUID = "4f0b7c3e-0000-4000-8000-000000000000"
)

// formatCorpusCase is one case: its name (the golden's name), what it drives
// and the files it records.
type formatCorpusCase struct {
	name string
	// drives names the writer functions the case calls, file:line of each.
	drives string
	run    func(t *testing.T, cfg *Config) []formatRecord
}

// formatRecord is one recorded file.
type formatRecord struct {
	name string // <name>.golden
	what string // the path pattern the README's table shows
	file string // where the case found it
	// data: the bytes, for a file its writer's own end step removes before
	// the runner reads it (the up journal, endUpJournal); empty otherwise,
	// and then the runner reads FILE.
	data []byte
	// source is "real-writer" or "hand-built". Empty means real-writer.
	source string
	// volatileKeys are JSON keys the writer fills. Case-input keys are not
	// listed, so their values stay in the golden.
	volatileKeys []formatVolatileKey
	// volatileText is a whole-file rule for a non-JSON file the writer fills
	// ("random-line", "boot-id", "adopt-mark", "migration-line").
	volatileText string
}

// formatCorpusCases is every case, in record order.
func formatCorpusCases() []formatCorpusCase {
	return []formatCorpusCase{
		{name: "snapshot-metadata-empty",
			drives: "internal/engine/snapstore.go:363 saveMeta (via snapstore.go:209 openMeta)",
			run:    corpusSnapshotEmpty},
		{name: "snapshot-metadata",
			drives: "internal/engine/snapstore.go:363 saveMeta (via snapstore.go:425 Prepare, snapstore.go:519 Commit, snapstore.go:473 View)",
			run:    corpusSnapshotDoc},
		{name: "snapshot-metadata-txn",
			drives: "internal/engine/snapstore_txn.go:152 finishCreateLocked / :214 finishRemoveLocked (the document left by a kill before the transaction settles)",
			run:    corpusSnapshotTxn},
		{name: "overlay-versions",
			drives: "internal/engine/overlay_base.go:124 saveOverlayVersions",
			run:    corpusOverlayVersions},
		{name: "folder-record",
			drives: "internal/engine/folder.go:268 saveFolder",
			run:    corpusFolderRecords},
		{name: "folder-create-journal",
			drives: "internal/engine/folder.go:892 saveCreateJournal",
			run:    corpusFolderCreateJournal},
		{name: "folder-remove-journal",
			drives: "internal/engine/folder_shadow.go:687 removeFolder (the journal's write, before its first step)",
			run:    corpusFolderRemoveJournal},
		{name: "folder-rechain-journal",
			drives: "internal/engine/folder.go:1321 saveJournal",
			run:    corpusFolderRechainJournal},
		{name: "folder-restore-journal",
			drives: "internal/engine/folder_shadow.go:761 saveRestoreJournal",
			run:    corpusFolderRestoreJournal},
		{name: "project-state",
			drives: "internal/engine/project.go:490 saveState",
			run:    corpusProjectStates},
		{name: "purge-journal",
			drives: "internal/engine/journal.go:80 writePurgeJournal",
			run:    corpusPurgeJournal},
		{name: "up-journal",
			drives: "internal/engine/journal.go:166 beginUpJournal",
			run:    corpusUpJournal},
		{name: "release-journal",
			drives: "internal/engine/journal.go:351 beginRelease",
			run:    corpusReleaseJournal},
		{name: "store-id",
			drives: "internal/engine/storeloss.go:73 writeStoreID",
			run:    corpusStoreID},
		{name: "store-id-pending",
			drives: "internal/engine/storeloss.go:73 writeStoreID (its first write, before the store's)",
			run:    corpusStoreIDPending},
		{name: "boot-id",
			drives: "internal/engine/storeloss.go:270 resetBoot",
			run:    corpusBootID},
		{name: "admission-counter",
			drives: "internal/engine/publication.go:127 countAdmission",
			run:    corpusAdmissionCounter},
		{name: "audit-log",
			drives: "internal/engine/ops.go:82 setupLogging (the slog JSON handler and auditbound.go:306 dropNote)",
			run:    corpusAuditLog},
		{name: "store-losses",
			drives: "internal/engine/storeloss.go:166 appendLoss",
			run:    corpusStoreLosses},
		{name: "daemon-record",
			drives: "internal/engine/identity.go:200 writeDaemonRecord",
			run:    corpusDaemonRecord},
		{name: "format-version",
			drives: "internal/engine/identity.go:158 migrateState (writeAtomic of the format, when none is recorded)",
			run:    corpusFormatVersion},
		{name: "format-migrations",
			drives: "internal/engine/identity.go:169 journalFormat",
			run:    corpusFormatMigrations},
		{name: "restore-state",
			drives: "internal/engine/storeloss.go:513 persistRestore",
			run:    corpusRestoreState},
		{name: "runtime-state",
			drives: "internal/engine/storeloss.go:625 showRuntime",
			run:    corpusRuntimeState},
		{name: "up-marker",
			drives: "internal/engine/project.go:1028 upLockWithin",
			run:    corpusUpMarker},
		{name: "adopt-pending",
			drives: "internal/engine/storeloss.go:322 recoverStore (the adopt mark at :350)",
			run:    corpusAdoptPending},
		{name: "project-claim",
			drives: "internal/engine/git_source.go:782 claim",
			run:    corpusProjectClaim},
		{name: "publication-head",
			drives: "internal/engine/publication.go:503 publishHead",
			run:    corpusPublicationHead},
		{name: "space-view",
			drives: "internal/engine/spaceloop.go:617 publish",
			run:    corpusSpaceView},
		{name: "workspace-record",
			drives: "internal/engine/workspace.go:163 saveWorkspaceRecord",
			run:    corpusWorkspaceRecord},
		{name: "archive-journal",
			drives: "internal/engine/archive.go:206 beginArchive",
			run:    corpusArchiveJournal},
		{name: "audit-dropped",
			drives: "internal/engine/reserve.go:107 auditDrops.update",
			run:    corpusAuditDropped},
		{name: "argv-log",
			drives: "internal/engine/argv.go:104 argvSink.write (via setupLogging's redactingHandler)",
			run:    corpusArgvLog},
		{name: "git-repo",
			drives: "internal/engine/folder_repo.go:189 buildFolderRepo (HEAD, sanitizeFolderRepo's config and alternates, the upper .git file)",
			run:    corpusGitRepoFiles},
		{name: "folder-head",
			drives: "internal/engine/folder_agent.go:1062 deliverClientPack (writeAtomic of overlayfs-pipeline-folder-head)",
			run:    corpusFolderHead},
	}
}

// ---------------------------------------------------------------- the layout

// corpusConfig is the disposable layout: everything the writers touch (the
// store, the state, the view, the projects, the folder mount directory, the
// audit log and the control socket) is under BASE/<case>. It returns the
// Config and the case's directory (what the record rewrites to /corpus).
func corpusConfig(t *testing.T, base string) (*Config, string) {
	t.Helper()
	dir := filepath.Join(base, strings.NewReplacer("/", "_", " ", "_").Replace(t.Name()))
	if err := os.MkdirAll(dir, 0700); err != nil {
		t.Fatal(err)
	}
	cfg := &Config{
		Root:             filepath.Join(dir, "root"),
		State:            filepath.Join(dir, "state"),
		View:             filepath.Join(dir, "view"),
		Projects:         filepath.Join(dir, "projects"),
		Folders:          filepath.Join(dir, "folders"),
		LogFile:          filepath.Join(dir, "log", "audit.jsonl"),
		Control:          filepath.Join(dir, "run", "corpus", "control.sock"),
		MaintenanceEvery: 10,
		// Production refuses LogMaxBytes < 4096 and LogKeep < 1
		// (config.go). openRotatingPath rotates when the file is already
		// >= LogMaxBytes, so 0 rotates on every append and then deletes
		// path.1 (LogKeep+1), which is the record just written. These are
		// the flag defaults (config.go: 16 MiB, 4).
		LogMaxBytes:           16 << 20,
		LogKeep:               4,
		RequestTimeoutSeconds: 5,
	}
	for _, d := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects, cfg.Folders} {
		if err := os.MkdirAll(d, 0700); err != nil {
			t.Fatal(err)
		}
	}
	return cfg, dir
}

// corpusRec is what the writer left at PATH.
func corpusRec(t *testing.T, name, what, path string) formatRecord {
	t.Helper()
	if _, err := os.Stat(path); err != nil {
		t.Fatalf("%s: the writer left no file at %s: %v", name, path, err)
	}
	return formatRecord{name: name, what: what, file: path}
}

// ------------------------------------------------------------------ cases

func corpusSnapshotEmpty(t *testing.T, cfg *Config) []formatRecord {
	s, err := openMeta(cfg.Root)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	return []formatRecord{corpusRec(t, "snapshot-metadata-empty", "<root>/metadata.db", filepath.Join(cfg.Root, metaName))}
}

func corpusSnapshotDoc(t *testing.T, cfg *Config) []formatRecord {
	ctx := context.Background()
	s, err := openMeta(cfg.Root)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	if _, err := s.Prepare(ctx, "layer-a", ""); err != nil {
		t.Fatal(err)
	}
	if err := s.Commit(ctx, "base", "layer-a"); err != nil {
		t.Fatal(err)
	}
	if _, err := s.Prepare(ctx, "layer-b", "base"); err != nil {
		t.Fatal(err)
	}
	if err := s.Commit(ctx, "tip", "layer-b"); err != nil {
		t.Fatal(err)
	}
	if _, err := s.View(ctx, "pin", "tip"); err != nil {
		t.Fatal(err)
	}
	rec := corpusRec(t, "snapshot-metadata", "<root>/metadata.db", filepath.Join(cfg.Root, metaName))
	rec.volatileKeys = []formatVolatileKey{{"created", "unixns"}, {"updated", "unixns"}}
	return []formatRecord{rec}
}

// corpusSnapshotTxn records the transaction field: the document a killed
// create leaves (txn written, directory placed, publish document not yet
// written) and the one a killed remove leaves (the name dropped, txn naming
// the id whose directory the delete has not finished).
//
// The writer of that state is the kill point, not a function a test can call
// and wait for: BUILD_SNAPSHOTTER_TEST_KILL_AT=atomic-temp:<base> SIGKILLs
// this process inside writeAtomic (ops.go:392) before the document is
// renamed into place, leaving the previous document. So the case builds the
// document with the same struct the writer marshals (txnRec, identical to
// snapstore.go:183/246 construction) and writes it with saveMeta, the
// writer's own marshaling and atomic replace. This is the one record the
// corpus builds in the test rather than in the writer; the README's Gaps says
// so.
func corpusSnapshotTxn(t *testing.T, cfg *Config) []formatRecord {
	ctx := context.Background()
	s, err := openMeta(cfg.Root)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	if _, err := s.Prepare(ctx, "layer-a", ""); err != nil {
		t.Fatal(err)
	}
	if err := s.Commit(ctx, "base", "layer-a"); err != nil {
		t.Fatal(err)
	}
	// The settled document, then the in-flight create of id 2 (the next
	// allocID would take) named by txn, as finishCreateLocked's saveMeta at
	// snapstore_txn.go:184 leaves it before placeSnapshotDir.
	doc, err := s.readDocLocked()
	if err != nil {
		t.Fatal(err)
	}
	if doc.Next != 1 {
		t.Fatalf("the settled document's next is %d, the case expects 1 (allocID raises it when the create takes its id)", doc.Next)
	}
	doc.Next = 2
	// A separate copy of the settled document for each: saveMeta sets the
	// receiver's version and marshals it, and both records must show the
	// settled snapshots beside their txn.
	settled := copyMetaDoc(doc)
	create := copyMetaDoc(doc)
	create.Txn = &txnRec{Op: "create", ID: "2", Name: "doomed", Parent: "base", Kind: "active"}
	if err := s.saveMeta(create); err != nil {
		t.Fatal(err)
	}
	rec := corpusRec(t, "snapshot-metadata-txn", "<root>/metadata.db", filepath.Join(cfg.Root, metaName))
	rec.volatileKeys = []formatVolatileKey{{"created", "unixns"}, {"updated", "unixns"}}
	rec.source = "hand-built"
	// carry the bytes now: the runner reads a record's file after the case
	// returned, and this file holds the remove document by then.
	rec.data = recData(t, rec.file)
	// The in-flight remove: the name is gone from snaps, txn names its id.
	remove := copyMetaDoc(settled)
	remove.Snaps = nil
	remove.Txn = &txnRec{Op: "remove", ID: "1"}
	if err := s.saveMeta(remove); err != nil {
		t.Fatal(err)
	}
	removeRec := corpusRec(t, "snapshot-metadata-txn-remove", "<root>/metadata.db", filepath.Join(cfg.Root, metaName))
	removeRec.volatileKeys = []formatVolatileKey{{"created", "unixns"}, {"updated", "unixns"}}
	removeRec.source = "hand-built"
	removeRec.data = recData(t, removeRec.file)
	return []formatRecord{rec, removeRec}
}

// recData is the bytes of PATH now, for a record whose file a later step of
// the case replaces or removes.
func recData(t *testing.T, path string) []byte {
	t.Helper()
	data, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	return data
}

// copyMetaDoc is a deep copy of a metaDoc: the snaps slice and the txn are
// copied, so a case can change one copy without changing another.
func copyMetaDoc(d *metaDoc) *metaDoc {
	out := *d
	out.Snaps = append([]snapRec(nil), d.Snaps...)
	if d.Txn != nil {
		txn := *d.Txn
		out.Txn = &txn
	}
	return &out
}

func corpusOverlayVersions(t *testing.T, cfg *Config) []formatRecord {
	v := &overlayVersions{Versions: []overlayVersion{
		{N: 1, Key: "demo.1.dir-1", SHA256: strings.Repeat("a1", 32), Bytes: 4096},
		{N: 2, Key: "demo.1.dir-2", SHA256: strings.Repeat("b2", 32), Bytes: 8192},
	}}
	if err := saveOverlayVersions(cfg, "demo", v); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "overlay-versions", "<projects>/<name>.overlay/versions.json", overlayVersionsPath(cfg, "demo"))}
}

// corpusFullFolder is a folder record with every optional part set: the
// record shows the required fields and the optional ones at once.
func corpusFullFolder(cfg *Config) *folderRecord {
	parent := filepath.Join(cfg.foldersDir(), "fj")
	priv := filepath.Join(cfg.Projects, "private", "demo")
	return &folderRecord{
		ID: "fj", Project: "demo", OwnerUID: 1000, OwnerGID: 1000,
		Generation:      "demo.1.git-0f1e2d3c",
		Lowers:          []string{"demo.1.git-base", "demo.1.git-mid"},
		View:            "folder-fj-3",
		Views:           3,
		Mount:           filepath.Join(parent, "tree"),
		Parent:          parent,
		PathInContainer: "/workspace",
		Store:           filepath.Join(cfg.Root, "folders", "fj"),
		MaxUpperBytes:   1 << 30,
		TrashMaxBytes:   1 << 28,
		Created:         formatCorpusFixedTime,
		BuildDirs:       []string{"build", "out"},
		IgnoredWork:     []string{"*.key"},
		Pending:         &folderPending{Op: "rechain", Paths: []string{"a.go"}, Base: "0f1e2d3c", OldBase: "0b0c0d0e", NewLowers: []string{"demo.1.git-xyz"}},
		Lost:            &folderLost{At: formatCorpusFixedTimeOld, Reason: "the store's upper is gone", Store: "/store/root/folders/fj"},
		Restored:        &folderRestored{At: "2026-12-08T09:05:00Z", Shadow: "999", ShadowTaken: "2026-12-08T08:00:00Z", OldBase: "0b0c0d0e", Base: "0f1e2d3c", Head: "0f1e2d3c", Written: 2, Conflicts: []string{"b.go"}, Kept: []string{"x"}, Lost: []string{"y"}},
		Lease:           &folderLease{PID: 42, Start: 1000, UID: 1000, Label: "agent", At: "2026-12-08T10:01:00Z", Renewed: formatCorpusFixedNanos},
		Git: &folderGit{
			Base: "0f1e2d3c", GenCommit: "0f1e2d3c", Head: "0f1e2d3c",
			Materialized: []string{"c.go"},
			Conflicts:    []string{"b.go"},
			SentObjects:  filepath.Join(cfg.Root, "folders", "fj", "sent.git"),
			Repo:         filepath.Join(priv, "folders", "fj.git"),
			RepoParent:   filepath.Join(parent, "fj.repo"),
			RepoMount:    filepath.Join(parent, "fj.repo", "fj.git"),
			EmptyHooks:   filepath.Join(priv, "empty-hooks"),
			Canonical:    filepath.Join(cfg.Projects, "demo.git"),
			Rechains:     1,
			Cleaned:      &folderCleaned{Base: "0f1e2d3c", Files: 3, Bytes: 4096},
			Shadow: &folderShadow{Commit: "555", Taken: "2026-12-08T10:02:00Z", Checked: "2026-12-08T10:03:00Z",
				Stamp: formatCorpusFixedNanos, Clean: true, IgnoredWork: []string{"*.key"}, GitWork: []string{"stash"}, GitState: "666", Bytes: 512},
			ShadowRefused:  &folderShadowRefused{At: "2026-12-08T10:04:00Z", Bytes: 1 << 30, Cap: 1 << 30, Reason: "cap"},
			Waiting:        &folderWaiting{At: "2026-12-08T10:05:00Z", Reason: "missing objects", Stamp: formatCorpusFixedNanos, Base: "0f1e2d3c"},
			WaitingRechain: &folderWaiting{At: "2026-12-08T10:06:00Z", Reason: "missing objects", Base: "0f1e2d3c"},
		},
	}
}

func corpusFolderRecords(t *testing.T, cfg *Config) []formatRecord {
	full := corpusFullFolder(cfg)
	if err := saveFolder(cfg, full); err != nil {
		t.Fatal(err)
	}
	// The minimal record: the same writer, no optional part set, so the
	// golden shows which fields omitempty drops.
	minimal := &folderRecord{ID: "fk", Project: "demo", OwnerUID: 1000, OwnerGID: 1000,
		Generation: "demo.1.dir-1", Lowers: []string{"demo.1.dir-1"}, View: "folder-fk-1", Views: 1,
		Mount: filepath.Join(cfg.foldersDir(), "fk", "tree"), Parent: filepath.Join(cfg.foldersDir(), "fk"),
		PathInContainer: "/src", Store: filepath.Join(cfg.Root, "folders", "fk"), Created: formatCorpusFixedTime,
		Git: &folderGit{Base: "0f1e2d3c", GenCommit: "0f1e2d3c", Head: "0f1e2d3c"}}
	if err := saveFolder(cfg, minimal); err != nil {
		t.Fatal(err)
	}
	// An overlay folder's record: its snapshot, the last failure and the
	// pending operation's directory.
	overlay := &folderRecord{ID: "fo", Project: "demo", OwnerUID: 1000, OwnerGID: 1000, Kind: overlayKindName,
		Generation: "demo.1.dir-1", Lowers: []string{"demo.1.dir-1"}, View: "folder-fo-1", Views: 1,
		Mount: filepath.Join(cfg.foldersDir(), "fo", "tree"), Parent: filepath.Join(cfg.foldersDir(), "fo"),
		PathInContainer: "/src", Store: filepath.Join(cfg.Root, "folders", "fo"), MaxUpperBytes: 1 << 30, Created: formatCorpusFixedTime,
		Pending: &folderPending{Op: "snapshot", Dir: filepath.Join(cfg.Projects, "private", "demo", "snapshots", "fo", "4")},
		Snapshot: &overlaySnapshot{Dir: filepath.Join(cfg.Projects, "private", "demo", "snapshots", "fo", "3"), Taken: "2026-12-08T10:02:00.123456789Z",
			State: strings.Repeat("a1", 32), Entries: 7, CopiedBytes: 1 << 40, ReflinkedBytes: 4096, PausedUS: 1500, MappedFlushed: true, Sockets: []string{"run/s"}},
		SnapshotError: &overlaySnapshotError{At: "2026-12-08T10:03:00Z", Reason: "folder fo: its daemon could not snapshot the upper: <why> & \"where\""}}
	if err := saveFolder(cfg, overlay); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{
		corpusRec(t, "folder-record", "<state>/folders/<id>.json", folderRecordPath(cfg, "fj")),
		corpusRec(t, "folder-record-minimal", "<state>/folders/<id>.json", folderRecordPath(cfg, "fk")),
		corpusRec(t, "folder-record-overlay", "<state>/folders/<id>.json", folderRecordPath(cfg, "fo")),
	}
}

// corpusMkdirState: create's and remove's own first step before a folder
// journal (folder.go:696, :269 wrap their journal writes).
func corpusMkdirState(t *testing.T, cfg *Config) {
	t.Helper()
	if err := os.MkdirAll(cfg.folderStateDir(), 0700); err != nil {
		t.Fatal(err)
	}
}

func corpusFolderCreateJournal(t *testing.T, cfg *Config) []formatRecord {
	corpusMkdirState(t, cfg)
	r := corpusFullFolder(cfg)
	// The create's journal is the record as planned: no pending operation yet.
	r.Pending = nil
	if err := saveCreateJournal(cfg, r); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "folder-create-journal", "<state>/folders/<id>.create", folderCreatePath(cfg, "fj"))}
}

func corpusFolderRemoveJournal(t *testing.T, cfg *Config) []formatRecord {
	// removeFolder writes the journal, then folderJob. A cancelled context
	// makes folderJob return before it starts a unit (folder.go), so the
	// journal on disk is the real writer's and nothing is mounted.
	corpusMkdirState(t, cfg)
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	r := corpusFullFolder(cfg)
	err := removeFolder(ctx, cfg, r)
	if err == nil {
		t.Fatal("removeFolder returned nil on a cancelled context; folderJob should have stopped before the unit")
	}
	if _, statErr := os.Stat(folderRemovePath(cfg, r.ID)); statErr != nil {
		t.Fatalf("removeFolder did not leave its journal: %v (removeFolder: %v)", statErr, err)
	}
	return []formatRecord{corpusRec(t, "folder-remove-journal", "<state>/folders/<id>.remove", folderRemovePath(cfg, "fj"))}
}

func corpusFolderRechainJournal(t *testing.T, cfg *Config) []formatRecord {
	corpusMkdirState(t, cfg)
	if err := saveJournal(cfg, "fj", &folderJournal{
		Base: "0f1e2d3c", OldBase: "0b0c0d0e", Generation: "demo.1.git-0f1e2d3c",
		View: "folder-fj-4", OldView: "folder-fj-3",
		Lowers:  []string{"demo.1.git-0f1e2d3c", "demo.1.git-mid"},
		Started: formatCorpusFixedTime,
	}); err != nil {
		t.Fatal(err)
	}
	// The omitempty set: lowers absent.
	if err := saveJournal(cfg, "fk", &folderJournal{Base: "0f1e2d3c", OldBase: "0b0c0d0e", Generation: "demo.1.git-0f1e2d3c",
		View: "folder-fk-2", OldView: "folder-fk-1", Started: formatCorpusFixedTime}); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{
		corpusRec(t, "folder-rechain-journal", "<state>/folders/<id>.rechain", folderJournalPath(cfg, "fj")),
		corpusRec(t, "folder-rechain-journal-minimal", "<state>/folders/<id>.rechain", folderJournalPath(cfg, "fk")),
	}
}

func corpusFolderRestoreJournal(t *testing.T, cfg *Config) []formatRecord {
	corpusMkdirState(t, cfg)
	// Written before the restore: why, nothing restored yet.
	if err := saveRestoreJournal(cfg, "fj", &restoreJournal{Why: "/store/root/folders/fj"}); err != nil {
		t.Fatal(err)
	}
	// Written after it: what it kept and lost.
	restored := corpusFullFolder(cfg).Restored
	if err := saveRestoreJournal(cfg, "fk", &restoreJournal{Why: "/store/root/folders/fk", Restored: restored}); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{
		corpusRec(t, "folder-restore-journal", "<state>/folders/<id>.restore", folderRestorePath(cfg, "fj")),
		corpusRec(t, "folder-restore-journal-restored", "<state>/folders/<id>.restore", folderRestorePath(cfg, "fk")),
	}
}

func corpusProjectStates(t *testing.T, cfg *Config) []formatRecord {
	p := &project{name: "demo", cfg: cfg}
	p.state = projectState{File: "project: demo\nversion: 1\npath: /srv/demo\n", Epoch: 3, Down: false, Owner: 1000, Kind: overlayKindName}
	if err := p.saveState(); err != nil {
		t.Fatal(err)
	}
	// The omitempty set: no owner, no kind, down.
	q := &project{name: "old", cfg: cfg}
	q.state = projectState{File: "project: old\nversion: 1\n", Epoch: 1, Down: true}
	if err := q.saveState(); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{
		corpusRec(t, "project-state", "<projects>/<name>.json", p.recordPath()),
		corpusRec(t, "project-state-minimal", "<projects>/<name>.json", q.recordPath()),
	}
}

func corpusPurgeJournal(t *testing.T, cfg *Config) []formatRecord {
	paths := []string{filepath.Join(cfg.Projects, "demo.git"), filepath.Join(cfg.State, "ups", "demo.json")}
	if err := writePurgeJournal(cfg, "demo", paths); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "purge-journal", "<state>/purges/<name>.json", purgeJournalPath(cfg, "demo"))}
}

func corpusUpJournal(t *testing.T, cfg *Config) []formatRecord {
	// beginUpJournal's own directory is cfg.State (journal.go:167 creates
	// ups/ under it); up's state exists before the journal.
	if err := os.MkdirAll(cfg.State, 0700); err != nil {
		t.Fatal(err)
	}
	file, err := beginUpJournal(cfg, "demo")
	if err != nil {
		t.Fatal(err)
	}
	rec := corpusRec(t, "up-journal", "<state>/ups/<name>.json", upJournalPath(cfg, "demo"))
	rec.volatileKeys = []formatVolatileKey{{"pid", "pid"}}
	// endUpJournal removes the journal, so its bytes are read one last time
	// into the record's holder before the end (formatRecord carries bytes).
	rec.data = recData(t, rec.file)
	endUpJournal(file)
	return []formatRecord{rec}
}

func corpusReleaseJournal(t *testing.T, cfg *Config) []formatRecord {
	if err := beginRelease(cfg, "demo"); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "release-journal", "<state>/releases/<name>", releaseJournalPath(cfg, "demo"))}
}

// corpusStoreID drives writeStoreID. newID() chooses the id; the golden
// keeps the line shape, not that run's hex.
func corpusStoreID(t *testing.T, cfg *Config) []formatRecord {
	if err := writeStoreID(cfg); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(pendingIDPath(cfg)); err == nil {
		t.Fatal("writeStoreID left store-id.pending; a finished write removes it")
	}
	store := corpusRec(t, "store-id", "<root>/.store-id", storeIDPath(cfg))
	recorded := corpusRec(t, "store-id-recorded", "<state>/store-id", recordedIDPath(cfg))
	store.volatileText, recorded.volatileText = "random-line", "random-line"
	return []formatRecord{store, recorded}
}

// corpusStoreIDPending interrupts writeStoreID at killPoint storeid-pending.
// killPoint is a no-op without -tags testhooks, so that build skips: the
// golden is a Gaps row there, and the tagged build records the file the
// real writer left.
func corpusStoreIDPending(t *testing.T, cfg *Config) []formatRecord {
	if !testHooksBuilt {
		t.Skip("killPoint is a no-op without -tags testhooks; writeStoreID removes the pending file before it returns")
	}
	cmd := exec.Command(os.Args[0], "-test.run=^TestFormatCorpusStoreIDKill$", "-test.count=1")
	cmd.Env = append(os.Environ(),
		"FORMAT_CORPUS_KILL_CHILD=1",
		"BUILD_SNAPSHOTTER_TEST_KILL_AT=storeid-pending",
		"FORMAT_CORPUS_KILL_ROOT="+cfg.Root,
		"FORMAT_CORPUS_KILL_STATE="+cfg.State,
	)
	out, err := cmd.CombinedOutput()
	if _, statErr := os.Stat(pendingIDPath(cfg)); statErr != nil {
		t.Fatalf("writeStoreID did not leave store-id.pending (child: %v): %s", err, out)
	}
	if _, statErr := os.Stat(storeIDPath(cfg)); statErr == nil {
		t.Fatalf("store id was written; killPoint did not stop writeStoreID after the pending write: %s", out)
	}
	rec := corpusRec(t, "store-id-pending", "<state>/store-id.pending", pendingIDPath(cfg))
	rec.volatileText = "random-line"
	return []formatRecord{rec}
}

// corpusBootID drives resetBoot. Under -tags testhooks, BUILD_SNAPSHOTTER_TEST_BOOT_ID
// is what currentBootID returns (storeloss.go). A release build reads
// /proc/sys/kernel/random/boot_id. Neither writes a "corpus-boot-" prefix.
// The golden keeps the line shape; the testhooks build also checks the raw bytes.
func corpusBootID(t *testing.T, cfg *Config) []formatRecord {
	if testHooksBuilt {
		t.Setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", formatCorpusBootUUID)
	}
	if err := resetBoot(cfg); err != nil {
		t.Fatal(err)
	}
	raw := recData(t, bootIDPath(cfg))
	if testHooksBuilt && string(raw) != formatCorpusBootUUID+"\n" {
		t.Fatalf("resetBoot wrote %q, currentBootID should have returned the hook %q", raw, formatCorpusBootUUID)
	}
	rec := corpusRec(t, "boot-id", "<state>/boot-id", bootIDPath(cfg))
	rec.volatileText = "boot-id"
	return []formatRecord{rec}
}

// corpusAdmissionCounter records the counter after every admission of one
// cycle: the writer is countAdmission itself (lock, read, reset, write). With
// MaintenanceEvery = 10 the file holds 1 after the first admission and 0
// after the tenth (the reset), which is every value the writer puts there.
func corpusAdmissionCounter(t *testing.T, cfg *Config) []formatRecord {
	var out []formatRecord
	for i := 1; i <= cfg.MaintenanceEvery; i++ {
		if _, err := countAdmission(cfg); err != nil {
			t.Fatal(err)
		}
		path := filepath.Join(cfg.State, "admissions")
		// the bytes now: a later admission replaces the file, and the runner
		// reads a record's file only after the case returned.
		out = append(out, formatRecord{name: fmt.Sprintf("admission-counter-after-%d", i), what: "<state>/admissions", file: path, data: recData(t, path)})
	}
	return out
}

// corpusAuditLog drives setupLogging's JSON handler (and the audit-append
// helper it appends through) with fixed records covering the value shapes the
// engine writes: strings, ints, int64, bool, time.Duration, error, string
// slices (the redacted argv) and the drop note.
func corpusAuditLog(t *testing.T, cfg *Config) []formatRecord {
	prevLogger, prevAudit := logger, auditLogger
	defer func() { logger, auditLogger = prevLogger, prevAudit }()
	if cfg.RequestTimeoutSeconds == 0 {
		cfg.RequestTimeoutSeconds = 5
	}
	closer := setupLogging(cfg, "corpus")
	// The records of one run: no other line of the process's own output
	// reaches clientStderr's queue (the writer goroutine has already written
	// its lines to the real stderr, and it is not closed here);
	// setupLogging's own "request ... (explain: ...)" line arrived before
	// this point and is not part of the run. So this is exactly the run's set.

	// The drop note a sink with lost records writes before its next record:
	// fillReserve allocates the counter's block, its update records the 3 lost
	// records, and the note is dropNote's line with that count. Nothing is
	// logged before this: a record logged ahead of it would let the sink's
	// goroutine drain first and append the note after that record.
	fillReserve(cfg)
	drops := auditDrops{filepath.Join(reserveDir(cfg), reserveCounter)}
	if _, err := drops.update(func(int) int { return 3 }); err != nil {
		t.Fatalf("the drop counter: %v", err)
	}
	logger.Info("folder created", "folder", "fj", "project", "demo", "lowers", 2, "bytes", int64(4096), "clean", true)
	logger.Warn("refused", "error", fmt.Errorf("project demo: lock busy"), "waited", 1500*time.Millisecond, "ratio", 0.25)
	auditLogger.Info("folder created (the audit only)", "folder", "fj", "argv", []string{"workspace", "--token", "s3cret"})
	// The close waits for the sink's last append. flushClient() is NOT called:
	// it flushes clientStderr, whose flush may be called only once per process
	// (asyncWriter.flush closes its queue), and this test shares the process
	// with every other test.
	flushAudit()
	if err := closer.Close(); err != nil {
		t.Fatal(err)
	}
	logged := recData(t, cfg.LogFile)
	for _, want := range []string{
		`"msg":"folder created"`,
		`"msg":"refused"`,
		`"msg":"folder created (the audit only)"`,
		`"msg":"audit records dropped"`,
		`"level":"INFO"`,
		`"level":"WARN"`,
		`"invocation":`,
		`"request":`,
		`"argv":`,
	} {
		if !bytes.Contains(logged, []byte(want)) {
			t.Fatalf("audit log missing %s; openRotatingPath dropped a record (LogMaxBytes=%d LogKeep=%d):\n%s", want, cfg.LogMaxBytes, cfg.LogKeep, logged)
		}
	}
	if bytes.Contains(logged, []byte("s3cret")) {
		t.Fatalf("audit log holds the argv secret; redactingHandler should have replaced it:\n%s", logged)
	}
	rec := corpusRec(t, "audit-log", "<log_file> (config log_file, under <log_dir>)", cfg.LogFile)
	rec.volatileKeys = []formatVolatileKey{{"time", "clock"}, {"pid", "pid"}, {"invocation", "short_id"}, {"request", "short_id"}, {"ref", "short_id"}}
	return []formatRecord{rec}
}

// corpusStoreLosses: appendLoss's lines (the store-loss journal), including a
// record older than the last one (its own time kept as observed_time).
func corpusStoreLosses(t *testing.T, cfg *Config) []formatRecord {
	recs := []lossRecord{
		{Time: formatCorpusFixedTime, Cause: lossMismatch, RecordedID: strings.Repeat("11", 16), StoreID: strings.Repeat("22", 16),
			Projects: []string{"demo", "other"}},
		{Time: formatCorpusFixedTimeOld, Cause: lossAdopted, RecordedID: "", StoreID: strings.Repeat("33", 16),
			Projects: []string{}, Adoption: "adopt-1"},
	}
	for _, rec := range recs {
		if err := appendLoss(cfg, rec); err != nil {
			t.Fatal(err)
		}
	}
	return []formatRecord{corpusRec(t, "store-losses", "<state>/store-losses.jsonl", lossJournalPath(cfg))}
}

// ---------------------------------------------------------------- recording

// formatGoldensDir is where the goldens live.
func formatGoldensDir() string { return filepath.Join("..", "..", "tests", "formats") }

// formatCorpusNormalize rewrites DATA for the record: the temp directory and
// the mount directory first, then only the JSON keys and the whole-file rule
// this record names. A value the case passed in is not in that set, so it
// stays byte for byte (a sha256, a fixed timestamp, a lease pid).
func formatCorpusNormalize(data []byte, tmp, mountBase string, rec formatRecord) []byte {
	out := string(data)
	if tmp != "" {
		out = strings.ReplaceAll(out, strings.TrimSpace(tmp), formatCorpusRoot)
	}
	if mountBase != "" {
		out = strings.ReplaceAll(out, strings.TrimSpace(mountBase), formatCorpusMountBase)
	}
	out = string(replaceVolatileKeys([]byte(out), rec.volatileKeys))
	out = applyVolatileText(out, rec.volatileText)
	return []byte(out)
}

// formatCorpusGolden is the golden's bytes: a header of '#' comment lines
// naming the case, the writer and every placeholder, then the recorded bytes.
func formatCorpusGolden(c formatCorpusCase, rec formatRecord, data []byte) []byte {
	var sb strings.Builder
	fmt.Fprintf(&sb, "# golden %s.golden\n", rec.name)
	fmt.Fprintf(&sb, "# path %s\n", rec.what)
	fmt.Fprintf(&sb, "# writer %s\n", c.drives)
	source := rec.source
	if source == "" {
		source = "real-writer"
	}
	fmt.Fprintf(&sb, "# source %s\n", source)
	sb.WriteString("# placeholders below are only writer-filled fields; a case input is not rewritten\n")
	for _, line := range formatCorpusRuleLines(rec) {
		sb.WriteString(line)
		sb.WriteByte('\n')
	}
	sb.WriteString("# the engine wrote no other byte than these lines' content below\n")
	sb.Write(data)
	return []byte(sb.String())
}

// formatCorpusReadmeGaps reads the golden names the README's Gaps section
// lists (a line "<name>.golden: ..."), so the test can check both directions.
func formatCorpusReadmeGaps(t *testing.T) map[string]bool {
	t.Helper()
	data, err := os.ReadFile(filepath.Join(formatGoldensDir(), "README.md"))
	if err != nil {
		if os.Getenv("FORMAT_CORPUS_UPDATE") == "1" {
			return map[string]bool{} // recording the first time; the check below is skipped with it
		}
		t.Fatalf("the corpus README is missing: %v", err)
	}
	gaps := map[string]bool{}
	in := false
	for _, line := range strings.Split(string(data), "\n") {
		if strings.HasPrefix(line, "## ") {
			in = strings.HasPrefix(line, "## Gaps")
			continue
		}
		if !in {
			continue
		}
		if i := strings.Index(line, ".golden:"); i > 0 {
			name := line[:i]
			if j := strings.LastIndexAny(name, " \t|"); j >= 0 {
				name = strings.TrimSpace(name[j+1:])
			}
			gaps[name] = true
		}
	}
	return gaps
}

func TestFormatCorpus(tt *testing.T) {
	update := os.Getenv("FORMAT_CORPUS_UPDATE") == "1"
	dir := formatGoldensDir()
	readmeGaps := formatCorpusReadmeGaps(tt)
	produced := map[string]bool{}
	for _, c := range formatCorpusCases() {
		c := c
		// A TempDir of its own per case: it lives until the case ends, so the
		// records are still there when they are read back and a failing case
		// leaves its files for the reader of the failure.
		tt.Run(c.name, func(t *testing.T) {
			cfg, tmpRoot := corpusConfig(t, t.TempDir())
			records := c.run(t, cfg)
			mountBase := cfg.foldersDir()
			for _, rec := range records {
				produced[rec.name] = true
				data := rec.data
				if data == nil {
					var err error
					data, err = os.ReadFile(rec.file)
					if err != nil {
						t.Fatalf("%s: %v", rec.name, err)
					}
				}
				golden := filepath.Join(dir, rec.name+".golden")
				if rec.source == "" {
					rec.source = "real-writer"
				}
				want := formatCorpusGolden(c, rec, formatCorpusNormalize(data, tmpRoot, mountBase, rec))
				if update {
					if err := os.MkdirAll(dir, 0755); err != nil {
						t.Fatal(err)
					}
					if err := os.WriteFile(golden, want, 0644); err != nil {
						t.Fatal(err)
					}
					continue
				}
				got, err := os.ReadFile(golden)
				if err != nil {
					t.Fatalf("no golden %s; record it with FORMAT_CORPUS_UPDATE=1: %v", golden, err)
				}
				// The file is compared whole, header included: an edited
				// source line or an edited placeholder rule fails here, and
				// the body is the writer's bytes with only this record's
				// volatile keys replaced.
				if !bytes.Equal(got, want) {
					t.Errorf("%s does not match tests/formats/%s.golden: %s", rec.name, rec.name, firstLineDifference(want, got))
				}
			}
		})
	}
	if update {
		return
	}
	// Every golden is produced by this run, or is a row of the README's Gaps
	// section (the section's other job: say what a case cannot drive, which a
	// case may do and still check the writer's format).
	entries, err := os.ReadDir(dir)
	if err != nil {
		tt.Fatalf("the corpus directory is missing: %v", err)
	}
	for _, e := range entries {
		name, ok := strings.CutSuffix(e.Name(), ".golden")
		if !ok {
			continue
		}
		if !produced[name] && !readmeGaps[name] {
			tt.Errorf("tests/formats/%s has no case in formatCorpusCases and is not a row of the README's Gaps section", e.Name())
		}
		// A case may be listed beside its gap: the Gaps section says what the
		// case cannot drive, and the case still checks the writer's format.
	}
}

// firstLineDifference names the first byte at which two records differ, with
// the bytes around it, for a failure message that fits a terminal.
func firstLineDifference(a, b []byte) string {
	i := 0
	for i < len(a) && i < len(b) && a[i] == b[i] {
		i++
	}
	if i == len(a) && i == len(b) {
		return ""
	}
	window := func(s []byte) string {
		lo, hi := i-40, i+40
		if lo < 0 {
			lo = 0
		}
		if hi > len(s) {
			hi = len(s)
		}
		return string(s[lo:hi])
	}
	return fmt.Sprintf("byte %d: want %q, got %q", i, window(a), window(b))
}

// TestFormatCorpusNormalizeRules proves each rule on a literal sample, so a
// rule that stops matching (a changed regexp) is a failure here, not a silent
// loss of normalization in a golden.
func TestFormatCorpusNormalizeRules(t *testing.T) {
	sha := strings.Repeat("a1", 32)
	fixed := formatCorpusFixedTime
	// No volatile keys: a case-input sha256 and a case-input clock stay.
	in := `{"sha256":"` + sha + `","created":"` + fixed + `","pid":42}`
	got := string(formatCorpusNormalize([]byte(in), "", "", formatRecord{}))
	if got != in {
		t.Fatalf("case inputs were rewritten: %s", got)
	}
	rec := formatRecord{volatileKeys: []formatVolatileKey{{"time", "clock"}, {"created", "unixns"}, {"pid", "pid"}, {"invocation", "short_id"}, {"ref", "random"}}}
	cases := []struct{ in, want string }{
		{`{"time":"2026-12-08T10:00:00.123456789Z","created":"` + fixed + `"}`, `{"time":"<volatile:clock>","created":"` + fixed + `"}`},
		{`{"time":"2026-12-08T11:00:00+01:00"}`, `{"time":"<volatile:clock_offset>"}`},
		{`{"created":1796720460123456789,"stamp":202612081000000000}`, `{"created":<volatile:unixns>,"stamp":202612081000000000}`},
		{`{"invocation":"0123456789ab","label":"0123456789ab"}`, `{"invocation":"<volatile:short_id>","label":"0123456789ab"}`},
		{`{"ref":"0123456789abcdef0123456789abcdef","sha256":"` + sha + `"}`, `{"ref":"<volatile:random>","sha256":"` + sha + `"}`},
		{`{"pid":4242,"lease_pid":42}`, `{"pid":<volatile:pid>,"lease_pid":42}`},
		{`/tmp/TestFormatCorpus123/x`, `/corpus/x`},
	}
	for _, c := range cases {
		got := string(formatCorpusNormalize([]byte(c.in), "/tmp/TestFormatCorpus123", "/tmp/TestFormatCorpus123/folders", rec))
		if got != c.want {
			t.Errorf("normalize(%q) = %q, want %q", c.in, got, c.want)
		}
	}
	boot := formatCorpusNormalize([]byte(formatCorpusBootUUID+"\n"), "", "", formatRecord{volatileText: "boot-id"})
	if string(boot) != "<volatile:boot_id>\n" {
		t.Fatalf("boot-id rule: %q", boot)
	}
}

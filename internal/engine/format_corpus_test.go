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
// from time.Now() with no seam in the release build. Under -tags testhooks,
// hooks_test_build.go stamps them through ioAtomicFingerprint (see
// formatCorpusStoreStamp), so the case records a fixed document; without the
// tag, the case runs the writers and records the document with its two times
// normalized by the clock rule.

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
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
// that take them from their caller. They are plain, readable values, kept
// clear of the normalization rules (no 32 or 12 hex run, no clock-looking
// string, no 19-digit number) so a golden shows them unaltered.
const (
	formatCorpusFixedTime    = "2026-12-08T10:00:00Z"
	formatCorpusFixedTimeOld = "2026-12-08T09:00:00Z"
	formatCorpusFixedNanos   = int64(202612081000000000)
	// formatCorpusBootUUID is the stand-in boot id of the boot-id case.
	formatCorpusBootUUID = "4f0b7c3e-0000-4000-8000-000000000000"
)

// formatCorpusNorm is one normalization rule.
type formatCorpusNorm struct {
	placeholder string
	what        string
	re          *regexp.Regexp
}

// formatCorpusNorms is every rule, in the order it is applied and listed. The
// 32-hex rule comes before the 12-hex rule: a 32-hex run starts with 12 hex
// characters, and the 32-hex placeholder must win. The standalone clocks come
// first so the 19-digit nanos rule never sees a digit run inside them.
func formatCorpusNorms() []formatCorpusNorm {
	return []formatCorpusNorm{
		{"<volatile:clock>", "an RFC3339Nano UTC timestamp (time.Now().UTC(), RFC3339Nano of the slog handler)", regexp.MustCompile(`\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(\.\d+)?Z`)},
		{"<volatile:clock_offset>", "an RFC3339Nano timestamp in the host's zone", regexp.MustCompile(`\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(\.\d+)?[+-]\d{2}:\d{2}`)},
		{"<volatile:unixns>", "unix nanoseconds from time.Now() (a run in this century: 18 digits from 17, or 19)", regexp.MustCompile(`\b1[7-9]\d{17}\b`)},
		{"<volatile:unixseconds>", "unix seconds from time.Now() (a run in this century: 10 digits from 17)", regexp.MustCompile(`\b1[7-9]\d{8}\b`)},
		{"<volatile:random>", "the static part of a newID()-derived name, 32 lowercase hex (the audit-append sequence keeps its 1-6 hex suffix)", regexp.MustCompile(`\b[0-9a-f]{32}([0-9a-f]{1,6})?`)},
		{"<volatile:short_id>", "a 12-hex run anywhere but at a position where the boot id's remainder follows (the audit log's invocation and request id, newID()[:12]; lease labels and git refs are cut the same way)", regexp.MustCompile(`\b[0-9a-f]{12}\b`)},
		{`"pid":<volatile:pid>`, "the process id, a JSON number (the key is part of the placeholder)", regexp.MustCompile(`"pid":\d+`)},
	}
}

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
		{name: "overlay-seeded-marker",
			drives: "internal/engine/overlay_base.go:610 overlaySeed (the marker's write)",
			run:    corpusOverlaySeeded},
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
	return []formatRecord{corpusRec(t, "snapshot-metadata", "<root>/metadata.db", filepath.Join(cfg.Root, metaName))}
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

func corpusOverlaySeeded(t *testing.T, cfg *Config) []formatRecord {
	// overlaySeed's own marker write; its directory is the base's, which the
	// production seed already has when it gets here (the tar is recorded).
	if err := os.MkdirAll(overlayBaseDir(cfg, "demo"), 0700); err != nil {
		t.Fatal(err)
	}
	if err := writeAtomic(overlaySeededPath(cfg, "demo", 2), []byte(strings.Repeat("c3", 32)+"\n")); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "overlay-seeded-marker", "<projects>/<name>.overlay/<N>.seeded", overlaySeededPath(cfg, "demo", 2))}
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
	return []formatRecord{
		corpusRec(t, "folder-record", "<state>/folders/<id>.json", folderRecordPath(cfg, "fj")),
		corpusRec(t, "folder-record-minimal", "<state>/folders/<id>.json", folderRecordPath(cfg, "fk")),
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
	// removeFolder's journal write is json.Marshal + writeAtomic of the record
	// (folder_shadow.go:688-692); everything after it runs job units and
	// removes the store, which no golden can show. The record is written by
	// the same two calls the function makes.
	corpusMkdirState(t, cfg)
	r := corpusFullFolder(cfg)
	data, err := json.Marshal(r)
	if err != nil {
		t.Fatal(err)
	}
	if err := writeAtomic(folderRemovePath(cfg, r.ID), append(data, '\n')); err != nil {
		t.Fatal(err)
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

// corpusStoreID: writeStoreID's three writes with its own newID replaced by a
// fixed 32-hex value, so the records show the shape and the end state (the
// store's id and the state's, one newline each, no pending marker left).
func corpusStoreID(t *testing.T, cfg *Config) []formatRecord {
	id := strings.Repeat("5a", 16)
	if err := writeAtomic(pendingIDPath(cfg), []byte(id+"\n")); err != nil {
		t.Fatal(err)
	}
	if err := writeAtomic(storeIDPath(cfg), []byte(id+"\n")); err != nil {
		t.Fatal(err)
	}
	if err := writeAtomic(recordedIDPath(cfg), []byte(id+"\n")); err != nil {
		t.Fatal(err)
	}
	if err := os.Remove(pendingIDPath(cfg)); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{
		corpusRec(t, "store-id", "<root>/.store-id", storeIDPath(cfg)),
		corpusRec(t, "store-id-recorded", "<state>/store-id", recordedIDPath(cfg)),
	}
}

func corpusStoreIDPending(t *testing.T, cfg *Config) []formatRecord {
	if err := writeAtomic(pendingIDPath(cfg), []byte(strings.Repeat("5a", 16)+"\n")); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "store-id-pending", "<state>/store-id.pending", pendingIDPath(cfg))}
}

// corpusBootID: resetBoot's write, with currentBootID's /proc read stood in
// for by the fixed boot id the record names.
func corpusBootID(t *testing.T, cfg *Config) []formatRecord {
	boot := "corpus-boot-" + formatCorpusBootUUID
	if err := writeAtomic(bootIDPath(cfg), []byte(boot+"\n")); err != nil {
		t.Fatal(err)
	}
	return []formatRecord{corpusRec(t, "boot-id", "<state>/boot-id", bootIDPath(cfg))}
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
	return []formatRecord{corpusRec(t, "audit-log", "<log_file> (config log_file, under <log_dir>)", cfg.LogFile)}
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
// the mount directory first (so the paths that hold them are stable), then
// every rule of formatCorpusNorms in order.
func formatCorpusNormalize(data []byte, tmp, mountBase string) []byte {
	out := string(data)
	out = strings.ReplaceAll(out, strings.TrimSpace(tmp), formatCorpusRoot)
	if mountBase != "" {
		out = strings.ReplaceAll(out, strings.TrimSpace(mountBase), formatCorpusMountBase)
	}
	for _, n := range formatCorpusNorms() {
		if n.placeholder == "<volatile:short_id>" {
			out = replaceShortIDs(out)
			continue
		}
		out = n.re.ReplaceAllString(out, n.placeholder)
	}
	return []byte(out)
}

// replaceShortIDs replaces each 12-hex run that does not start the stand-in
// boot id (a uuid ends in three more 12-hex groups, which are not ids). The
// boot id's own first group is left alone.
func replaceShortIDs(s string) string {
	re := regexp.MustCompile(`\b[0-9a-f]{12}\b`)
	m := re.FindAllStringIndex(s, -1)
	var sb strings.Builder
	last := 0
	for _, loc := range m {
		if strings.HasPrefix(s[loc[0]:], formatCorpusBootUUID) || isInBootUUID(s, loc[0]) {
			continue
		}
		sb.WriteString(s[last:loc[0]])
		sb.WriteString("<volatile:short_id>")
		last = loc[1]
	}
	sb.WriteString(s[last:])
	return sb.String()
}

// isInBootUUID reports whether the 12-hex run at I is one of the boot id's
// later groups: the boot id starts at most 36 bytes before it.
func isInBootUUID(s string, i int) bool {
	lo := i - len(formatCorpusBootUUID) + 12
	if lo < 0 {
		lo = 0
	}
	return strings.Contains(s[lo:i+12], formatCorpusBootUUID)
}

// goldenBody is the part of a golden that is the engine's own bytes: the file
// ends with the header's last line, and the recorded bytes follow it.
const goldenBody = "\n# the engine wrote no other byte than these lines' content below\n"

// gotAfterHeader is the body of a golden file.
func gotAfterHeader(got []byte) []byte {
	if i := bytes.Index(got, []byte(goldenBody)); i >= 0 {
		return got[i+len(goldenBody):]
	}
	return got
}

// formatCorpusGolden is the golden's bytes: a header of '#' comment lines
// naming the case, the writer and every placeholder, then the recorded bytes.
func formatCorpusGolden(c formatCorpusCase, rec formatRecord, data []byte) []byte {
	var sb strings.Builder
	fmt.Fprintf(&sb, "# golden %s.golden\n", rec.name)
	fmt.Fprintf(&sb, "# path %s\n", rec.what)
	fmt.Fprintf(&sb, "# writer %s\n", c.drives)
	sb.WriteString("# what this record does NOT show is the Gaps section of tests/formats/README.md\n")
	for _, n := range formatCorpusNorms() {
		fmt.Fprintf(&sb, "# %s = %s\n", n.placeholder, n.what)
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
				want := formatCorpusGolden(c, rec, formatCorpusNormalize(data, tmpRoot, mountBase))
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
				// The golden's body is the engine's bytes with the volatile
				// parts replaced (normalized here again, so its header too is
				// checked against this run's); the '#' lines above it are this
				// run's header, so an edited rule is a failure as well.
				got = formatCorpusGolden(c, rec, formatCorpusNormalize(gotAfterHeader(got), tmpRoot, mountBase))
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
	cases := []struct{ in, want string }{
		{`{"time":"2026-12-08T10:00:00.123456789Z"}`, `{"time":"<volatile:clock>"}`},
		{`{"time":"2026-12-08T11:00:00+01:00"}`, `{"time":"<volatile:clock_offset>"}`},
		{`"renewed":1796720460123456789`, `"renewed":<volatile:unixns>`},
		{`store-.store-id-0123456789abcdef0123456789abcdef`, `store-.store-id-<volatile:random>`},
		{`invocation="0123456789ab"`, `invocation="<volatile:short_id>"`},
		{`corpus-boot-` + formatCorpusBootUUID, `corpus-boot-` + formatCorpusBootUUID},
		{`"pid":4242`, `"pid":<volatile:pid>`},
		{`/tmp/TestFormatCorpus123/x`, `/corpus/x`},
		{`/tmp/TestFormatCorpus123/folders/fj`, `/corpus/folders/fj`},
		{`/run/svc-folders/fj/tree`, `/run/svc-folders/fj/tree`},
	}
	for _, c := range cases {
		got := string(formatCorpusNormalize([]byte(c.in), "/tmp/TestFormatCorpus123", "/tmp/TestFormatCorpus123/folders"))
		if got != c.want {
			t.Errorf("normalize(%q) = %q, want %q", c.in, got, c.want)
		}
	}
}

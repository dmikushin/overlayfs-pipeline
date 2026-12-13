package engine

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestStorePrepareCommitViewRemove(t *testing.T) {
	root := t.TempDir()
	s, err := openMeta(root)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	ctx := context.Background()
	if err := s.Walk(ctx, func(context.Context, Info) error { return nil }); err != nil {
		t.Fatal(err)
	}
	mounts, err := s.Prepare(ctx, "active", "")
	if err != nil {
		t.Fatal(err)
	}
	if len(mounts) != 1 || mounts[0].Type != "bind" || !strings.Contains(strings.Join(mounts[0].Options, ","), "rw") {
		t.Fatalf("root prepare mounts: %+v", mounts)
	}
	if err := os.WriteFile(filepath.Join(mounts[0].Source, "a"), []byte("x"), 0644); err != nil {
		t.Fatal(err)
	}
	if err := s.Commit(ctx, "root", "active"); err != nil {
		t.Fatal(err)
	}
	if _, err := s.Stat(ctx, "active"); !isNotFound(err) {
		t.Fatalf("active key after commit: %v", err)
	}
	info, err := s.Stat(ctx, "root")
	if err != nil || info.Kind != KindCommitted || info.Parent != "" {
		t.Fatalf("committed root: %+v %v", info, err)
	}
	child, err := s.Prepare(ctx, "child", "root")
	if err != nil {
		t.Fatal(err)
	}
	if child[0].Type != "overlay" {
		t.Fatalf("child mounts: %+v", child)
	}
	joined := strings.Join(child[0].Options, ",")
	if !strings.Contains(joined, "lowerdir=") || !strings.Contains(joined, "upperdir=") || !strings.Contains(joined, "workdir=") {
		t.Fatalf("child options: %s", joined)
	}
	if err := s.Remove(ctx, "root"); !isFailedPrecondition(err) {
		t.Fatalf("remove parent of an active child: %v", err)
	}
	view, err := s.View(ctx, "pin", "root")
	if err != nil {
		t.Fatal(err)
	}
	if view[0].Type != "bind" || view[0].Source != mounts[0].Source {
		t.Fatalf("one-layer view: %+v, root upper %s", view, mounts[0].Source)
	}
	if err := s.Commit(ctx, "root2", "child"); err != nil {
		t.Fatal(err)
	}
	chain, err := s.View(ctx, "pin2", "root2")
	if err != nil {
		t.Fatal(err)
	}
	if chain[0].Type != "overlay" {
		t.Fatalf("two-layer view: %+v", chain)
	}
	lowers := ""
	for _, opt := range chain[0].Options {
		if v, ok := strings.CutPrefix(opt, "lowerdir="); ok {
			lowers = v
		}
	}
	parts := strings.Split(lowers, ":")
	if len(parts) != 2 {
		t.Fatalf("lowerdir %q", lowers)
	}
	if err := s.Remove(ctx, "missing"); !isNotFound(err) {
		t.Fatalf("remove missing: %v", err)
	}
	if err := s.Remove(ctx, "pin"); err != nil {
		t.Fatal(err)
	}
	if err := s.Remove(ctx, "pin2"); err != nil {
		t.Fatal(err)
	}
	if err := s.Remove(ctx, "root2"); err != nil {
		t.Fatal(err)
	}
	if err := s.Remove(ctx, "root"); err != nil {
		t.Fatal(err)
	}
	left := 0
	if err := s.Walk(ctx, func(_ context.Context, info Info) error { left++; return nil }); err != nil {
		t.Fatal(err)
	}
	if left != 0 {
		t.Fatalf("walk after remove: %d", left)
	}
}

func TestKilledFirstPrepareMarkedOrphanIsCleanedAndIdNotReused(t *testing.T) {
	root := t.TempDir()
	s, err := openMeta(root)
	if err != nil {
		t.Fatal(err)
	}
	s.Close()
	if err := os.MkdirAll(filepath.Join(root, "snapshots", "1", "fs"), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, metaName), []byte("{\"version\":1,\"next\":1,\"txn\":{\"op\":\"create\",\"id\":\"1\",\"name\":\"killed\",\"kind\":\"active\"}}\n"), 0600); err != nil {
		t.Fatal(err)
	}
	s, err = openMeta(root)
	if err != nil {
		t.Fatalf("open of a pre-publication orphan: %v", err)
	}
	defer s.Close()
	mounts, err := s.Prepare(context.Background(), "again", "")
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(mounts[0].Source, "/snapshots/1/") {
		t.Fatalf("id 1 was reused: %s", mounts[0].Source)
	}
	if _, err := os.Stat(filepath.Join(root, "snapshots", "1")); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("marked orphan remains: %v", err)
	}
}

func TestStoreOrphanIsCleanedAndNotReused(t *testing.T) {
	root := t.TempDir()
	s, err := openMeta(root)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	if err := os.MkdirAll(filepath.Join(root, "snapshots", "1", "fs"), 0755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, metaName), []byte("{\"version\":1,\"next\":1,\"txn\":{\"op\":\"create\",\"id\":\"1\",\"name\":\"killed\",\"kind\":\"active\"}}\n"), 0600); err != nil {
		t.Fatal(err)
	}
	if _, err := s.Prepare(context.Background(), "a", ""); err != nil {
		t.Fatal(err)
	}
	info, err := s.Stat(context.Background(), "a")
	if err != nil {
		t.Fatal(err)
	}
	mounts, err := s.Mounts(context.Background(), "a")
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(mounts[0].Source, "/snapshots/1/") {
		t.Fatalf("id 1 was reused for %+v (%s)", info, mounts[0].Source)
	}
	if err := s.Cleanup(context.Background()); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(root, "snapshots", "1")); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("orphan remains: %v", err)
	}
}

func TestUsageOfActiveWithMissingUpperIsNotCountedAsZero(t *testing.T) {
	root := t.TempDir()
	s, err := openMeta(root)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	ctx := context.Background()
	mounts, err := s.Prepare(ctx, "active", "")
	if err != nil {
		t.Fatal(err)
	}
	if err := os.RemoveAll(mounts[0].Source); err != nil {
		t.Fatal(err)
	}
	usage, err := s.Usage(ctx, "active")
	if err == nil || isNotFound(err) {
		t.Fatalf("Usage of a registered active snapshot whose upper is gone = %+v, %v; want a non-not-found error", usage, err)
	}
	total, err := backendUsage(ctx, s)
	if err == nil {
		t.Fatalf("backendUsage counted the missing upper as %d", total)
	}
}

func TestPrepareKeepsDirNamedByDocumentWhenDirSyncFailsAfterRename(t *testing.T) {
	root := t.TempDir()
	s, err := openMeta(root)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	prev := atomicFaultAfterRename
	writes := 0
	atomicFaultAfterRename = func(path string) error {
		if filepath.Base(path) != metaName {
			return nil
		}
		writes++
		if writes < 2 {
			return nil
		}
		return errors.New("probe: directory fsync failed after rename")
	}
	defer func() { atomicFaultAfterRename = prev }()
	_, err = s.Prepare(context.Background(), "active", "")
	if err == nil || !strings.Contains(err.Error(), "fsync failed after rename") {
		t.Fatalf("Prepare: %v", err)
	}
	doc, err := os.ReadFile(filepath.Join(root, metaName))
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(string(doc), `"name":"active"`) {
		t.Fatalf("document does not name the snapshot: %s", doc)
	}
	if _, err := os.Stat(filepath.Join(root, "snapshots", "1", "fs")); err != nil {
		t.Fatalf("published snapshot directory was discarded: %v", err)
	}
}

func TestPrepareDiscardsDirWhenSaveFailsBeforeRename(t *testing.T) {
	root := t.TempDir()
	s, err := openMeta(root)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	prev := atomicFaultBeforeRename
	atomicFaultBeforeRename = func(path string) error {
		if filepath.Base(path) == metaName {
			return errors.New("probe: rename not reached")
		}
		return nil
	}
	defer func() { atomicFaultBeforeRename = prev }()
	_, err = s.Prepare(context.Background(), "active", "")
	if err == nil || !strings.Contains(err.Error(), "rename not reached") {
		t.Fatalf("Prepare: %v", err)
	}
	doc, err := os.ReadFile(filepath.Join(root, metaName))
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(doc), `"name":"active"`) {
		t.Fatalf("unpublished name is in the document: %s", doc)
	}
	entries, err := os.ReadDir(filepath.Join(root, "snapshots"))
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 0 {
		t.Fatalf("unpublished directory left behind: %v", entries)
	}
}

// A committed snapshot whose document is missing or whitespace must not be
// opened. openMeta used to write an empty document; the next Cleanup then
// deleted the directory. checkMetadata refused only a missing or zero-length
// file, and only on the daemon's serve path, so a dial rewrote it.
func TestOpenMetaRefusesMissingOrWhitespaceDocumentBesideSnapshots(t *testing.T) {
	for _, tc := range []struct {
		name string
		wipe func(t *testing.T, root string)
	}{
		{"missing", func(t *testing.T, root string) {
			if err := os.Remove(filepath.Join(root, metaName)); err != nil {
				t.Fatal(err)
			}
		}},
		{"whitespace", func(t *testing.T, root string) {
			if err := os.WriteFile(filepath.Join(root, metaName), []byte(" \n"), 0600); err != nil {
				t.Fatal(err)
			}
		}},
	} {
		t.Run(tc.name, func(t *testing.T) {
			root := t.TempDir()
			s, err := openMeta(root)
			if err != nil {
				t.Fatal(err)
			}
			ctx := context.Background()
			if _, err := s.Prepare(ctx, "active", ""); err != nil {
				t.Fatal(err)
			}
			if err := s.Commit(ctx, "kept", "active"); err != nil {
				t.Fatal(err)
			}
			s.Close()
			layer := filepath.Join(root, "snapshots", "1", "fs")
			if _, err := os.Stat(layer); err != nil {
				t.Fatal(err)
			}
			tc.wipe(t, root)
			before, err := os.ReadFile(filepath.Join(root, metaName))
			missing := errors.Is(err, os.ErrNotExist)
			if err != nil && !missing {
				t.Fatal(err)
			}
			if _, err := openMeta(root); err == nil {
				t.Fatal("openMeta replaced a lost document")
			} else if !strings.Contains(err.Error(), "refusing to") {
				t.Fatalf("openMeta: %v", err)
			}
			if err := checkMetadata(root); err == nil {
				t.Fatal("checkMetadata allowed a lost document beside snapshot directories")
			}
			after, err := os.ReadFile(filepath.Join(root, metaName))
			stillMissing := errors.Is(err, os.ErrNotExist)
			if missing != stillMissing || string(before) != string(after) {
				t.Fatalf("document changed: missing %v->%v %q -> %q", missing, stillMissing, before, after)
			}
			if _, err := os.Stat(layer); err != nil {
				t.Fatalf("snapshot directory deleted: %v", err)
			}
		})
	}
}

func TestOpenMetaRefusesVersion1DocumentThatNamesNothing(t *testing.T) {
	docs := []string{
		"{\"version\":1}\n",
		"{\"version\":1,\"next\":0,\"snaps\":[]}\n",
		"{\"version\":1,\"next\":0,\"snaps\":null}\n",
		"{\n  \"version\": 1,\n  \"snaps\": []\n}\n",
	}
	for _, doc := range docs {
		t.Run(doc, func(t *testing.T) {
			root := t.TempDir()
			s, err := openMeta(root)
			if err != nil {
				t.Fatal(err)
			}
			ctx := context.Background()
			if _, err := s.Prepare(ctx, "active", ""); err != nil {
				t.Fatal(err)
			}
			if err := s.Commit(ctx, "kept", "active"); err != nil {
				t.Fatal(err)
			}
			s.Close()
			layer := filepath.Join(root, "snapshots", "1", "fs")
			if err := os.WriteFile(filepath.Join(layer, "kept"), []byte("x"), 0644); err != nil {
				t.Fatal(err)
			}
			if err := os.WriteFile(filepath.Join(root, metaName), []byte(doc), 0600); err != nil {
				t.Fatal(err)
			}
			if _, err := openMeta(root); err == nil || !strings.Contains(err.Error(), "refusing to start") {
				t.Fatalf("openMeta: %v", err)
			}
			if _, err := openStoreShared(root); err == nil || !strings.Contains(err.Error(), "refusing to start") {
				t.Fatalf("openStoreShared: %v", err)
			}
			if err := checkMetadata(root); err == nil || !strings.Contains(err.Error(), "refusing to start") {
				t.Fatalf("checkMetadata: %v", err)
			}
			got, err := os.ReadFile(filepath.Join(root, metaName))
			if err != nil || string(got) != doc {
				t.Fatalf("document rewritten: %q", got)
			}
			if _, err := os.Stat(filepath.Join(layer, "kept")); err != nil {
				t.Fatalf("snapshot file deleted: %v", err)
			}
		})
	}
}

func TestOpenMetaStillInitsAFreshStoreAndRefusesBolt(t *testing.T) {
	fresh := t.TempDir()
	s, err := openMeta(fresh)
	if err != nil {
		t.Fatal(err)
	}
	s.Close()
	if _, err := os.Stat(filepath.Join(fresh, metaName)); err != nil {
		t.Fatal(err)
	}
	entries, err := os.ReadDir(filepath.Join(fresh, "snapshots"))
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 0 {
		t.Fatalf("fresh store has snapshot directories: %v", entries)
	}

	root := t.TempDir()
	if err := os.MkdirAll(filepath.Join(root, "snapshots", "1", "fs"), 0755); err != nil {
		t.Fatal(err)
	}
	bolt := []byte("not-a-json-document")
	if err := os.WriteFile(filepath.Join(root, metaName), bolt, 0600); err != nil {
		t.Fatal(err)
	}
	if _, err := openMeta(root); err == nil || !strings.Contains(err.Error(), "refusing to replace") {
		t.Fatalf("bbolt document: %v", err)
	}
	got, err := os.ReadFile(filepath.Join(root, metaName))
	if err != nil || string(got) != string(bolt) {
		t.Fatalf("bbolt document rewritten: %q %v", got, err)
	}
	if _, err := os.Stat(filepath.Join(root, "snapshots", "1")); err != nil {
		t.Fatal(err)
	}
}

func TestWholeBackendLossStillOpensAFreshStore(t *testing.T) {
	d := t.TempDir()
	cfg := &Config{Root: filepath.Join(d, "backend"), State: filepath.Join(d, "state"),
		View: filepath.Join(d, "view"), Projects: filepath.Join(d, "projects")}
	for _, dir := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			t.Fatal(err)
		}
	}
	if err := writeStoreID(cfg); err != nil {
		t.Fatal(err)
	}
	if err := os.RemoveAll(cfg.Root); err != nil {
		t.Fatal(err)
	}
	if err := recoverStore(cfg); err != nil {
		t.Fatal(err)
	}
	if readTrim(recordedIDPath(cfg)) == "" || readTrim(recordedIDPath(cfg)) != readTrim(storeIDPath(cfg)) {
		t.Fatalf("store ids after loss: recorded=%q store=%q", readTrim(recordedIDPath(cfg)), readTrim(storeIDPath(cfg)))
	}
	s, err := openMeta(cfg.Root)
	if err != nil {
		t.Fatalf("fresh store after a whole-backend loss: %v", err)
	}
	s.Close()
	if _, err := s.Prepare(context.Background(), "again", ""); err != nil {
		t.Fatal(err)
	}
}

func TestMetadataTempInSnapshotsDoesNotWedgeAPublishedStore(t *testing.T) {
	root := t.TempDir()
	s, err := openMeta(root)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Prepare(context.Background(), "active", ""); err != nil {
		t.Fatal(err)
	}
	if err := s.Commit(context.Background(), "kept", "active"); err != nil {
		t.Fatal(err)
	}
	s.Close()
	kept := filepath.Join(root, "snapshots", "1", "fs", "kept")
	if err := os.WriteFile(kept, []byte("x"), 0644); err != nil {
		t.Fatal(err)
	}
	// The name writeAtomic would leave under snapshots/. It is a file, not a
	// snapshot directory, and it must not make a published store refuse open.
	if err := os.WriteFile(filepath.Join(root, "snapshots", ".2.preparing-18446744073709551615"), []byte("x"), 0600); err != nil {
		t.Fatal(err)
	}
	before, err := os.ReadFile(filepath.Join(root, metaName))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := openMeta(root); err != nil {
		t.Fatal(err)
	}
	if err := checkMetadata(root); err != nil {
		t.Fatal(err)
	}
	after, err := os.ReadFile(filepath.Join(root, metaName))
	if err != nil || string(after) != string(before) {
		t.Fatalf("document rewritten: %s", after)
	}
	if _, err := os.Stat(kept); err != nil {
		t.Fatal(err)
	}
}

func TestPrepareHoldsMetadataLockWhileUnpublished(t *testing.T) {
	root := t.TempDir()
	s, err := openMeta(root)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	if _, err := s.Prepare(context.Background(), "base", ""); err != nil {
		t.Fatal(err)
	}
	if err := s.Commit(context.Background(), "kept", "base"); err != nil {
		t.Fatal(err)
	}
	prev := atomicFaultAfterRename
	atomicFaultAfterRename = func(path string) error {
		if filepath.Base(path) != metaName {
			return nil
		}
		if !metadataLockBusy(root) {
			return errors.New("metadata lock was not held")
		}
		return errors.New("probe: stop before publish rename")
	}
	defer func() { atomicFaultAfterRename = prev }()
	_, err = s.Prepare(context.Background(), "child", "kept")
	if err == nil || strings.Contains(err.Error(), "metadata lock was not held") || !strings.Contains(err.Error(), "stop before publish") {
		t.Fatalf("Prepare: %v", err)
	}
	if _, err := os.Stat(filepath.Join(root, "snapshots", "1", "fs")); err != nil {
		t.Fatalf("published directory touched: %v", err)
	}
}

func TestRecoverTxnBumpsNextToTxnID(t *testing.T) {
	root := t.TempDir()
	if err := os.MkdirAll(filepath.Join(root, "snapshots", "5", "fs"), 0755); err != nil {
		t.Fatal(err)
	}
	// A writer that stored txn.id without raising next. Recovery must not
	// trust that the two were stored together.
	doc := "{\"version\":1,\"next\":1,\"txn\":{\"op\":\"create\",\"id\":\"5\",\"name\":\"late\",\"kind\":\"active\"}}\n"
	if err := os.WriteFile(filepath.Join(root, metaName), []byte(doc), 0600); err != nil {
		t.Fatal(err)
	}
	s, err := openMeta(root)
	if err != nil {
		t.Fatal(err)
	}
	defer s.Close()
	raw, err := os.ReadFile(filepath.Join(root, metaName))
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(raw), `"txn"`) {
		t.Fatalf("txn left after recovery: %s", raw)
	}
	if !strings.Contains(string(raw), `"next":5`) {
		t.Fatalf("next was not raised to txn.id: %s", raw)
	}
	mounts, err := s.Prepare(context.Background(), "again", "")
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(mounts[0].Source, "/snapshots/5/") {
		t.Fatalf("id 5 was reused: %s", mounts[0].Source)
	}
}

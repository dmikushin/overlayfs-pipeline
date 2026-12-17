// SPDX-License-Identifier: GPL-2.0-or-later

package engine

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"golang.org/x/sys/unix"
)

func TestRecordSnapstoreGoValues(t *testing.T) {
	out := os.Getenv("SNAPSTORE_GOLDEN")
	if out == "" {
		t.Fatal("SNAPSTORE_GOLDEN is required")
	}
	root := filepath.Join(t.TempDir(), "corpus")
	storeRoot := filepath.Join(root, "store")
	must := func(err error) {
		if err != nil {
			t.Fatal(err)
		}
	}
	s, err := openMeta(storeRoot)
	must(err)
	defer s.Close()
	must(s.saveMeta(&metaDoc{Version: metaVersion, Snaps: []snapRec{
		{ID: "1", Name: "base", Kind: "committed", Size: 7, Created: 101},
		{ID: "2", Name: "tip", Parent: "base", Kind: "committed", Size: 11, Created: 202},
		{ID: "3", Name: "flat-tip", Kind: "committed", Size: 13, Created: 303},
	}}))
	ctx := context.Background()
	// store.Usage's ctx boundary, recorded against a real store: an expired
	// deadline fails at entry with context.DeadlineExceeded's text, as
	// WarmSize's rctx does.
	boundRoot := filepath.Join(root, "bound")
	bs, err := openMeta(boundRoot)
	must(err)
	defer bs.Close()
	must(bs.saveMeta(&metaDoc{Version: metaVersion, Snaps: []snapRec{
		{ID: "1", Name: "blocked", Kind: "committed", Size: 7, Created: 101},
	}}))
	expiredCtx, cancelExpired := context.WithDeadline(context.Background(), time.Now().Add(-time.Second))
	defer cancelExpired()
	_, expiredUsage := bs.Usage(expiredCtx, "blocked")
	if expiredUsage == nil {
		t.Fatal("Usage with an expired context answered")
	}
	// readOnly.bound (main.go:625-638) relabels only an error whose child
	// context has expired; with the same already-expired parent the real
	// store's entry check supplies that error, named by the bound.
	_, boundUsage := readOnly{bs, time.Second}.Usage(expiredCtx, "blocked")
	if boundUsage == nil {
		t.Fatal("bounded Usage answered")
	}
	// list wraps readOnly.Usage's error (gc.go:434). Holding metadata.lock
	// makes Walk's withMeta wait in flock; the parent deadline passes while
	// it waits; after unlock Walk returns the snapshot (Go's store.Walk does
	// not re-check ctx after withMeta), then Usage's bound child is already
	// expired and store.Usage fails its entry check.
	lock, err := os.OpenFile(filepath.Join(boundRoot, metaLockName), os.O_CREATE|os.O_RDWR, 0600)
	must(err)
	must(unix.Flock(int(lock.Fd()), unix.LOCK_EX))
	boundCtx, cancelBound := context.WithDeadline(context.Background(), time.Now().Add(200*time.Millisecond))
	listDone := make(chan error, 1)
	go func() { listDone <- list(boundCtx, readOnly{bs, time.Second}, true) }()
	time.Sleep(400 * time.Millisecond)
	must(unix.Flock(int(lock.Fd()), unix.LOCK_UN))
	must(lock.Close())
	listBound := <-listDone
	cancelBound()
	if listBound == nil {
		t.Fatal("bounded list answered")
	}
	flat, depth, err := snapshotDepth(ctx, s, "tip")
	must(err)
	usage, err := chainUsage(ctx, s, "tip")
	must(err)
	empty, emptyDepth, err := snapshotDepth(ctx, s, "")
	must(err)

	must(s.saveMeta(&metaDoc{Version: metaVersion, Snaps: []snapRec{
		{ID: "1", Name: "base", Kind: "committed", Size: 1},
		{ID: "2", Name: "tip", Parent: "base", Kind: "active", Size: 1},
		{ID: "3", Name: "flat-tip", Parent: "base", Kind: "committed", Size: 1},
	}}))
	_, _, invalid := snapshotDepth(ctx, s, "tip")
	must(s.saveMeta(&metaDoc{Version: metaVersion, Snaps: []snapRec{
		{ID: "1", Name: "base", Kind: "committed", Size: 1},
		{ID: "2", Name: "tip", Parent: "base", Kind: "active", Size: 1},
	}}))
	_, _, active := snapshotDepth(ctx, s, "tip")

	layout := Config{Root: storeRoot, State: filepath.Join(root, "state"), UserQuota: "off"}
	relative := restoreSnapshot(ctx, &layout, s, "restored", "in.tar", false, "")
	input := filepath.Join(root, "in.tar")
	must(os.WriteFile(input, []byte("1234567890"), 0600))
	_, err = s.Prepare(ctx, "active", "")
	must(err)
	must(s.Commit(ctx, "restored", "active"))
	exists := restoreSnapshot(ctx, &layout, s, "restored", input, false, "")
	shortCfg := &Config{Root: storeRoot, MinFreeBytes: 1000}
	short := fmt.Errorf("restore of %d-byte archive refused (space): %s", 10, headroom{FsAvail: 100}.shortfall(shortCfg, 10))
	archiveRelative := archiveSnapshot(ctx, &layout, s, "missing", "out.tar")
	output := filepath.Join(root, "out.tar")
	must(os.WriteFile(output, []byte("already there"), 0600))
	archiveExists := archiveSnapshot(ctx, &layout, s, "missing", output)

	h := headroom{FsAvail: 80, QuotaChecked: true, QuotaLimit: 300, QuotaUsed: 250, BackendBytes: 450, BackendKnown: true}
	admitCfg := &Config{Root: "/backend", MinFreeBytes: 100, MaxBackendBytes: 500}
	shortfall := h.shortfall(admitCfg, 60)
	archiveShort := fmt.Sprintf("archive of up to %d bytes refused (space): %s", 60, shortfall)
	different := fmt.Sprintf("archive of up to %d bytes refused (space): %s has %d bytes available", 80, "/archive", 79)

	values := []struct{ key, value string }{
		{"checkpoint_source", flat}, {"checkpoint_depth", fmt.Sprint(depth)}, {"chain_usage", fmt.Sprint(usage)},
		{"empty_source", empty}, {"empty_depth", fmt.Sprint(emptyDepth)}, {"invalid_checkpoint", invalid.Error()}, {"active_parent", active.Error()},
		{"restore_relative", relative.Error()}, {"restore_exists", exists.Error()}, {"restore_short_space", short.Error()},
		{"archive_relative", archiveRelative.Error()}, {"archive_exists", archiveExists.Error()}, {"archive_available", fmt.Sprint(h.available())},
		{"archive_shortfall", shortfall}, {"archive_same_fs", archiveShort}, {"archive_different_fs", different},
		{"usage_deadline", expiredUsage.Error()}, {"usage_bound", boundUsage.Error()}, {"list_usage_bound", listBound.Error()},
	}
	var text strings.Builder
	for _, value := range values {
		text.WriteString(value.key + "=" + strings.ReplaceAll(value.value, root, "/corpus") + "\n")
	}
	must(os.WriteFile(out, []byte(text.String()), 0600))
}

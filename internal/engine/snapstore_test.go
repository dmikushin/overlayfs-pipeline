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

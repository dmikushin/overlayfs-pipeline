package engine

// The overlay kind of a base (OVERLAY-DESIGN O3), as far as it needs no
// service: the tar a client streams (its declared length and sha256 checked
// before anything is recorded), the version key, and the versions a sweep and a
// re-seed must keep.

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// overlayTestConfig is a Config with the directories the kind uses and a
// request timeout readIdle can honour.
func overlayTestConfig(t *testing.T) *Config {
	t.Helper()
	dir := t.TempDir()
	cfg := &Config{Root: filepath.Join(dir, "root"), State: filepath.Join(dir, "state"), View: filepath.Join(dir, "view"),
		Projects: filepath.Join(dir, "projects"), ProjectPaths: []string{dir}, RequestTimeoutSeconds: 5}
	for _, d := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects} {
		if err := os.MkdirAll(d, 0700); err != nil {
			t.Fatal(err)
		}
	}
	return cfg
}

// TestOverlayTarReceive: the tar is accepted only when it is exactly the
// declared length and hashes to the declared sha256. The truncated case is the
// red team's: a cut transfer reads as a clean EOF, and only the declared length
// tells it from a complete tar.
func TestOverlayTarReceive(t *testing.T) {
	cfg := overlayTestConfig(t)
	body := []byte("a tar of a quiescent directory\n")
	sum := sha256.Sum256(body)
	good := hex.EncodeToString(sum[:])
	for _, c := range []struct {
		name     string
		declared int64
		sha      string
		body     []byte
		want     string
	}{
		{"complete", int64(len(body)), good, body, ""},
		{"truncated", int64(len(body)) + 10, good, body, "truncated"},
		{"longer than declared", int64(len(body)) - 5, good, body, "longer than"},
		{"wrong hash", int64(len(body)), strings.Repeat("0", 64), body, "sha256"},
		{"no declaration", 0, good, body, "must declare"},
		{"short hash", int64(len(body)), "abc", body, "must declare"},
	} {
		t.Run(c.name, func(t *testing.T) {
			r, w, err := os.Pipe()
			if err != nil {
				t.Fatal(err)
			}
			go func() {
				_, _ = w.Write(c.body)
				w.Close()
			}()
			dst, err := os.CreateTemp(t.TempDir(), "tar-")
			if err != nil {
				t.Fatal(err)
			}
			defer dst.Close()
			err = receiveOverlayTar(cfg, int(r.Fd()), c.declared, c.sha, dst)
			r.Close()
			switch {
			case c.want == "" && err != nil:
				t.Fatalf("%s: %v, want accepted", c.name, err)
			case c.want != "" && (err == nil || !strings.Contains(err.Error(), c.want)):
				t.Fatalf("%s: %v, want a refusal naming %q", c.name, err, c.want)
			}
		})
	}
}

// TestOverlayVersionKeyAndGeneration: versions are <name>.<epoch>.dir-<N>, the
// current one is the generation, and a base without versions has none.
func TestOverlayVersionKeyAndGeneration(t *testing.T) {
	cfg := overlayTestConfig(t)
	p := &project{name: "ov", cfg: cfg, file: &projectFile{Project: "ov"}}
	p.state = projectState{Epoch: 1, Kind: overlayKindName}
	if err := p.saveState(); err != nil {
		t.Fatal(err)
	}
	if got := overlayVersionKey(p, 2); got != "ov.1.dir-2" {
		t.Fatalf("version key %q", got)
	}
	b := overlayBase{}
	gen, err := b.Generation(context.Background(), p, nil)
	if err != nil || gen != "" {
		t.Fatalf("generation without versions: %q %v", gen, err)
	}
	v := &overlayVersions{Versions: []overlayVersion{
		{N: 1, Key: overlayVersionKey(p, 1), SHA256: "aa", Bytes: 1},
		{N: 2, Key: overlayVersionKey(p, 2), SHA256: "bb", Bytes: 2},
	}}
	if err := saveOverlayVersions(cfg, "ov", v); err != nil {
		t.Fatal(err)
	}
	loaded, err := loadOverlayVersions(cfg, "ov")
	if err != nil || loaded.current() == nil || loaded.current().N != 2 {
		t.Fatalf("loaded versions %+v: %v", loaded, err)
	}
	gen, err = b.Generation(context.Background(), p, nil)
	if err != nil || gen != "ov.1.dir-2" {
		t.Fatalf("generation %q: %v", gen, err)
	}
}

// TestOverlayRoots: the current version and every version a folder of the base
// still references survive a sweep; once the folder's record is gone the older
// version is collectable. A folder of another project or of the git kind does
// not count.
func TestOverlayRoots(t *testing.T) {
	cfg := overlayTestConfig(t)
	p := &project{name: "ov", cfg: cfg, file: &projectFile{Project: "ov"}}
	p.state = projectState{Epoch: 1, Kind: overlayKindName}
	if err := p.saveState(); err != nil {
		t.Fatal(err)
	}
	v := &overlayVersions{Versions: []overlayVersion{
		{N: 1, Key: overlayVersionKey(p, 1)},
		{N: 2, Key: overlayVersionKey(p, 2)},
	}}
	if err := saveOverlayVersions(cfg, "ov", v); err != nil {
		t.Fatal(err)
	}
	b := overlayBase{}
	roots := func() []string {
		t.Helper()
		got, err := b.Roots(context.Background(), p, nil)
		if err != nil {
			t.Fatal(err)
		}
		return got
	}
	if got := roots(); len(got) != 1 || got[0] != "ov.1.dir-2" {
		t.Fatalf("roots without folders %v, want the current version alone", got)
	}
	// A folder on version 1 keeps it; a git-kind folder and a folder of another
	// project name a version too and must not keep it.
	for _, r := range []*folderRecord{
		{ID: "f1", Project: "ov", Kind: overlayKindName, Generation: "ov.1.dir-1", Git: &folderGit{}},
		{ID: "g1", Project: "ov", Kind: "git", Generation: "ov.1.dir-1", Git: &folderGit{}},
		{ID: "f2", Project: "other", Kind: overlayKindName, Generation: "ov.1.dir-1", Git: &folderGit{}},
	} {
		if err := saveFolder(cfg, r); err != nil {
			t.Fatal(err)
		}
	}
	got := roots()
	if len(got) != 2 || got[0] != "ov.1.dir-1" || got[1] != "ov.1.dir-2" {
		t.Fatalf("roots with a folder on version 1 %v, want both versions", got)
	}
	if err := os.Remove(folderRecordPath(cfg, "f1")); err != nil {
		t.Fatal(err)
	}
	if got := roots(); len(got) != 1 || got[0] != "ov.1.dir-2" {
		t.Fatalf("roots after the folder is gone %v, want the current version alone", got)
	}
}

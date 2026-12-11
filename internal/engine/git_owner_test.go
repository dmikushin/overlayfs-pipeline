package engine

// Ruling R2: a base may be purged through the control socket only by the uid
// that created it. `up` records that uid when it creates the base (the peer
// credential of the request), and `down -purge` asks purgeRefusal before it
// touches anything; the operator, who runs the command itself with -config and
// has no peer, may purge any base.

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

// TestPurgeRefusal: who may purge a base of OWNER, from a client (peer UID) and
// from the operator (CLIENT false, any uid).
func TestPurgeRefusal(t *testing.T) {
	for _, c := range []struct {
		name   string
		owner  int
		uid    int
		client bool
		want   string
	}{
		{"owner", 1000, 1000, true, ""},
		{"other uid", 1000, 1001, true, "created by uid 1000"},
		{"no recorded owner", 0, 1000, true, "has no recorded owner, so only the operator"},
		{"operator", 1000, 0, false, ""},
		{"operator, no owner", 0, 0, false, ""},
	} {
		p := &project{name: "base"}
		p.state.Owner = c.owner
		err := purgeRefusal(p, c.uid, c.client)
		switch {
		case c.want == "" && err != nil:
			t.Errorf("%s: %v, want allowed", c.name, err)
		case c.want != "" && (err == nil || !strings.Contains(err.Error(), c.want)):
			t.Errorf("%s: %v, want a refusal naming %q", c.name, err, c.want)
		}
		if c.want != "" && c.owner != 0 {
			var use usageError
			if !errors.As(err, &use) {
				t.Errorf("%s: %v, want a usage refusal", c.name, err)
			}
		}
	}
}

// TestDownRefusesOtherOwnersPurge: the refusal reaches `down` itself, before
// the state is touched: the base of another uid stays up and its record keeps
// its owner.
func TestDownRefusesOtherOwnersPurge(t *testing.T) {
	dir := t.TempDir()
	cfg := &Config{Root: filepath.Join(dir, "root"), State: filepath.Join(dir, "state"), View: filepath.Join(dir, "view"),
		Projects: filepath.Join(dir, "projects"), ProjectPaths: []string{dir}}
	if err := os.MkdirAll(cfg.Projects, 0700); err != nil {
		t.Fatal(err)
	}
	p := &project{name: "base", cfg: cfg, repo: filepath.Join(cfg.Projects, "base.git"), file: &projectFile{Project: "base"}}
	p.state = projectState{File: "version: 1\nproject: base\n", Epoch: 1, Owner: 4242}
	if err := p.saveState(); err != nil {
		t.Fatal(err)
	}
	t.Setenv(peerUIDEnv, "1000")
	err := down(context.Background(), cfg, "base", true)
	if err == nil || !strings.Contains(err.Error(), "created by uid 4242") || !strings.Contains(err.Error(), "your uid 1000") {
		t.Fatalf("down -purge of another uid's base: %v, want the owner named", err)
	}
	got, err := loadProject(cfg, "base")
	if err != nil {
		t.Fatal(err)
	}
	if got.state.Down || got.state.Owner != 4242 {
		t.Fatalf("a refused purge changed the record: %+v", got.state)
	}
	// The owner passes the same check: the refusal that comes next is the
	// purge's own (no plugin, no folders), not this one.
	t.Setenv(peerUIDEnv, "4242")
	if err := down(context.Background(), cfg, "base", true); err != nil && strings.Contains(err.Error(), "only that uid") {
		t.Fatalf("the owner was refused the purge: %v", err)
	}
}

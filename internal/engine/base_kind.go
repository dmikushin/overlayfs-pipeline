package engine

// The kinds of a base (OVERLAY-DESIGN O1). A base is a project: its record
// carries the kind, and the kind decides what a version of it is. Only the git
// kind exists so far (O3 adds the overlay kind); everything generic goes
// through this interface, so the git-only code is named here once.

import (
	"context"
	"fmt"

	"github.com/containerd/containerd/v2/core/snapshots"
)

// baseKind is what a kind of base supplies to the generic machinery.
type baseKind interface {
	// Kind is the name recorded in the project record ("git").
	Kind() string
	// Generation is the snapshot of the nearest first-parent ancestor of the
	// published line that has one, in the project's current epoch; "" when the
	// base has nothing published.
	Generation(ctx context.Context, p *project, records map[string]snapshots.Info) (string, error)
	// Roots are the snapshots a sweep keeps for the base: its generation and,
	// for a kind whose versions a folder may still reference, those versions.
	Roots(ctx context.Context, p *project, records map[string]snapshots.Info) ([]string, error)
	// WarmSize is the bytes of the base's warm tree, the part of the space
	// ledger a base contributes.
	WarmSize(ctx context.Context, p *project, records map[string]snapshots.Info) uint64
	// PurgePaths is what a purge deletes for the base, besides the snapshots
	// (released generically): the git kind's canonical repository and mirrors,
	// the overlay kind's tars and version list.
	PurgePaths(cfg *Config, p *project) []string
}

// gitBase is the git kind (git_base.go); overlayBase is the overlay kind
// (overlay_base.go).
type gitBase struct{}

// kindOf returns the kind of the project P's base. A record without a kind is
// a git base: every base was a repository before the kind existed, and a
// record is never migrated (the state starts empty with this format).
func kindOf(p *project) (baseKind, error) {
	switch p.state.Kind {
	case "", "git":
		return gitBase{}, nil
	case overlayKindName:
		return overlayBase{}, nil
	}
	return nil, fmt.Errorf("project %s: its record names kind %q, and this release knows \"git\" and \"overlay\"", p.name, clipClient(p.state.Kind))
}

// baseKindOf loads the project NAME and returns its kind.
func baseKindOf(cfg *Config, name string) (baseKind, *project, error) {
	p, err := loadProject(cfg, name)
	if err != nil {
		return nil, nil, err
	}
	k, err := kindOf(p)
	if err != nil {
		return nil, nil, err
	}
	return k, p, nil
}

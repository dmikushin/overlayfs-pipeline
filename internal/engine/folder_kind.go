package engine

// The kinds of a folder (OVERLAY-DESIGN O1): the operations that differ by the
// kind of the folder's base. Only the git kind exists so far (O2 adds the
// overlay kind); the generic code asks folderKindOf instead of testing Repo.

import (
	"context"
	"fmt"
)

// folderKind is what a kind of folder supplies.
type folderKind interface {
	// Kind is the name recorded in the folder's record ("git").
	Kind() string
	// Prepare makes the folder's store and, when the folder stands off the
	// published line, materializes the difference to its base.
	Prepare(cfg *Config, r *folderRecord, fov string) error
	// ClassifierOptions is the fork's trash-classifier options for the tree
	// mount.
	ClassifierOptions(r *folderRecord) string
	// Stamp is the newest change (ns) the kind's work is measured by.
	Stamp(r *folderRecord) int64
	// Tick is one pass over an idle folder: what the kind keeps current.
	Tick(ctx context.Context, cfg *Config, r *folderRecord) (map[string]any, error)
	// RestoreLost rebuilds a folder whose runtime a store loss took.
	RestoreLost(ctx context.Context, cfg *Config, r *folderRecord, why string) (map[string]any, error)
	// Clean reports whether the folder's state holds no work that the runtime
	// could not be rebuilt from, and says why when it does.
	Clean(ctx context.Context, cfg *Config, r *folderRecord) (bool, string, error)
	// AgentGit reports whether the agent's requests have a repository of this
	// folder's to run git on (explain, sync): the git kind does, the overlay
	// kind does not.
	AgentGit() bool
}

// gitFolder is the only implementation (git_folder.go).
type gitFolder struct{}

// folderKindOf returns the kind of the folder R. A record without a kind is a
// git folder: every folder was one before the kinds existed.
func folderKindOf(r *folderRecord) (folderKind, error) {
	switch r.Kind {
	case "", "git":
		return gitFolder{}, nil
	case "overlay":
		return overlayFolder{}, nil
	}
	return nil, fmt.Errorf("folder %s: its record names kind %q, and this release knows only \"git\" and \"overlay\"", r.ID, clipClient(r.Kind))
}

// folderKindForBase is the kind a new folder of a base of KIND gets. A base's
// kind is the project record's (base_kind.go); the folder's is the kind's own
// name, so a base kind without a folder kind is refused here rather than
// recorded and found later.
func folderKindForBase(kind string) (folderKind, error) {
	k, err := folderKindOf(&folderRecord{Kind: kind})
	if err != nil {
		return nil, err
	}
	return k, nil
}

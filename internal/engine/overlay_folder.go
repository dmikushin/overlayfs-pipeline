package engine

// The overlay kind of a folder (OVERLAY-DESIGN O2): a folder whose base is a
// set of versions materialized from an overlay -- no repository of its own, no
// rechain following a published line, no shadow that could carry its git state.
// Its record names the version it was created on (Generation, the base's own
// version key, opaque here) and pins the layers it mounts (Lowers).
//
// O2 is the plumbing: the kind exists, the record is written with it when the
// base's kind is overlay (O3), and every generic path asks folderKindOf instead
// of testing the repository. What makes such a folder durable -- a shadow
// through the fork's own snapshot operation, a restore after a store loss --
// is O4; until then its Tick keeps nothing current and its RestoreLost
// rebuilds nothing, which is why neither is allowed to be the git kind's.

import (
	"context"
	"encoding/json"
	"os"
)

// overlayFolder is the overlay kind (folder_kind.go).
type overlayFolder struct{}

func (overlayFolder) Kind() string { return "overlay" }

func (overlayFolder) AgentGit() bool { return false }

// Prepare makes the folder's store. There is no repository to build and
// nothing to materialize: the lowers are the base version's own layers, pinned
// in the record at create (O3).
func (overlayFolder) Prepare(cfg *Config, r *folderRecord, fov string) error {
	if err := folderPrepareDirs(cfg, r); err != nil {
		return err
	}
	// The job reports through stdout (folderJob unmarshals it): nothing is
	// materialized, the folder's layers are the version's own.
	return json.NewEncoder(os.Stdout).Encode(map[string]any{"mode": "prepare", "written": []string{}})
}

// ClassifierOptions: the same options as any folder without a repository (the
// trash classifier must not read the agent's upper as git's).
func (overlayFolder) ClassifierOptions(r *folderRecord) string { return folderClassifierOptions(r) }

// Stamp is the newest change of the folder's work: its upper, and only its
// upper -- an overlay folder has no repository, no shadow and no delivered
// pack whose change would mean work (folderStamp reads those only for a folder
// that has them).
func (overlayFolder) Stamp(r *folderRecord) int64 { return folderStamp(r) }

// Tick keeps nothing current at O2: the folder's runtime is its lowers and its
// upper, and nothing of it is recorded elsewhere. O4 adds the shadow through
// the fork's snapshot operation.
func (overlayFolder) Tick(ctx context.Context, cfg *Config, r *folderRecord) (map[string]any, error) {
	return map[string]any{"id": r.ID, "kind": "overlay"}, nil
}

// RestoreLost is not the git kind's: a folder whose store went is neither
// rebuilt from a shadow it does not have nor declared lost (O4 decides what a
// lost overlay folder is). The entry says so and the record is left alone.
func (overlayFolder) RestoreLost(ctx context.Context, cfg *Config, r *folderRecord, why string) (map[string]any, error) {
	return map[string]any{"id": r.ID, "kind": "overlay", "restore": "deferred: an overlay folder has no shadow to rebuild it from yet (O4); its store went with " + why}, nil
}

// Clean: nothing of an overlay folder's runtime can be rebuilt from what the
// engine keeps, so no idle overlay folder is clean and the reaper keeps it.
func (overlayFolder) Clean(ctx context.Context, cfg *Config, r *folderRecord) (bool, string, error) {
	return false, "an overlay folder has no shadow to rebuild its runtime from yet (O4)", nil
}

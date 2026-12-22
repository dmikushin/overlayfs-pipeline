package engine

// The overlay kind of a folder (OVERLAY-DESIGN O2): a folder whose base is a
// set of versions materialized from an overlay -- no repository of its own, no
// rechain following a published line, no shadow that could carry its git state.
// Its record names the version it was created on (Generation, the base's own
// version key, opaque here) and pins the layers it mounts (Lowers).
//
// The kind exists, the record is written with it when the base's kind is
// overlay (O3), and every generic path asks folderKindOf instead of testing the
// repository. What makes such a folder durable (O4) is overlay_snapshot.go: the
// fork's own snapshots of the upper.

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

// Tick keeps the snapshot of the upper current.
func (overlayFolder) Tick(ctx context.Context, cfg *Config, r *folderRecord) (map[string]any, error) {
	return overlayTick(ctx, cfg, r)
}

// RestoreLost is not the git kind's: the folder comes back on the version it is
// pinned to, with the upper of its last snapshot.
func (overlayFolder) RestoreLost(ctx context.Context, cfg *Config, r *folderRecord, why string) (map[string]any, error) {
	return overlayRestoreLost(ctx, cfg, r, why)
}

// Clean: nothing in the upper is work. A snapshot does not make a folder with
// work clean: nothing brings a removed folder back by itself.
func (overlayFolder) Clean(ctx context.Context, cfg *Config, r *folderRecord) (bool, string, error) {
	return overlayClean(r)
}

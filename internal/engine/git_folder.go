package engine

// The git kind of a folder (OVERLAY-DESIGN O1): a folder whose base versions
// are snapshots of commits, with a repository of its own, a shadow that keeps
// its git state and a rechain that follows the published line. Its code lives
// in folder_rechain_go.go, folder_restore_go.go, folder_gitstate_go.go,
// folder_gitview.go, folder_repo.go and folder_shadow.go; this file is the
// kind's entry.

import (
	"context"
)

func (gitFolder) Kind() string { return "git" }

func (gitFolder) AgentGit() bool { return true }

func (gitFolder) Prepare(cfg *Config, r *folderRecord, fov string) error {
	return gitPrepare(cfg, r, fov)
}

func (gitFolder) ClassifierOptions(r *folderRecord) string {
	return folderClassifierOptions(r)
}

func (gitFolder) Stamp(r *folderRecord) int64 {
	return folderStamp(r)
}

// Tick: the git kind's pass over an idle folder - the shadow when the folder
// changed, the reaper's clean test when it is idle.
func (gitFolder) Tick(ctx context.Context, cfg *Config, r *folderRecord) (map[string]any, error) {
	return gitTick(ctx, cfg, r)
}

func (gitFolder) RestoreLost(ctx context.Context, cfg *Config, r *folderRecord, why string) (map[string]any, error) {
	return folderRestoreLost(ctx, cfg, r, why)
}

func (gitFolder) Clean(ctx context.Context, cfg *Config, r *folderRecord) (bool, string, error) {
	return gitClean(ctx, cfg, r)
}

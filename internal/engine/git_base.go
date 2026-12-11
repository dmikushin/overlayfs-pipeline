package engine

// The git kind of a base: a base whose versions are snapshots of commits of
// its canonical repository (git_source.go, modules.go, volume_source.go's
// repository steps). O1 replaces generationOf with gitBase.Generation and
// sends the sweep roots and the warm size through the kind; the rest of the
// git-only code stays where it is until the overlay kind needs it elsewhere.

import (
	"context"
	"fmt"
	"strings"

	"github.com/containerd/containerd/v2/core/snapshots"
)

func (gitBase) Kind() string { return "git" }

// Generation is the snapshot of the nearest first-parent ancestor of the
// base's published line that has one, in the project's current epoch: the
// generation of the current version. "" when nothing is published.
func (gitBase) Generation(ctx context.Context, p *project, records map[string]snapshots.Info) (string, error) {
	return generationOf(ctx, p, records)
}

// Roots: the generation alone. A git folder is rechained onto the published
// line, never onto an older commit, so no folder of a git base keeps a
// version the generation does not reach (the chain's commits are ancestors
// of it, or in the folder's own repository).
func (b gitBase) Roots(ctx context.Context, p *project, records map[string]snapshots.Info) ([]string, error) {
	gen, err := b.Generation(ctx, p, records)
	if err != nil {
		return nil, err
	}
	if gen == "" {
		return nil, nil
	}
	return []string{gen}, nil
}

// WarmSize: the stored usage of the base's warm tree, the generation snapshot
// a fresh folder is seeded from (spaceloop.go:warmSize, the first-time
// reservation). 0 when the base has no generation or the store cannot say.
func (b gitBase) WarmSize(ctx context.Context, p *project, records map[string]snapshots.Info) uint64 {
	sn, closeConn, err := dial(p.cfg)
	if err != nil {
		return 0
	}
	defer closeConn()
	rctx, cancel := context.WithTimeout(ctx, p.cfg.readonlyPluginTimeout())
	defer cancel()
	gen, err := b.Generation(rctx, p, records)
	if err != nil || gen == "" {
		return 0
	}
	for _, name := range []string{gen, "flat-" + gen} {
		if _, ok := records[name]; ok {
			if usage, err := sn.Usage(rctx, name); err == nil {
				return uint64(max(usage.Size, 0))
			}
		}
	}
	return 0
}

// generationOf is the snapshot of the nearest first-parent ancestor of the
// published line with one in the project's current epoch; "" when nothing is
// published. Reached through gitBase.Generation.
func generationOf(ctx context.Context, p *project, records map[string]snapshots.Info) (string, error) {
	// Bounded by ctx (a sweep's sweep_timeout_seconds): a hung git ends with it.
	if err := sessionCommandContext(ctx, "git", "-C", p.repo, "rev-parse", "--verify", "--quiet", publishedRef).Run(); err != nil {
		if ctx.Err() != nil {
			return "", ctx.Err()
		}
		return "", nil // nothing published
	}
	out, err := sessionCommandContext(ctx, "git", "-C", p.repo, "rev-list", "--first-parent", "--max-count=256", publishedRef, "--").Output()
	if err != nil {
		return "", fmt.Errorf("project %s: list the history of %s: %w", p.name, publishedRef, err)
	}
	for _, oid := range strings.Fields(string(out)) {
		name := p.prefix(p.state.Epoch) + oid
		for _, candidate := range []string{name, "flat-" + name} {
			if info, ok := records[candidate]; ok && info.Kind == snapshots.KindCommitted {
				return name, nil
			}
		}
	}
	return "", nil
}

// PurgePaths: the canonical repository, the mirrors of its submodules and the
// paths every kind shares (the project record, its claim, the shadow
// repository and the folder-private directory).
func (gitBase) PurgePaths(cfg *Config, p *project) []string {
	return []string{p.repo, p.recordPath(), p.modulesDir(), p.liveModulesDir(), claimPath(cfg, p.name),
		cfg.shadowRepo(p.name), cfg.shadowRepo(p.name) + ".lock", cfg.folderPrivate(p.name)}
}

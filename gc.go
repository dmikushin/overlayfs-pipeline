package main

import (
	"context"
	"errors"
	"fmt"
	"maps"
	"os"
	"path/filepath"
	"slices"
	"strings"

	"golang.org/x/sys/unix"

	"github.com/containerd/containerd/v2/core/snapshots"
	"github.com/containerd/errdefs"
)

// resolveRoot maps a protected name to the snapshot builds actually use: a
// committed flat-<name> checkpoint supersedes the layered chain under name.
func resolveRoot(records map[string]snapshots.Info, name string) string {
	if info, ok := records["flat-"+name]; ok && info.Kind == snapshots.KindCommitted && info.Parent == "" {
		return "flat-" + name
	}
	return name
}

// sweepPlan is the outcome of classifying every record.
type sweepPlan struct {
	keep    map[string]string // name -> reason
	order   []string          // leaf-first removal order
	leases  map[string]*os.File
	records map[string]snapshots.Info
}

func (p *sweepPlan) close() {
	for _, lease := range p.leases {
		if lease != nil {
			lease.Close()
		}
	}
}

// rootNames collects what a sweep protects: explicit roots, config protect,
// named roots (`root`) and the published head. Callers hold the maintenance
// lock, so a named root cannot change while a plan is made from it.
func rootNames(cfg *Config, extra []string) ([]string, error) {
	roots := slices.Clone(extra)
	roots = append(roots, cfg.Protect...)
	named, err := namedRoots(cfg)
	if err != nil {
		return nil, err
	}
	for _, name := range cfg.RequiredRoots {
		if _, ok := named[name]; !ok {
			return nil, fmt.Errorf("required named root %s is missing from %s; nothing is removed until it is set again with `root %s SNAPSHOT` (for overlay-land: --seed)", name, cfg.rootDir(), name)
		}
	}
	for _, name := range slices.Sorted(maps.Keys(named)) {
		roots = append(roots, named[name])
	}
	head, err := readHead(cfg.State)
	if err != nil {
		return nil, err
	}
	if head != "" {
		roots = append(roots, head)
	}
	return roots, nil
}

// planSweep must run under the exclusive maintenance lock. A missing or
// non-committed root fails the whole plan (fail closed).
func planSweep(ctx context.Context, cfg *Config, sn snapshots.Snapshotter, roots []string, everything bool) (_ *sweepPlan, err error) {
	plan := &sweepPlan{keep: map[string]string{}, leases: map[string]*os.File{}, records: map[string]snapshots.Info{}}
	defer func() {
		if err != nil {
			plan.close()
		}
	}()
	if err := sn.Walk(ctx, func(_ context.Context, info snapshots.Info) error { plan.records[info.Name] = info; return nil }); err != nil {
		return nil, fmt.Errorf("walk snapshots: %w", err)
	}
	// A project's published line protects the snapshot of its tip (or its
	// nearest first-parent ancestor with one), derived here from the canonical
	// repository, so no stale named root can expose it.
	generations, err := projectGenerations(cfg, plan.records)
	if err != nil {
		return nil, err
	}
	roots = append(slices.Clone(roots), generations...)
	if len(roots) == 0 && !everything {
		return nil, errors.New("sweep has no roots (no head, no config protect, no project generation, no arguments); refusing to reclaim every unleased snapshot without -everything")
	}
	var protect func(string, string) error
	protect = func(name, reason string) error {
		if name == "" {
			return nil
		}
		if _, done := plan.keep[name]; done {
			return nil
		}
		info, ok := plan.records[name]
		if !ok {
			return fmt.Errorf("protected snapshot or ancestor %q is missing; refusing deletion", name)
		}
		plan.keep[name] = reason
		return protect(info.Parent, "ancestor of "+name)
	}
	for _, root := range roots {
		name := resolveRoot(plan.records, root)
		if plan.records[name].Kind != snapshots.KindCommitted {
			return nil, fmt.Errorf("protected root %q is not committed or missing; refusing deletion", root)
		}
		if err := protect(name, "root "+root); err != nil {
			return nil, err
		}
	}
	names := make([]string, 0, len(plan.records))
	for name := range plan.records {
		names = append(names, name)
	}
	slices.Sort(names)
	for _, name := range names {
		info := plan.records[name]
		key := leaseKey(name)
		if _, probed := plan.leases[key]; !probed {
			path := leasePath(cfg, name)
			held, file, err := probeLease(path)
			if err != nil {
				return nil, fmt.Errorf("probe lease %s: %w", path, err)
			}
			if held || file != nil {
				plan.leases[key] = file // nil file = held by a live process
			}
		}
		lease, known := plan.leases[key]
		if base, ok := strings.CutPrefix(name, "flat-"); ok && !(known && lease == nil) {
			// A checkpoint is the same generation as the name it flattens:
			// a pin on that name protects it.
			if held, file, err := probeLease(leasePath(cfg, base)); err != nil {
				return nil, fmt.Errorf("probe lease of %s: %w", base, err)
			} else {
				if file != nil {
					file.Close()
				}
				if held {
					known, lease = true, nil
				}
			}
		}
		switch {
		case known && lease == nil:
			if err := protect(name, "lease held"); err != nil {
				return nil, err
			}
		case info.Kind == snapshots.KindCommitted:
		case managedName.MatchString(name):
			// Abandoned transient of a dead build, checkpoint, archive or restore.
		default:
			logger.Warn("unmanaged non-committed snapshot kept", "snapshot", name, "kind", info.Kind.String())
			if err := protect(name, "unmanaged "+info.Kind.String()); err != nil {
				return nil, err
			}
		}
	}
	children := map[string]int{}
	for _, info := range plan.records {
		if info.Parent != "" {
			if _, ok := plan.records[info.Parent]; !ok {
				return nil, fmt.Errorf("snapshot %q has missing parent %q", info.Name, info.Parent)
			}
			children[info.Parent]++
		}
	}
	remaining := map[string]bool{}
	for _, name := range names {
		if _, kept := plan.keep[name]; !kept {
			remaining[name] = true
		}
	}
	for len(remaining) != 0 {
		progress := false
		for _, name := range names {
			if !remaining[name] || children[name] != 0 {
				continue
			}
			children[plan.records[name].Parent]--
			delete(remaining, name)
			plan.order = append(plan.order, name)
			progress = true
		}
		if !progress {
			return nil, errors.New("cannot resolve leaf-first removal order")
		}
	}
	return plan, nil
}

type sweepResult struct {
	Kept, Eligible, Removed, Failed, LeasesRemoved int
}

// sweep reclaims every snapshot not reachable from a root or a held lease.
// It holds the maintenance lock exclusively for its whole duration; builds
// wait for it only around Prepare and Commit, never for a build to finish.
// A removal failure does not abort the sweep: the failed record's ancestors
// are skipped, the rest proceeds, and every failure is reported.
func sweep(ctx context.Context, cfg *Config, sn snapshots.Snapshotter, extraRoots []string, apply, everything bool, show func(string)) (sweepResult, error) {
	var result sweepResult
	lock, err := lockMaintenance(cfg, unix.LOCK_EX)
	if err != nil {
		return result, err
	}
	defer lock.Close()
	roots, err := rootNames(cfg, extraRoots)
	if err != nil {
		return result, err
	}
	plan, err := planSweep(ctx, cfg, sn, roots, everything)
	if err != nil {
		return result, err
	}
	defer plan.close()
	result.Kept, result.Eligible = len(plan.keep), len(plan.order)
	logger.Info("sweep planned", "roots", strings.Join(roots, ","), "kept", result.Kept, "eligible", result.Eligible, "apply", apply)
	blocked := map[string]bool{}
	var failures []error
	for _, name := range plan.order {
		info := plan.records[name]
		if show != nil {
			show(name)
		}
		if !apply {
			continue
		}
		if blocked[name] {
			blocked[info.Parent] = true
			continue
		}
		if err := sn.Remove(ctx, name); err != nil && !errdefs.IsNotFound(err) {
			logger.Error("sweep removal failed; ancestors skipped", "snapshot", name, "kind", info.Kind.String(), "error", err)
			failures = append(failures, fmt.Errorf("remove %q: %w", name, err))
			blocked[info.Parent] = true
			result.Failed++
			continue
		}
		result.Removed++
		delete(plan.records, name)
		logger.Info("snapshot removed", "snapshot", name, "kind", info.Kind.String(), "parent", info.Parent)
	}
	if apply {
		result.LeasesRemoved = pruneLeases(cfg, plan)
		if err := cleanupBackend(ctx, sn); err != nil {
			failures = append(failures, err)
		}
		if err := writeAtomic(filepath.Join(cfg.State, "maintenance.stamp"), []byte(fmt.Sprintln(os.Getpid()))); err != nil {
			failures = append(failures, fmt.Errorf("record maintenance stamp: %w", err))
		}
	}
	logger.Info("sweep finished", "kept", result.Kept, "eligible", result.Eligible, "removed", result.Removed, "failed", result.Failed, "leases_removed", result.LeasesRemoved, "apply", apply)
	return result, errors.Join(failures...)
}

// pruneLeases removes free lease files whose snapshots no longer exist.
// Holders verify the inode after locking, so unlinking a free lease is safe.
func pruneLeases(cfg *Config, plan *sweepPlan) int {
	entries, err := os.ReadDir(cfg.leaseDir())
	if err != nil {
		return 0
	}
	live := map[string]bool{}
	for name := range plan.records {
		live[leaseKey(name)] = true
	}
	removed := 0
	for _, entry := range entries {
		key, ok := strings.CutSuffix(entry.Name(), ".lease")
		if !ok || live[key] {
			continue
		}
		path := filepath.Join(cfg.leaseDir(), entry.Name())
		file := plan.leases[key]
		if file == nil {
			held, probed, err := probeLease(path)
			if err != nil || held || probed == nil {
				continue
			}
			defer probed.Close()
		}
		if os.Remove(path) == nil {
			removed++
		}
	}
	return removed
}

// cleanupBackend asks the plugin to reclaim directories that have no record.
func cleanupBackend(ctx context.Context, sn snapshots.Snapshotter) error {
	cleaner, ok := sn.(snapshots.Cleaner)
	if !ok {
		return nil
	}
	if err := cleaner.Cleanup(ctx); err != nil {
		return fmt.Errorf("backend cleanup: %w", err)
	}
	return nil
}

func list(ctx context.Context, sn snapshots.Snapshotter, usage bool) error {
	var infos []snapshots.Info
	if err := sn.Walk(ctx, func(_ context.Context, info snapshots.Info) error { infos = append(infos, info); return nil }); err != nil {
		return fmt.Errorf("walk snapshots: %w", err)
	}
	slices.SortFunc(infos, func(a, b snapshots.Info) int { return strings.Compare(a.Name, b.Name) })
	for _, info := range infos {
		if !usage {
			fmt.Printf("%s\t%s\t%s\n", info.Name, info.Kind, info.Parent)
			continue
		}
		u, err := sn.Usage(ctx, info.Name)
		if err != nil {
			return fmt.Errorf("usage of %q: %w", info.Name, err)
		}
		fmt.Printf("%s\t%s\t%s\t%d\t%d\n", info.Name, info.Kind, info.Parent, u.Size, u.Inodes)
	}
	return nil
}

// safeRemove deletes one committed leaf that no root or held lease protects.
// Without apply it only reports what it would do.
func safeRemove(ctx context.Context, cfg *Config, sn snapshots.Snapshotter, name string, apply bool) error {
	lock, err := lockMaintenance(cfg, unix.LOCK_EX)
	if err != nil {
		return err
	}
	defer lock.Close()
	records := map[string]snapshots.Info{}
	if err := sn.Walk(ctx, func(_ context.Context, info snapshots.Info) error { records[info.Name] = info; return nil }); err != nil {
		return fmt.Errorf("walk snapshots: %w", err)
	}
	info, ok := records[name]
	if !ok {
		return fmt.Errorf("remove: snapshot %q does not exist", name)
	}
	if info.Kind != snapshots.KindCommitted {
		return fmt.Errorf("remove refuses non-committed snapshot %q (%s); abandoned transients are reclaimed by sweep", name, info.Kind)
	}
	roots, err := rootNames(cfg, nil)
	if err != nil {
		return err
	}
	generations, err := projectGenerations(cfg, records)
	if err != nil {
		return err
	}
	for _, root := range append(roots, generations...) {
		if name == root || name == resolveRoot(records, root) {
			return fmt.Errorf("remove refuses %q: it is protected root %q (head, config protect, named root or project generation)", name, root)
		}
	}
	for _, other := range records {
		if other.Parent == name {
			return fmt.Errorf("remove refuses %q: it is the parent of %q; remove leaves first or use sweep", name, other.Name)
		}
	}
	path := leasePath(cfg, name)
	held, lease, err := probeLease(path)
	if err != nil {
		return err
	}
	if held {
		holders := "unknown"
		if file, err := os.Open(path); err == nil {
			holders = lockHolders(file)
			file.Close()
		}
		return fmt.Errorf("remove refuses %q: lease %s is held by pids %s", name, path, holders)
	}
	if lease != nil {
		defer lease.Close()
	}
	if !apply {
		fmt.Printf("would remove %s (committed leaf, unprotected); rerun with -apply\n", name)
		return nil
	}
	if err := sn.Remove(ctx, name); err != nil {
		return fmt.Errorf("remove snapshot %q: %w", name, err)
	}
	if lease != nil {
		_ = os.Remove(path)
	}
	logger.Info("snapshot removed", "snapshot", name, "parent", info.Parent)
	fmt.Println("removed", name)
	return cleanupBackend(ctx, sn)
}

// namedRoots reads state/roots: one file per root name holding the snapshot
// it protects. An adapter keeps the snapshot of each published ref there, so
// every sweep protects the current tip, not the tip its caller saw earlier.
func namedRoots(cfg *Config) (map[string]string, error) {
	entries, err := os.ReadDir(cfg.rootDir())
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, fmt.Errorf("read named roots: %w", err)
	}
	roots := map[string]string{}
	for _, entry := range entries {
		if strings.HasPrefix(entry.Name(), ".") {
			continue
		}
		data, err := os.ReadFile(filepath.Join(cfg.rootDir(), entry.Name()))
		if err != nil {
			return nil, fmt.Errorf("read named root %s: %w", entry.Name(), err)
		}
		snapshot := strings.TrimSpace(string(data))
		if snapshot == "" {
			return nil, fmt.Errorf("named root %s is empty; set it with `root %s SNAPSHOT`", entry.Name(), entry.Name())
		}
		roots[entry.Name()] = snapshot
	}
	return roots, nil
}

// setRoot points named root NAME at a committed snapshot. It waits for a
// running sweep (shared maintenance lock), so the sweep either planned with
// the old root while the caller still leased the new snapshot, or plans with
// the new root.
func setRoot(ctx context.Context, cfg *Config, sn snapshots.Snapshotter, name, snapshot string) error {
	lock, err := lockMaintenance(cfg, unix.LOCK_SH)
	if err != nil {
		return err
	}
	defer lock.Close()
	info, err := sn.Stat(ctx, snapshot)
	if err != nil {
		return fmt.Errorf("root %s: inspect %q: %w", name, snapshot, err)
	}
	if info.Kind != snapshots.KindCommitted {
		return fmt.Errorf("root %s: %q is %s, not committed", name, snapshot, info.Kind)
	}
	if err := os.MkdirAll(cfg.rootDir(), 0700); err != nil {
		return err
	}
	if err := writeAtomic(filepath.Join(cfg.rootDir(), name), []byte(snapshot+"\n")); err != nil {
		return fmt.Errorf("root %s: %w", name, err)
	}
	logger.Info("named root set", "root", name, "snapshot", snapshot)
	return nil
}

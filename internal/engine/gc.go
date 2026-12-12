package engine

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"time"

	"golang.org/x/sys/unix"
	"google.golang.org/grpc/codes"
	grpcstatus "google.golang.org/grpc/status"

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
	generations, err := projectGenerations(ctx, cfg, plan.records)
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
	// The views the folder records name are roots too, by name. A view is the
	// identity of a folder's mount: only its record names it, so a sweep that
	// did not read the records would keep it by accident -- the default branch
	// below, as an "unmanaged non-committed snapshot" it does not understand,
	// with a Warn on every pass. Reading the records makes the protection the
	// engine intends (the record is the reference, and a record whose view went
	// is what folderRestoreLost handles), and leaves the default branch for
	// snapshots nothing here references.
	views, err := folderViews(cfg)
	if err != nil {
		return nil, err
	}
	for view, id := range views {
		if _, ok := plan.records[view]; !ok {
			continue // the record names a view the store no longer has
		}
		if err := protect(view, "folder "+id+" view"); err != nil {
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
		case views[name] != "":
			// A folder record references this view: kept above, by name, with the
			// folder in the reason. Not the default branch's accident.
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
	Left                                           int // eligible but not reached before sweep_timeout_seconds
}

// sweepBatch bounds how long one sweep batch holds the maintenance lock
// exclusively: past it the batch releases the lock (after at least one
// removal), so builds waiting around Prepare and Commit go first, and the
// next batch plans again from the records and roots of that moment.
const sweepBatch = 200 * time.Millisecond

// sweepYield is the pause between batches: longer than the 20 ms poll of a
// waiting flockWithin, so a waiting build takes the lock before the next batch.
const sweepYield = 60 * time.Millisecond

// sweep reclaims every snapshot not reachable from a root or a held lease.
// It works in batches: each takes the maintenance lock exclusively, plans
// from scratch (roots, records, leases) and removes leaf-first until
// sweepBatch has passed, then releases the lock; a build therefore waits for
// at most one batch (plus one removal), never for the whole sweep. A removal
// failure does not abort the sweep: the failed record's ancestors are
// skipped, the rest proceeds, and every failure is reported. A record that
// gained a child since the plan (a build prepared on it between batches) is
// kept, not failed.
func sweep(ctx context.Context, cfg *Config, sn snapshots.Snapshotter, extraRoots []string, apply, everything bool, show func(string)) (sweepResult, error) {
	var result sweepResult
	// A sweep is bounded: past sweep_timeout_seconds it stops removing
	// (snapshot RPCs and git subprocesses included) and reports what it
	// left (exit 75); the next sweep continues. Not bounded: local
	// filesystem calls (record, lock and lease files), which do not hang on
	// a healthy filesystem. Its log lines never block it (ops.go asyncWriter).
	bound := time.Duration(cfg.SweepTimeoutSeconds) * time.Second
	stopAt := time.Now().Add(bound)
	ctx, cancelBound := context.WithDeadline(ctx, stopAt)
	defer cancelBound()
	var failures []error
	skip := map[string]bool{} // failed or now in use: not tried again by this sweep
	for batch := 0; ; batch++ {
		if batch > 0 {
			time.Sleep(sweepYield)
		}
		lock, err := lockMaintenance(cfg, unix.LOCK_EX)
		if err != nil {
			return result, err
		}
		roots, err := rootNames(cfg, extraRoots)
		if err != nil {
			lock.Close()
			return result, err
		}
		plan, err := planSweep(ctx, cfg, sn, roots, everything)
		if err != nil {
			lock.Close()
			return result, err
		}
		if batch == 0 {
			result.Kept, result.Eligible = len(plan.keep), len(plan.order)
			logger.Info("sweep planned", "roots", strings.Join(roots, ","), "kept", result.Kept, "eligible", result.Eligible, "apply", apply)
			if show != nil {
				for _, name := range plan.order {
					show(name)
				}
			}
		}
		if !apply {
			plan.close()
			lock.Close()
			break
		}
		batchEnd := time.Now().Add(sweepBatch)
		blocked := map[string]bool{}
		removedNow, left := 0, 0
		for _, name := range plan.order {
			info := plan.records[name]
			if blocked[name] || skip[name] {
				blocked[info.Parent] = true
				continue
			}
			if removedNow > 0 && time.Now().After(batchEnd) {
				left++
				continue // the next batch, after builds waiting for the lock
			}
			err := error(nil)
			if ctx.Err() == nil && time.Now().Before(stopAt) {
				err = sn.Remove(ctx, name)
			}
			// Past the bound, or a removal cut by it (its RPC error may arrive
			// before the context reports the deadline): stop here.
			if ctx.Err() != nil || !time.Now().Before(stopAt) || errors.Is(err, context.DeadlineExceeded) || grpcstatus.Code(err) == codes.DeadlineExceeded || grpcstatus.Code(err) == codes.Canceled {
				result.Left = len(plan.order) - removedNow - len(skip)
				plan.close()
				logger.Warn("sweep stopped at its bound", "sweep_timeout_seconds", cfg.SweepTimeoutSeconds, "removed", result.Removed, "left", result.Left)
				// It did work: the stamp keeps admissions from sweeping on every build.
				_ = writeReserved(cfg, filepath.Join(cfg.State, "maintenance.stamp"), []byte(fmt.Sprintln(os.Getpid())))
				lock.Close()
				return result, refusal{fmt.Errorf("sweep stopped after sweep_timeout_seconds=%d: removed %d, left %d eligible snapshots for the next sweep",
					cfg.SweepTimeoutSeconds, result.Removed, result.Left)}
			}
			if err != nil && errdefs.IsFailedPrecondition(err) {
				logger.Info("sweep keeps a snapshot that gained a child since the plan", "snapshot", name, "error", err)
				skip[name], blocked[info.Parent] = true, true
				continue
			}
			if err != nil && !errdefs.IsNotFound(err) {
				logger.Error("sweep removal failed; ancestors skipped", "snapshot", name, "kind", info.Kind.String(), "error", err)
				failures = append(failures, fmt.Errorf("remove %q: %w", name, err))
				skip[name], blocked[info.Parent] = true, true
				result.Failed++
				continue
			}
			result.Removed++
			removedNow++
			killPoint("sweep-removed")
			delete(plan.records, name)
			logger.Info("snapshot removed", "snapshot", name, "kind", info.Kind.String(), "parent", info.Parent)
		}
		if left > 0 {
			plan.close()
			lock.Close()
			continue
		}
		result.LeasesRemoved = pruneLeases(cfg, plan)
		plan.close()
		if n := pruneFlatLocks(cfg); n > 0 {
			logger.Info("free checkpoint locks removed", "count", n)
		}
		if err := cleanupBackend(ctx, sn); err != nil {
			failures = append(failures, err)
		}
		if err := writeReserved(cfg, filepath.Join(cfg.State, "maintenance.stamp"), []byte(fmt.Sprintln(os.Getpid()))); err != nil {
			failures = append(failures, fmt.Errorf("record maintenance stamp: %w", err))
		}
		lock.Close()
		break
	}
	if apply {
		failures = append(failures, reclaimOverlayArchives(ctx, cfg, sn))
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
			killPoint("prune-lease-removed")
		}
	}
	return removed
}

// pruneFlatLocks removes state/locks/flat-*.lock files no checkpoint holds
// (B6: one was left per checkpointed parent, never removed). Holders lock
// through lockVerified, so unlinking a free one is safe.
func pruneFlatLocks(cfg *Config) int {
	entries, err := os.ReadDir(cfg.lockDir())
	if err != nil {
		return 0
	}
	removed := 0
	for _, entry := range entries {
		if !strings.HasPrefix(entry.Name(), "flat-") || !strings.HasSuffix(entry.Name(), ".lock") {
			continue
		}
		path := filepath.Join(cfg.lockDir(), entry.Name())
		held, probed, err := probeLease(path)
		if err != nil || held || probed == nil {
			continue
		}
		if os.Remove(path) == nil {
			removed++
		}
		probed.Close()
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
			fmt.Fprintf(clientStdout, "%s\t%s\t%s\n", info.Name, info.Kind, info.Parent)
			continue
		}
		u, err := sn.Usage(ctx, info.Name)
		if err != nil {
			return fmt.Errorf("usage of %q: %w", info.Name, err)
		}
		fmt.Fprintf(clientStdout, "%s\t%s\t%s\t%d\t%d\n", info.Name, info.Kind, info.Parent, u.Size, u.Inodes)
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
	generations, err := projectGenerations(ctx, cfg, records)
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
		fmt.Fprintf(clientStdout, "would remove %s (committed leaf, unprotected); rerun with -apply\n", name)
		return nil
	}
	if err := sn.Remove(ctx, name); err != nil {
		return fmt.Errorf("remove snapshot %q: %w", name, err)
	}
	killPoint("remove-snapshot-removed")
	if lease != nil {
		_ = os.Remove(path)
	}
	logger.Info("snapshot removed", "snapshot", name, "parent", info.Parent)
	fmt.Fprintln(clientStdout, "removed", name)
	return cleanupBackend(ctx, sn)
}

// folderViews: the view each folder record names, by view name, with the folder
// id as the value. A record that does not parse is not this pass's business
// (folderTick reports it, and a folder whose record is unreadable has no root
// here); it is skipped, so the view of such a folder falls to the default
// branch: kept, and Warned about, exactly as before this read existed.
func folderViews(cfg *Config) (map[string]string, error) {
	views := map[string]string{}
	files, err := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.json"))
	if err != nil {
		return nil, err
	}
	for _, path := range files {
		data, err := os.ReadFile(path)
		if err != nil {
			return nil, fmt.Errorf("sweep roots: read folder record %s: %w", path, err)
		}
		var r struct {
			ID   string `json:"id"`
			View string `json:"view"`
		}
		if json.Unmarshal(data, &r) != nil || r.View == "" {
			continue
		}
		views[r.View] = r.ID
	}
	return views, nil
}

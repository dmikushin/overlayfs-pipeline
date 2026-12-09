package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"

	"github.com/containerd/containerd/v2/core/mount"
	"github.com/containerd/containerd/v2/core/snapshots"
	"github.com/containerd/errdefs"
	"golang.org/x/sys/unix"
)

var errStaleHead = errors.New("stale generation")

// snapshotName restricts user-supplied names to what is safe as a lease or
// lock file name and cannot collide with managed transients.
var snapshotName = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._-]{0,200}$`)

func checkName(kind, name string) error {
	if !snapshotName.MatchString(name) || managedName.MatchString(name) {
		return usageError{fmt.Errorf("%s %q must match %s and must not use a managed prefix (build-, ckpt-, arch-, rest-)", kind, name, snapshotName)}
	}
	return nil
}

func readHead(state string) (string, error) {
	data, err := os.ReadFile(filepath.Join(state, "head"))
	if errors.Is(err, os.ErrNotExist) {
		return "", nil
	}
	if err != nil {
		return "", fmt.Errorf("read generation head: %w", err)
	}
	head := strings.TrimSpace(string(data))
	if head == "" {
		return "", fmt.Errorf("generation head file %s is empty; restore it with `restore -head` or remove it to reseed", filepath.Join(state, "head"))
	}
	return head, nil
}

type buildOptions struct {
	parent, name string
	publish      bool
	protect      []string
	args         []string
}

// admit decides whether a build may start. Maintenance never runs here:
// every maintenance_every-th admission, or low space (at most once per
// maintenance_min_interval_seconds), asks the background maintenance of the
// serving process (maintenance.go) for a sweep. A scheduled request is not
// waited for. Low space waits for the sweep at most admissionWait and says
// so; insufficient space after it refuses with exit 75, naming whether the
// sweep finished.
func admit(ctx context.Context, cfg *Config, sn snapshots.Snapshotter) error {
	if reason, err := os.ReadFile(cfg.pausedFile()); err == nil {
		return refusal{fmt.Errorf("admission paused by operator: %s (run `resume` to admit builds)", strings.TrimSpace(string(reason)))}
	} else if !errors.Is(err, os.ErrNotExist) {
		return fmt.Errorf("admission: read pause flag: %w", err)
	}
	due, err := countAdmission(cfg)
	if err != nil {
		return err
	}
	h, err := measure(ctx, cfg, sn)
	low := err != nil || h.shortfall(cfg, 0) != ""
	waited := ""
	if due || low {
		reason := "scheduled"
		if low {
			reason = "low space"
		}
		if low && !due && !maintenanceIntervalElapsed(cfg) {
			logger.Warn("low space; sweep skipped, last sweep is more recent than maintenance_min_interval_seconds", "interval_s", cfg.MaintenanceMinIntervalSeconds)
		} else {
			asked := time.Now()
			logger.Info("automatic maintenance", "reason", reason, "where", "background")
			if rerr := requestMaintenance(cfg, reason); rerr != nil {
				logger.Warn("automatic maintenance failed; admission continues on the space check", "error", rerr)
			} else if low {
				bound := admissionWait(cfg)
				logger.Info("admission waits for the background sweep (low space)", "bound_s", bound.Seconds())
				if done := waitMaintenance(cfg, asked, bound); done {
					waited = fmt.Sprintf("background sweep finished after %s", time.Since(asked).Round(time.Millisecond))
				} else {
					waited = fmt.Sprintf("background sweep not finished within %s (admission does not wait longer)", bound)
				}
				logger.Info("admission waited for the background sweep", "result", waited)
				h, err = measure(ctx, cfg, sn)
			}
		}
	}
	if err != nil {
		return refusal{fmt.Errorf("admission refused: %w", err)}
	}
	if short := h.shortfall(cfg, 0); short != "" {
		account := spaceAccount(ctx, cfg, sn, h)
		if waited != "" {
			account += "; " + waited
		}
		return refusal{fmt.Errorf("admission refused (space): %s; %s", short, account)}
	}
	return nil
}

// spaceAccount says where the space went, so a refusal names what a sweep
// can and cannot reclaim: the snapshot store's own bytes, the part of the
// quota used outside the store, and when the store was last swept.
func spaceAccount(ctx context.Context, cfg *Config, sn snapshots.Snapshotter, h headroom) string {
	store, err := backendUsage(ctx, sn)
	if err != nil {
		return fmt.Sprintf("snapshot store usage unknown: %v", err)
	}
	parts := []string{fmt.Sprintf("snapshot store holds %d bytes", store)}
	if h.QuotaChecked && h.QuotaUsed > store {
		parts = append(parts, fmt.Sprintf("%d bytes of the user quota are used outside the store and no sweep can reclaim them", h.QuotaUsed-store))
	}
	if info, err := os.Stat(filepath.Join(cfg.State, "maintenance.stamp")); err == nil {
		parts = append(parts, fmt.Sprintf("last sweep %s ago (maintenance_min_interval_seconds=%d)", time.Since(info.ModTime()).Round(time.Second), cfg.MaintenanceMinIntervalSeconds))
	}
	return strings.Join(parts, ", ")
}

func countAdmission(cfg *Config) (bool, error) {
	if err := os.MkdirAll(cfg.lockDir(), 0700); err != nil {
		return false, err
	}
	lock, err := os.OpenFile(filepath.Join(cfg.lockDir(), "admission.lock"), os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return false, fmt.Errorf("admission: open counter lock: %w", err)
	}
	defer lock.Close()
	if err := flockWithin(lock, unix.LOCK_EX, cfg.lockTimeout(), "admission counter"); err != nil {
		return false, err
	}
	path := filepath.Join(cfg.State, "admissions")
	count, valid, err := atoiFile(path)
	if err != nil {
		return false, fmt.Errorf("admission: read counter: %w", err)
	}
	if !valid {
		logger.Warn("invalid admission counter; resetting and scheduling maintenance", "path", path)
		count = 0
	}
	due := count%cfg.MaintenanceEvery == 0
	if err := writeAtomic(path, []byte(fmt.Sprintln((count+1)%cfg.MaintenanceEvery))); err != nil {
		return false, fmt.Errorf("admission: write counter: %w", err)
	}
	return due, nil
}

func maintenanceIntervalElapsed(cfg *Config) bool {
	info, err := os.Stat(filepath.Join(cfg.State, "maintenance.stamp"))
	return err != nil || time.Since(info.ModTime()) >= time.Duration(cfg.MaintenanceMinIntervalSeconds)*time.Second
}

func runBuild(ctx context.Context, cfg *Config, o buildOptions) error {
	sn, closeConn, err := dial(cfg)
	if err != nil {
		return err
	}
	defer closeConn()
	// Reject an unusable invocation before admission can sweep or count it.
	if _, _, _, err := resolveBuild(ctx, cfg, sn, o); err != nil {
		return err
	}
	// The build's own base and its -protect names are pinned (shared
	// leases) for the whole build: a background sweep keeps what is pinned.
	protect := o.protect
	if o.parent != "" {
		protect = append(protect, o.parent)
	}
	for _, name := range protect {
		pin, err := acquireLease(cfg, name, unix.LOCK_SH)
		if err != nil {
			return fmt.Errorf("pin %q for the build: %w", name, err)
		}
		defer pin.Close()
	}
	if err := admit(ctx, cfg, sn); err != nil {
		return err
	}
	if o.publish {
		// Depth-1 base reservation: one publisher at a time reads head, builds
		// on it and publishes, so concurrent publishers queue instead of losing
		// the compare-and-swap. The wait is bounded and names the holder.
		r, err := reserve(ctx, cfg)
		if err != nil {
			return err
		}
		defer r.release()
	}
	id := newID()
	active := "build-" + id
	log := logger.With("build", active)
	lease, err := acquireLease(cfg, active, unix.LOCK_EX)
	if err != nil {
		return fmt.Errorf("acquire build lease: %w", err)
	}
	defer lease.Close()
	// Runs last: drop the lease file once the active record is gone.
	defer func() {
		if active == "" {
			killPoint("build-lease-left")
			_ = os.Remove(lease.Name())
		}
	}()
	if o.name != "" {
		// Shared: the caller may pin the same name until it publishes.
		pin, err := acquireLease(cfg, o.name, unix.LOCK_SH)
		if err != nil {
			active = ""
			return fmt.Errorf("pin %q: %w", o.name, err)
		}
		defer pin.Close()
	}
	maint, err := lockMaintenance(cfg, unix.LOCK_SH)
	if err != nil {
		active = ""
		return err
	}
	physical, parent, compact, err := resolveBuild(ctx, cfg, sn, o)
	if err == nil && compact {
		maint.Close()
		maint = nil
		if _, err = checkpoint(ctx, cfg, sn, parent); err == nil {
			if maint, err = lockMaintenance(cfg, unix.LOCK_SH); err == nil {
				physical, parent, compact, err = resolveBuild(ctx, cfg, sn, o)
				if err == nil && compact {
					err = fmt.Errorf("checkpoint of %q vanished before prepare", parent)
				}
			}
		}
	}
	if err != nil {
		if maint != nil {
			maint.Close()
		}
		active = ""
		return err
	}
	// Registered before Prepare: when this build is cancelled while the
	// server completes Prepare, the server holds an Active snapshot under
	// this build's name although Prepare returned an error here.
	defer func() {
		if active == "" {
			return
		}
		cleanup, cancel := context.WithTimeout(context.Background(), cfg.cleanupTimeout())
		defer cancel()
		if rerr := sn.Remove(cleanup, active); rerr != nil && !errdefs.IsNotFound(rerr) {
			log.Error("remove active snapshot failed; the next sweep reclaims it once this lease is released", "error", rerr)
			return
		}
		active = ""
	}()
	// Prepare runs to its end even when this build is cancelled meanwhile:
	// the server may create the snapshot after a cancelled client gave up
	// waiting, and the removal registered above must come after that.
	log.Info("preparing build", "parent", parent, "layer", physical)
	prepareCtx, cancelPrepare := context.WithTimeout(context.WithoutCancel(ctx), cfg.lockTimeout())
	mounts, err := sn.Prepare(prepareCtx, active, physical)
	cancelPrepare()
	if err == nil && testHook("FAULT") == "after-prepare" {
		err = fmt.Errorf("injected fault after Prepare (test hook FAULT=after-prepare)")
	}
	maint.Close()
	if err != nil {
		return fmt.Errorf("prepare build from %q (layer %q): %w", parent, physical, err)
	}
	log.Info("build prepared", "parent", parent, "layer", physical, "commit", o.name, "publish", o.publish)
	killPoint("vfolder-prepared")
	// Test builds: the mount worker cannot reach the KILL_ONCE directory
	// after its pivot, so the once-only claim of its point is made here.
	if testHook("KILL_AT") == "vfolder-mounted" {
		claimed := killOnceClaim("vfolder-mounted")
		os.Unsetenv(testHookPrefix + "KILL_ONCE")
		if !claimed {
			os.Unsetenv(testHookPrefix + "KILL_AT")
		}
	}
	// A verification folder (forkmount.go): the fork mounts the chain.
	folder, err := cfg.forkMounts(mounts)
	if err == nil {
		err = execute(ctx, cfg.View, folder, cfg.isolation(), o.args, lease)
	}
	// Before Commit: a committed snapshot has no mounts to find its workdir by.
	restoreWorkdirs(mounts)
	killPoint("vfolder-ran")
	if err != nil {
		if ctx.Err() != nil {
			// Killed because this build was cancelled (the train cancels a
			// verification whose base the landing in front invalidated),
			// not because the build failed: "signal: killed" is not an OOM.
			log.Info("build cancelled", "build_exit", err.Error())
			return fmt.Errorf("build cancelled (its request was stopped): %w", err)
		}
		log.Warn("build command failed", "error", err)
		return fmt.Errorf("build command: %w", err)
	}
	if o.name == "" && !o.publish {
		log.Info("build finished; result discarded")
		return nil
	}
	if maint, err = lockMaintenance(cfg, unix.LOCK_SH); err != nil {
		return err
	}
	defer maint.Close()
	target := o.name
	if target == "" {
		target = "gen-" + id
	}
	if err := sn.Commit(ctx, target, active); err != nil {
		return fmt.Errorf("commit snapshot %q: %w", target, err)
	}
	active = ""
	killPoint("vfolder-committed")
	log.Info("snapshot committed", "snapshot", target, "parent", parent)
	if !o.publish {
		return nil
	}
	if err := publishHead(cfg.State, parent, target); err != nil {
		// Rename may have succeeded even if syncing the directory failed.
		// A stale publisher never changed head, so only then reclaim.
		if errors.Is(err, errStaleHead) {
			cleanup, cancel := context.WithTimeout(context.Background(), cfg.cleanupTimeout())
			defer cancel()
			return errors.Join(err, sn.Remove(cleanup, target))
		}
		return err
	}
	log.Info("published", "snapshot", target, "previous", parent)
	return nil
}

// resolveBuild runs under the shared maintenance lock and returns the
// physical parent layer. compact means the parent chain reached
// checkpoint_depth and must be flattened first.
func resolveBuild(ctx context.Context, cfg *Config, sn snapshots.Snapshotter, o buildOptions) (physical, parent string, compact bool, err error) {
	head, err := readHead(cfg.State)
	if err != nil {
		return "", "", false, err
	}
	parent = o.parent
	if parent == "" && o.name == "" {
		parent = head
	}
	if head == "" && parent == "" && !o.publish && o.name == "" {
		return "", "", false, usageError{errors.New("no base generation; initialize with run -publish, run -commit or restore")}
	}
	if o.publish && parent != head {
		return "", "", false, fmt.Errorf("publication requires the current head: expected %q, got %q", head, parent)
	}
	if o.name != "" {
		if _, err := sn.Stat(ctx, o.name); err == nil {
			return "", "", false, fmt.Errorf("snapshot %q already exists; refusing to run build", o.name)
		} else if !errdefs.IsNotFound(err) {
			return "", "", false, fmt.Errorf("inspect destination %q: %w", o.name, err)
		}
	}
	physical, depth, err := snapshotDepth(ctx, sn, parent)
	if err != nil {
		return "", "", false, err
	}
	if depth >= cfg.CheckpointDepth {
		return "", parent, true, nil
	}
	return physical, parent, false, nil
}

func snapshotDepth(ctx context.Context, sn snapshots.Snapshotter, parent string) (string, int, error) {
	if parent != "" {
		flat := "flat-" + parent
		if info, err := sn.Stat(ctx, flat); err == nil {
			if info.Kind != snapshots.KindCommitted || info.Parent != "" {
				return "", 0, fmt.Errorf("invalid checkpoint %q", flat)
			}
			return flat, 1, nil
		} else if !errdefs.IsNotFound(err) {
			return "", 0, fmt.Errorf("inspect checkpoint %q: %w", flat, err)
		}
	}
	depth := 0
	for key := parent; key != ""; depth++ {
		info, err := sn.Stat(ctx, key)
		if err != nil {
			return "", 0, fmt.Errorf("inspect parent %q: %w", key, err)
		}
		if info.Kind != snapshots.KindCommitted {
			return "", 0, fmt.Errorf("parent %q is not committed", key)
		}
		key = info.Parent
	}
	return parent, depth, nil
}

// chainUsage sums the stored usage of a committed chain: an upper bound on
// the size of its merged view.
func chainUsage(ctx context.Context, sn snapshots.Snapshotter, name string) (uint64, error) {
	var total uint64
	for key := name; key != ""; {
		usage, err := sn.Usage(ctx, key)
		if err != nil {
			return 0, fmt.Errorf("usage of %q: %w", key, err)
		}
		total += uint64(max(usage.Size, 0))
		info, err := sn.Stat(ctx, key)
		if err != nil {
			return 0, fmt.Errorf("inspect %q: %w", key, err)
		}
		key = info.Parent
	}
	return total, nil
}

// transient owns lease-protected temporary snapshots and a private
// mountpoint for one checkpoint, archive or restore operation.
type transient struct {
	cfg   *Config
	sn    snapshots.Snapshotter
	id    string
	lease *os.File
	keys  []string
	mnt   string
}

func newTransient(cfg *Config, sn snapshots.Snapshotter, prefix string) (*transient, error) {
	t := &transient{cfg: cfg, sn: sn, id: prefix + "-" + newID()}
	lease, err := acquireLease(cfg, t.id, unix.LOCK_EX)
	if err != nil {
		return nil, err
	}
	t.lease = lease
	t.mnt = filepath.Join(cfg.mountDir(), t.id)
	if err := os.MkdirAll(t.mnt, 0700); err != nil {
		t.close()
		return nil, err
	}
	return t, nil
}

func (t *transient) track(key string) { t.keys = append(t.keys, key) }

// forget unregisters a key that was committed under another name.
func (t *transient) forget(key string) {
	for i, k := range t.keys {
		if k == key {
			t.keys = append(t.keys[:i], t.keys[i+1:]...)
			return
		}
	}
}

func (t *transient) close() {
	cleanup, cancel := context.WithTimeout(context.Background(), t.cfg.cleanupTimeout())
	defer cancel()
	clean := true
	for i := len(t.keys) - 1; i >= 0; i-- {
		if err := t.sn.Remove(cleanup, t.keys[i]); err != nil && !errdefs.IsNotFound(err) {
			clean = false
			logger.Error("remove temporary snapshot failed; the next sweep reclaims it", "snapshot", t.keys[i], "error", err)
		}
	}
	killPoint("transient-close")
	_ = os.Remove(t.mnt)
	if clean {
		_ = os.Remove(t.lease.Name())
	}
	t.lease.Close()
}

// checkpoint copies the merged view, not raw OverlayFS uppers: deletions
// and opaque directories must already be resolved in the new root. Space for
// the copy is checked first. The copy lands in the backend; the temporary
// mountpoint is only mounted inside the private namespace.
func checkpoint(ctx context.Context, cfg *Config, sn snapshots.Snapshotter, parent string) (string, error) {
	name := "flat-" + parent
	// gc.go:pruneFlatLocks removes a free flat-*.lock (B6): the lock counts
	// only on the inode still at the path.
	lock, err := lockVerified(filepath.Join(cfg.lockDir(), name+".lock"), unix.LOCK_EX, cfg.lockTimeout(), "checkpoint "+name, nil)
	if err != nil {
		return "", err
	}
	defer lock.Close()
	t, err := newTransient(cfg, sn, "ckpt")
	if err != nil {
		return "", err
	}
	defer t.close()
	maint, err := lockMaintenance(cfg, unix.LOCK_SH)
	if err != nil {
		return "", err
	}
	physical, depth, err := snapshotDepth(ctx, sn, parent)
	if err != nil || depth == 1 {
		maint.Close()
		return physical, err
	}
	need, err := chainUsage(ctx, sn, physical)
	if err == nil {
		var h headroom
		if h, err = measure(ctx, cfg, sn); err == nil {
			if short := h.shortfall(cfg, need); short != "" {
				err = refusal{fmt.Errorf("checkpoint of %q (%d layers, up to %d bytes) refused: %s", parent, depth, need, short)}
			}
		}
	}
	var view, root []mount.Mount
	if err == nil {
		if view, err = sn.View(ctx, t.id+"-view", physical); err == nil {
			t.track(t.id + "-view")
			if root, err = sn.Prepare(ctx, t.id+"-root", ""); err == nil {
				t.track(t.id + "-root")
			}
		}
	}
	maint.Close()
	if err != nil {
		return "", err
	}
	// The chain is read through the fork, as every folder reads it.
	if view, err = cfg.forkMounts(view); err != nil {
		return "", err
	}
	payload, err := json.Marshal(view)
	if err != nil {
		return "", err
	}
	binary, err := os.Executable()
	if err != nil {
		return "", err
	}
	if err := execute(ctx, t.mnt, root, nil, []string{binary, "mount-worker", cfg.View, string(payload), "null", "cp", "-a", "--", cfg.View + "/.", t.mnt}, t.lease); err != nil {
		return "", fmt.Errorf("copy merged snapshot: %w", err)
	}
	if maint, err = lockMaintenance(cfg, unix.LOCK_SH); err != nil {
		return "", err
	}
	defer maint.Close()
	if err := sn.Commit(ctx, name, t.id+"-root"); err != nil {
		return "", fmt.Errorf("commit checkpoint %q: %w", name, err)
	}
	t.forget(t.id + "-root")
	logger.Info("compacted", "parent", parent, "layers", depth, "checkpoint", name, "bytes_bound", need)
	return name, nil
}

// publishHead is a compare-and-swap of the head file under publish.lock.
func publishHead(state, expected, next string) error {
	lock, err := os.OpenFile(filepath.Join(state, "publish.lock"), os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return err
	}
	defer lock.Close()
	if err := unix.Flock(int(lock.Fd()), unix.LOCK_EX); err != nil {
		return fmt.Errorf("lock publication: %w", err)
	}
	current, err := readHead(state)
	if err != nil {
		return err
	}
	if current != expected {
		return fmt.Errorf("%w: built on %q, head is %q; %q was not published", errStaleHead, expected, current, next)
	}
	if err := writeAtomic(filepath.Join(state, "head"), []byte(next+"\n")); err != nil {
		return fmt.Errorf("publish %q: %w", next, err)
	}
	return nil
}

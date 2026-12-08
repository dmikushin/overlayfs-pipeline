package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"os/user"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"

	"github.com/containerd/containerd/v2/core/mount"
	"github.com/containerd/containerd/v2/core/snapshots"
)

// The daemon's reaper removes every managed transient snapshot (build-,
// ckpt-, arch-, rest-) whose lease is free: its owner is gone, however it
// went (client hang-up, killed supervisor, a SIGKILLed daemon whose plugin
// server died with it, a Prepare the server completed after the client gave
// up). A live owner holds the lease from before it creates the snapshot until
// after it removes or commits it, so a free lease means nobody will. The
// reaper runs when the daemon starts, after every request ends, and every
// reap_interval_seconds; request handlers never wait for it.
type reaper struct {
	cfg  *Config
	kick chan struct{}
}

func startReaper(ctx context.Context, cfg *Config) *reaper {
	r := &reaper{cfg: cfg, kick: make(chan struct{}, 1)}
	r.trigger()
	go func() {
		ticker := time.NewTicker(time.Duration(cfg.ReapIntervalSeconds) * time.Second)
		defer ticker.Stop()
		for {
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
			case <-r.kick:
			}
			r.reap(ctx)
		}
	}()
	return r
}

// trigger asks for a reap without waiting for it.
func (r *reaper) trigger() {
	select {
	case r.kick <- struct{}{}:
	default:
	}
}

func (r *reaper) reap(ctx context.Context) {
	started := time.Now()
	walked, removed := 0, 0
	defer func() {
		logger.Info("reaper: run finished", "snapshots", walked, "removed", removed, "seconds", time.Since(started).Seconds())
	}()
	sn, closeConn, err := dial(r.cfg)
	if err != nil {
		logger.Error("reaper: dial plugin", "error", err)
		return
	}
	defer closeConn()
	ctx, cancel := context.WithTimeout(ctx, r.cfg.cleanupTimeout())
	defer cancel()
	var names []string
	if err := sn.Walk(ctx, func(_ context.Context, info snapshots.Info) error {
		walked++
		if managedName.MatchString(info.Name) {
			names = append(names, info.Name)
		}
		return nil
	}); err != nil {
		logger.Error("reaper: list snapshots", "error", err)
		return
	}
	for _, name := range names {
		path := leasePath(r.cfg, name)
		held, lease, err := probeLease(path)
		if err != nil || held {
			continue
		}
		if err := sn.Remove(ctx, name); err != nil {
			logger.Warn("reaper: remove abandoned transient snapshot failed; the next sweep reclaims it", "snapshot", name, "error", err)
		} else {
			logger.Info("reaper: removed abandoned transient snapshot", "snapshot", name)
			removed++
			_ = os.Remove(path)
		}
		if lease != nil {
			lease.Close()
		}
	}
}

// Prepare under BUILD_SNAPSHOTTER_TEST_FAULT=slow-prepare is held for
// BUILD_SNAPSHOTTER_TEST_PREPARE_SECONDS (default 1), so a test can end a
// client while the server has not yet created the snapshot.
func (b backend) Prepare(ctx context.Context, key, parent string, opts ...snapshots.Opt) ([]mount.Mount, error) {
	if os.Getenv(testFaultEnv) == "slow-prepare" {
		seconds, err := strconv.Atoi(os.Getenv("BUILD_SNAPSHOTTER_TEST_PREPARE_SECONDS"))
		if err != nil || seconds < 1 {
			seconds = 1
		}
		time.Sleep(time.Duration(seconds) * time.Second)
	}
	return b.Snapshotter.Prepare(ctx, key, parent, opts...)
}

// The worktree reaper (R3, R5; redteam finding 9): every
// worktree_reap_interval_seconds, for each project with a worktree section,
// the daemon runs `worktree.py client reap --service` once per registered
// owner and uppers directory, AS THE OWNER (the uppers are the owner's,
// 0700, and its FUSE mounts are made as itself): gone and dead mounts are
// remounted, never deleted; idle worktrees (upper unchanged for
// worktree.idle_reap_hours, default 24) are removed only under the R3 proof
// on a frozen copy; the layer gc follows any removal. Each reported action
// is written to the service log (the audit record); the owner's audit.jsonl
// has the same entries. Running as another uid needs CAP_SETUID and
// CAP_SETGID; without them the pass for that owner fails with a named error
// in the service log and the owner's own worktrees are untouched.
func startWorktreeReaper(ctx context.Context, cfg *Config, self string) {
	interval := cfg.WorktreeReapIntervalSeconds
	if interval == 0 {
		interval = 60
	}
	go func() {
		ticker := time.NewTicker(time.Duration(interval) * time.Second)
		defer ticker.Stop()
		for {
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
			}
			names, err := projectNames(cfg)
			if err != nil {
				logger.Error("worktree reaper: list projects", "error", err)
				continue
			}
			var wg sync.WaitGroup
			for _, name := range names {
				p, err := loadProject(cfg, name)
				if err != nil || p.file.Worktree == nil || cfg.WorktreeLayers == "" {
					continue // no worktree section: nothing to reap
				}
				wg.Add(1)
				go func() {
					defer wg.Done()
					reapWorktrees(ctx, cfg, self, name, p.file.Worktree)
				}()
			}
			wg.Wait() // one pass at a time: a slow pass delays the next, never overlaps it
		}
	}()
}

// reapOwner is one owner's uppers directory, from the registry.
type reapOwner struct {
	uid    int
	uppers string
}

func registryOwners(cfg *Config, name string, w *worktreeSpec) ([]reapOwner, error) {
	data, err := os.ReadFile(filepath.Join(cfg.WorktreeLayers, name, "registry.json"))
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	var reg map[string]struct {
		UID    int    `json:"uid"`
		Uppers string `json:"uppers"`
	}
	if err := json.Unmarshal(data, &reg); err != nil {
		return nil, fmt.Errorf("parse registry: %w", err)
	}
	seen := map[reapOwner]bool{}
	var out []reapOwner
	for _, e := range reg {
		uppers := e.Uppers
		if uppers == "" { // registered before uppers were recorded: the client's default
			uppers = filepath.Join(w.Root, fmt.Sprintf(".overlayfs-pipeline-wt-%d", e.UID), name)
		}
		o := reapOwner{e.UID, uppers}
		if !seen[o] {
			seen[o] = true
			out = append(out, o)
		}
	}
	sort.Slice(out, func(i, j int) bool {
		return out[i].uid < out[j].uid || out[i].uid == out[j].uid && out[i].uppers < out[j].uppers
	})
	return out, nil
}

func reapWorktrees(ctx context.Context, cfg *Config, self, name string, w *worktreeSpec) {
	owners, err := registryOwners(cfg, name, w)
	if err != nil {
		logger.Error("worktree reaper: read registry", "project", name, "error", err)
		return
	}
	removed := 0
	started := time.Now()
	defer func() {
		logger.Info("worktree reaper: pass finished", "project", name, "owners", len(owners), "removed", removed,
			"seconds", time.Since(started).Seconds())
	}()
	for _, o := range owners {
		if ctx.Err() != nil {
			return
		}
		removed += reapOwnerPass(ctx, cfg, self, name, o)
	}
	if removed > 0 {
		out, err, _ := runMaintenanceStep(ctx, cfg, self, name, []string{"gc", "-apply"})
		if err != nil {
			logger.Error("worktree reaper: layer gc after removals failed", "project", name, "error", err, "output", string(out))
		} else {
			logger.Info("worktree reaper: layer gc after removals", "project", name, "removed", removed)
		}
	}
}

// reapOwnerPass runs one owner's reap and returns how many worktrees it
// removed. It is not run under the request supervisor: that one's private
// mount namespace would hide the FUSE mounts it remounts from the owner.
func reapOwnerPass(ctx context.Context, cfg *Config, self, name string, o reapOwner) int {
	script, err := worktreeScript()
	if err != nil {
		logger.Error("worktree reaper", "project", name, "error", err)
		return 0
	}
	if st, err := os.Stat(o.uppers); err != nil {
		// No uppers (yet, or lost with the store): nothing the owner holds
		// can be checked; worktree ls lists such registrations as lost.
		logger.Warn("worktree reaper: uppers not reachable; owner skipped", "project", name, "uid", o.uid, "uppers", o.uppers, "error", err)
		return 0
	} else if sys, ok := st.Sys().(*syscall.Stat_t); ok && int(sys.Uid) != o.uid {
		logger.Error("worktree reaper: uppers not owned by the registered uid; owner skipped", "project", name, "uid", o.uid, "uppers", o.uppers, "owner", sys.Uid)
		return 0
	}
	control := cfg.Control
	if control == "" {
		control = defaultControl
	}
	cctx, cancel := context.WithTimeout(ctx, cfg.publicationWait())
	defer cancel()
	cmd := exec.CommandContext(cctx, "/usr/bin/python3", script, "client", "--project", name, "reap", "--apply", "--service")
	cmd.Dir = "/"
	cmd.Env = []string{"PATH=/usr/local/bin:/usr/bin:/bin", "BUILD_SNAPSHOTTER=" + self, controlEnv + "=" + control,
		"OVERLAYFS_PIPELINE_WT_UPPERS=" + o.uppers}
	for _, k := range []string{"GIT_CONFIG_GLOBAL", "GIT_CONFIG_NOSYSTEM", "GIT_AUTHOR_NAME", "GIT_AUTHOR_EMAIL", "GIT_COMMITTER_NAME", "GIT_COMMITTER_EMAIL"} {
		if v, ok := os.LookupEnv(k); ok {
			cmd.Env = append(cmd.Env, k+"="+v)
		}
	}
	cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGTERM}
	if o.uid != os.Getuid() {
		u, err := user.LookupId(strconv.Itoa(o.uid))
		if err != nil {
			logger.Error("worktree reaper: look up owner", "project", name, "uid", o.uid, "error", err)
			return 0
		}
		gid, _ := strconv.Atoi(u.Gid)
		var groups []uint32
		if ids, err := u.GroupIds(); err == nil {
			for _, g := range ids {
				if n, err := strconv.Atoi(g); err == nil {
					groups = append(groups, uint32(n))
				}
			}
		}
		cmd.SysProcAttr.Credential = &syscall.Credential{Uid: uint32(o.uid), Gid: uint32(gid), Groups: groups}
		cmd.Env = append(cmd.Env, "HOME="+u.HomeDir)
	} else if home := os.Getenv("HOME"); home != "" {
		cmd.Env = append(cmd.Env, "HOME="+home)
	}
	cmd.Cancel = func() error { return cmd.Process.Signal(syscall.SIGTERM) }
	cmd.WaitDelay = cfg.cleanupTimeout() + 5*time.Second
	var stderr strings.Builder
	cmd.Stderr = &stderr
	out, err := cmd.Output()
	if err != nil {
		// Exit 1 with JSON lines: some worktree's action failed (reported
		// below); anything else is the pass itself failing, e.g. EPERM from
		// setuid when the daemon lacks CAP_SETUID/CAP_SETGID.
		logger.Error("worktree reaper: owner's pass failed", "project", name, "uid", o.uid, "uppers", o.uppers,
			"error", err, "stderr", strings.TrimSpace(stderr.String()))
	}
	removed := 0
	for _, line := range strings.Split(string(out), "\n") {
		var e map[string]any
		if json.Unmarshal([]byte(line), &e) != nil {
			continue
		}
		if e["result"] == "removed" {
			removed++
		}
		switch {
		case e["action"] != nil || e["error"] != nil || e["restored"] != nil:
			logger.Info("worktree reaper", "project", name, "uid", o.uid, "entry", line)
		case e["idle"] != nil || e["busy"] != nil: // kept (work, holder, busy): every pass, so debug only
			logger.Debug("worktree reaper: kept", "project", name, "uid", o.uid, "entry", line)
		}
	}
	return removed
}

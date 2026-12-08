package main

import (
	"bufio"
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"strconv"
	"strings"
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

// The registration watch (redteam finding 9, review RP-4/RP-5): the daemon's
// own evidence that a worktree is gone, independent of any client report.
// Every worktree_reap_interval_seconds, for every registration of every
// project with a worktree section: when its mountpoint directory is absent
// AND no mount namespace on the host has a mount there (every
// /proc/PID/mountinfo, readable for any uid), the registration is missing
// since the first round that saw it so; otherwise it is not. The record is
// <worktree_layers>/<project>/missing.json {"uid/name": {"uid", "name",
// "mountpoint", "missing_since"}}; worktree.py stale_registrations lists one
// missing for more than 2 periods as stale-registration. Nothing is removed.
func startRegistrationWatch(ctx context.Context, cfg *Config) {
	if cfg.WorktreeLayers == "" {
		return
	}
	go func() {
		ticker := time.NewTicker(time.Duration(cfg.worktreeReapInterval()) * time.Second)
		defer ticker.Stop()
		for {
			watchRegistrations(cfg)
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
			}
		}
	}()
}

type missingRecord struct {
	UID          int    `json:"uid"`
	Name         string `json:"name"`
	Mountpoint   string `json:"mountpoint"`
	MissingSince int64  `json:"missing_since"`
}

func watchRegistrations(cfg *Config) {
	names, err := projectNames(cfg)
	if err != nil {
		logger.Error("registration watch: list projects", "error", err)
		return
	}
	var mounted map[string]bool // read once per round, only when a mountpoint is absent
	now := time.Now().Unix()
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil || p.file.Worktree == nil {
			continue
		}
		dir := filepath.Join(cfg.WorktreeLayers, name)
		data, err := os.ReadFile(filepath.Join(dir, "registry.json"))
		if err != nil {
			continue // no registration yet
		}
		var reg map[string]struct {
			UID  int    `json:"uid"`
			Name string `json:"name"`
		}
		if err := json.Unmarshal(data, &reg); err != nil {
			logger.Error("registration watch: parse registry", "project", name, "error", err)
			continue
		}
		var prev map[string]missingRecord
		if data, err := os.ReadFile(filepath.Join(dir, "missing.json")); err == nil {
			_ = json.Unmarshal(data, &prev)
		}
		next := map[string]missingRecord{}
		for key, e := range reg {
			if strings.HasSuffix(key, ".rechain") {
				continue
			}
			mp := filepath.Join(p.file.Worktree.Root, strings.ReplaceAll(p.file.Worktree.Name, "{name}", e.Name))
			if _, err := os.Lstat(mp); err == nil {
				continue
			}
			if mounted == nil {
				mounted = mountTargetsAnyNamespace()
			}
			if mounted[mp] {
				continue
			}
			since := now
			if old, ok := prev[key]; ok && old.Mountpoint == mp {
				since = old.MissingSince
			} else {
				logger.Info("registration watch: mountpoint absent and mounted nowhere", "project", name, "registration", key, "mountpoint", mp)
			}
			next[key] = missingRecord{UID: e.UID, Name: e.Name, Mountpoint: mp, MissingSince: since}
		}
		out, _ := json.Marshal(next)
		tmp := filepath.Join(dir, ".missing.json.tmp")
		if err := os.WriteFile(tmp, append(out, '\n'), 0o640); err != nil {
			logger.Error("registration watch: write record", "project", name, "error", err)
			continue
		}
		if err := os.Rename(tmp, filepath.Join(dir, "missing.json")); err != nil {
			logger.Error("registration watch: write record", "project", name, "error", err)
		}
	}
}

// mountTargetsAnyNamespace is the set of mount targets (as each namespace
// names them) of every process's mount namespace; mountinfo is readable for
// any uid. Escapes (\040 for a space) are decoded.
func mountTargetsAnyNamespace() map[string]bool {
	out := map[string]bool{}
	entries, err := os.ReadDir("/proc")
	if err != nil {
		return out
	}
	seen := map[string]bool{}
	for _, e := range entries {
		if _, err := strconv.Atoi(e.Name()); err != nil {
			continue
		}
		data, err := os.ReadFile("/proc/" + e.Name() + "/mountinfo")
		if err != nil {
			continue
		}
		if seen[string(data)] { // the same namespace as one already read
			continue
		}
		seen[string(data)] = true
		sc := bufio.NewScanner(strings.NewReader(string(data)))
		sc.Buffer(make([]byte, 64*1024), 1<<20)
		for sc.Scan() {
			fields := strings.Fields(sc.Text())
			if len(fields) > 4 {
				out[unescapeMountinfo(fields[4])] = true
			}
		}
	}
	return out
}

func unescapeMountinfo(s string) string {
	if !strings.Contains(s, "\\") {
		return s
	}
	var b strings.Builder
	for i := 0; i < len(s); i++ {
		if s[i] == '\\' && i+3 < len(s) {
			if n, err := strconv.ParseUint(s[i+1:i+4], 8, 8); err == nil {
				b.WriteByte(byte(n))
				i += 3
				continue
			}
		}
		b.WriteByte(s[i])
	}
	return b.String()
}

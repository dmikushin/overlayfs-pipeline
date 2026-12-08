package main

import (
	"context"
	"fmt"
	"os"
	"os/user"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"github.com/containerd/containerd/v2/core/mount"
	"github.com/containerd/containerd/v2/core/snapshots"
	"golang.org/x/sys/unix"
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

// reaperPassPeer accepts a peer only when its process is in the owner's
// reaper unit's cgroup (config reaper_cgroup, {user} = the peer uid's user
// name; a filepath.Match pattern). The unit is root's (deploy/provision.sh), so an owner's other
// processes cannot enter it; they could otherwise report a pass that never
// ran and hide their stale registrations (review RP-1).
func reaperPassPeer(cfg *Config, cred *unix.Ucred) error {
	u, err := user.LookupId(strconv.Itoa(int(cred.Uid)))
	if err != nil {
		return fmt.Errorf("wtchain -op seen: look up uid %d: %w", cred.Uid, err)
	}
	want := cfg.ReaperCgroup
	if want == "" {
		want = "/system.slice/" + filepath.Base(filepath.Dir(controlPathOf(cfg))) + "-reap@{user}.service"
	}
	want = strings.ReplaceAll(want, "{user}", u.Username)
	data, err := os.ReadFile(fmt.Sprintf("/proc/%d/cgroup", cred.Pid))
	if err != nil {
		return fmt.Errorf("wtchain -op seen: read the cgroup of peer pid %d: %w", cred.Pid, err)
	}
	for _, line := range strings.Split(strings.TrimSpace(string(data)), "\n") {
		if ok, _ := filepath.Match(want, strings.TrimPrefix(line, "0::")); ok && strings.HasPrefix(line, "0::") {
			return nil
		}
	}
	return fmt.Errorf("wtchain -op seen is the reaper unit's only: peer pid %d (uid %d) is in cgroup %q, not %s",
		cred.Pid, cred.Uid, strings.TrimSpace(string(data)), want)
}

func controlPathOf(cfg *Config) string {
	if cfg.Control != "" {
		return cfg.Control
	}
	return defaultControl
}

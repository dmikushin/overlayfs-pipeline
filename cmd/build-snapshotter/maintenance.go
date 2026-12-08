package main

// Background maintenance: the serving process sweeps the store on its own
// cadence (maintenance_interval_seconds) and when an admission asks for it
// (state/maintenance.request), never inside a build's admission. A finished
// attempt, successful or not, touches state/maintenance.ran, which is what
// an admission waiting for a low-space sweep watches.

import (
	"context"
	"os"
	"path/filepath"
	"strings"
	"time"

	"github.com/containerd/containerd/v2/core/snapshots"
)

// maintenancePoll is how often the background loop looks for a request.
const maintenancePoll = 100 * time.Millisecond

func maintenanceRequestPath(cfg *Config) string {
	return filepath.Join(cfg.State, "maintenance.request")
}
func maintenanceRanPath(cfg *Config) string { return filepath.Join(cfg.State, "maintenance.ran") }

// admissionWait bounds how long a low-space admission waits for the
// background sweep: 5 s, or lock_timeout_seconds when shorter.
func admissionWait(cfg *Config) time.Duration {
	return min(5*time.Second, cfg.lockTimeout())
}

// touch creates PATH (an inode, no block) or moves its mtime to now.
func touch(path string) error {
	now := time.Now()
	if err := os.Chtimes(path, now, now); err == nil {
		return nil
	}
	f, err := os.OpenFile(path, os.O_CREATE|os.O_WRONLY, 0600)
	if err != nil {
		return err
	}
	return f.Close()
}

// requestMaintenance asks the background loop for a sweep; it does not wait.
func requestMaintenance(cfg *Config, reason string) error {
	return touch(maintenanceRequestPath(cfg))
}

// waitMaintenance waits at most BOUND for an attempt finished after ASKED.
func waitMaintenance(cfg *Config, asked time.Time, bound time.Duration) bool {
	deadline := time.Now().Add(bound)
	for {
		if info, err := os.Stat(maintenanceRanPath(cfg)); err == nil && !info.ModTime().Before(asked) {
			return true
		}
		if time.Now().After(deadline) {
			return false
		}
		time.Sleep(20 * time.Millisecond)
	}
}

func (c *Config) maintenanceInterval() time.Duration {
	if c.MaintenanceIntervalSeconds > 0 {
		return time.Duration(c.MaintenanceIntervalSeconds) * time.Second
	}
	return 300 * time.Second
}

func maintenanceDeferredPath(cfg *Config) string {
	return filepath.Join(cfg.State, "maintenance.deferred")
}

// startStoreMaintenance runs the background loop until CTX ends. A sweep that
// cannot take the maintenance lock within lock_timeout_seconds (builds hold
// it) is deferred, not dropped: it is logged as such, recorded for status
// (state/maintenance.deferred) and retried with a growing pause (1 s
// doubling, at most the interval); the loop never ends on it.
func startStoreMaintenance(ctx context.Context, cfg *Config, sn snapshots.Snapshotter) {
	go func() {
		lastAttempt := time.Now()
		if info, err := os.Stat(filepath.Join(cfg.State, "maintenance.stamp")); err == nil {
			lastAttempt = info.ModTime()
		}
		pending, retryAt, backoff := "", time.Time{}, time.Second
		ticker := time.NewTicker(maintenancePoll)
		defer ticker.Stop()
		for {
			select {
			case <-ctx.Done():
				return
			case <-ticker.C:
			}
			if _, err := os.Stat(maintenanceRequestPath(cfg)); err == nil {
				pending = "requested by admission"
				_ = os.Remove(maintenanceRequestPath(cfg))
			} else if pending == "" && time.Since(lastAttempt) >= cfg.maintenanceInterval() {
				pending = "periodic"
			}
			if pending == "" || time.Now().Before(retryAt) {
				continue
			}
			reason := pending
			lastAttempt = time.Now()
			logger.Info("background maintenance", "reason", reason)
			_, err := sweep(ctx, cfg, sn, nil, true, false, nil)
			switch {
			case err != nil && strings.Contains(err.Error(), "not acquired within"):
				logger.Warn("sweep deferred: builds hold the lock", "reason", reason, "retry_in_s", backoff.Seconds(), "error", err)
				_ = touch(maintenanceDeferredPath(cfg))
				retryAt = time.Now().Add(backoff)
				backoff = min(2*backoff, cfg.maintenanceInterval())
			case err != nil && !strings.Contains(err.Error(), "sweep stopped after"):
				logger.Warn("automatic maintenance failed; the next round retries", "error", err)
				pending, backoff = "", time.Second
			default:
				pending, backoff = "", time.Second
			}
			finishMaintenanceRound(cfg)
		}
	}()
}

// finishMaintenanceRound is the end of every background round, whatever the
// sweep's outcome: it prunes the list of lost worktrees (its reclaim rule)
// and touches state/maintenance.ran.
func finishMaintenanceRound(cfg *Config) {
	if err := pruneWorktreesLost(cfg); err != nil {
		logger.Warn("background maintenance: prune the list of lost worktrees", "error", err)
	}
	if err := touch(maintenanceRanPath(cfg)); err != nil {
		logger.Warn("background maintenance: record the finished attempt", "error", err)
	}
}

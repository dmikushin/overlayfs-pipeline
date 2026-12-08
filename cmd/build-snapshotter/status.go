package main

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

	"github.com/containerd/containerd/v2/core/snapshots"
)

// status prints one fact per line (or one JSON object): configuration,
// publication head, pause flag, space, inventory, held leases and backend
// directories without a metadata record.
func status(ctx context.Context, cfg *Config, sn snapshots.Snapshotter, asJSON bool) error {
	facts := map[string]any{
		"config": cfg.path, "audit_log": cfg.LogFile, "root": cfg.Root, "socket": cfg.Socket, "state": cfg.State, "view": cfg.View,
	}
	daemonFacts(cfg, facts)
	// The head, the leases and the queues are read through the fsguard
	// (fsguard.go, request_timeout_seconds): on a hung filesystem status
	// still answers, naming the read that hangs.
	head, err := boundedFS("read generation head in "+cfg.State, cfg.fsTimeout(), func() (string, error) { return readHead(cfg.State) })
	facts["head"] = head
	if err != nil {
		facts["head_error"] = err.Error()
	}
	if reason, err := os.ReadFile(cfg.pausedFile()); err == nil {
		facts["paused"] = strings.TrimSpace(string(reason))
	} else {
		facts["paused"] = ""
	}
	if count, valid, err := atoiFile(filepath.Join(cfg.State, "admissions")); err == nil {
		facts["admissions_counter"] = count
		facts["admissions_counter_valid"] = valid
	}
	stamp, stampErr := os.Stat(filepath.Join(cfg.State, "maintenance.stamp"))
	if stampErr == nil {
		facts["last_sweep"] = stamp.ModTime().UTC().Format("2006-01-02T15:04:05Z")
	}
	if info, err := os.Stat(maintenanceDeferredPath(cfg)); err == nil && (stampErr != nil || info.ModTime().After(stamp.ModTime())) {
		facts["last_sweep"] = "deferred at " + info.ModTime().UTC().Format("2006-01-02T15:04:05Z") + " (builds held the maintenance lock; retried with backoff)"
	}
	kinds := map[string]int{}
	var managed, total int
	if err := sn.Walk(ctx, func(_ context.Context, info snapshots.Info) error {
		total++
		kinds[strings.ToLower(info.Kind.String())]++
		if managedName.MatchString(info.Name) {
			managed++
		}
		return nil
	}); err != nil {
		return fmt.Errorf("status: walk snapshots: %w", err)
	}
	facts["records"] = total
	for kind, n := range kinds {
		facts["records_"+kind] = n
	}
	facts["records_transient"] = managed
	if dirs, err := os.ReadDir(filepath.Join(cfg.Root, "snapshots")); err == nil {
		facts["backend_dirs"] = len(dirs)
	}
	var held []string
	type leaseScan struct {
		held  []string
		files int
	}
	if leases, err := boundedFS("read leases in "+cfg.leaseDir(), cfg.fsTimeout(), func() (leaseScan, error) {
		var out leaseScan
		entries, err := os.ReadDir(cfg.leaseDir())
		if err != nil {
			return out, err
		}
		for _, entry := range entries {
			if isHeld, file, err := probeLease(filepath.Join(cfg.leaseDir(), entry.Name())); err == nil {
				if isHeld {
					out.held = append(out.held, strings.TrimSuffix(entry.Name(), ".lease"))
				} else if file != nil {
					file.Close()
				}
			}
		}
		out.files = len(entries)
		return out, nil
	}); err == nil {
		held = leases.held
		facts["lease_files"] = leases.files
	} else if errors.Is(err, errFSUnresponsive) {
		facts["leases_error"] = err.Error()
	}
	// A queue's depth is counted under its lock, so its bound covers the
	// lock wait too (a lock held longer than request_timeout_seconds is
	// reported like a hung read, under the operation's name).
	if depth, err := boundedFS("count tickets of the publication queue (its lock and "+publicationQueue(cfg).dir+")", cfg.fsTimeout(), func() (int, error) {
		return publicationQueue(cfg).depth(cfg)
	}); err == nil {
		facts["publication_queue_depth"] = depth
	} else if errors.Is(err, errFSUnresponsive) {
		facts["publication_queue_error"] = err.Error()
	}
	if trains, err := boundedFS("count tickets of the train queues in "+cfg.lockDir(), cfg.fsTimeout(), func() (map[string]int, error) {
		names, err := trainNames(cfg)
		if err != nil {
			return nil, err
		}
		trains := map[string]int{}
		for _, name := range names {
			if depth, err := trainQueue(cfg, name).depth(cfg); err == nil {
				trains[name] = depth
			}
		}
		return trains, nil
	}); err == nil {
		facts["train_queue_depth"] = trains
	} else if errors.Is(err, errFSUnresponsive) {
		facts["train_queue_error"] = err.Error()
	}
	if n, recs, err := discardedBytes(cfg); err != nil {
		facts["discarded_error"] = err.Error()
	} else {
		facts["discarded_bytes"] = n
		facts["discarded_records"] = recs
	}
	slices.Sort(held)
	facts["leases_held"] = strings.Join(held, ",")
	facts["stale_registrations"], facts["owner_passes"] = staleRegistrations(cfg)
	facts["quota"] = quotaState(cfg)
	// Repositories whose core.fsync does not cover refs, loose objects and
	// packs; the next maintenance period (and daemon start) sets it.
	facts["repos_without_fsync"] = strings.Join(reposWithoutFsync(cfg), ",")
	h, err := measure(ctx, cfg, sn)
	if err != nil {
		facts["space_error"] = err.Error()
	} else {
		facts["fs_avail_bytes"] = h.FsAvail
		facts["quota_checked"] = h.QuotaChecked
		if h.QuotaChecked {
			facts["quota_limit_bytes"] = h.QuotaLimit
			facts["quota_used_bytes"] = h.QuotaUsed
		}
		if h.BackendKnown {
			facts["backend_bytes"] = h.BackendBytes
		}
		facts["admission_space"] = "ok"
		if short := h.shortfall(cfg, 0); short != "" {
			facts["admission_space"] = short
		}
	}
	// The daemon's space ledger (B1-B4), as its sampler last wrote it.
	if data, err := os.ReadFile(spaceViewPath(cfg)); err == nil {
		var view map[string]any
		if json.Unmarshal(data, &view) == nil {
			facts["space"] = view
			// The daemon's own memory ceiling (memory.max of its leaf
			// <service>/daemon, service_memory_max_bytes) and its usage,
			// as the sampler read them.
			if limit, ok := view["daemon_memory_max"]; ok {
				facts["memory_limit_bytes"] = limit
				facts["memory_current_bytes"] = view["daemon_memory_current"]
			}
		}
	}
	if n, ok := (auditDrops{filepath.Join(reserveDir(cfg), reserveCounter)}).count(); ok {
		facts["audit_records_dropped"] = n
	} else {
		facts["audit_records_dropped"] = "unknown (counter missing)"
	}
	reserves := engineReserves(cfg)
	space := spaceBreakdown(cfg)
	if asJSON {
		// "space" is the daemon's ledger (above); the measured consumers
		// are "space_breakdown".
		facts["space_breakdown"] = space
		facts["reserves"] = reserves
		data, err := json.Marshal(facts)
		if err != nil {
			return err
		}
		fmt.Fprintln(clientStdout, string(data))
		return nil
	}
	keys := make([]string, 0, len(facts))
	for key := range facts {
		keys = append(keys, key)
	}
	slices.Sort(keys)
	for _, key := range keys {
		fmt.Fprintf(clientStdout, "%s=%v\n", key, facts[key])
	}
	for _, r := range reserves {
		fmt.Fprintln(clientStdout, r.String())
	}
	printSpace(space)
	return nil
}

// engineReserves reads every reserve pool status can see: the state
// directory's, each worktree layer store's, and each readable uppers
// directory's (an agent's own 0700 pool is reported by `worktree status`).
func engineReserves(cfg *Config) []reserveState {
	dirs := []string{reserveDir(cfg)}
	if names, err := projectNames(cfg); err == nil {
		for _, name := range names {
			p, err := loadProject(cfg, name)
			if err != nil || p.file.Worktree == nil {
				continue
			}
			if cfg.WorktreeLayers != "" {
				dirs = append(dirs, filepath.Join(cfg.WorktreeLayers, name, ".reserve"))
			}
			found, _ := filepath.Glob(filepath.Join(p.file.Worktree.Root, ".overlayfs-pipeline-wt-*", name, ".reserve"))
			dirs = append(dirs, found...)
		}
	}
	var out []reserveState
	for _, dir := range dirs {
		if _, err := os.Stat(filepath.Dir(dir)); err != nil {
			continue // the store or uppers it belongs to does not exist (yet)
		}
		out = append(out, readReserve(dir))
	}
	return out
}

// staleRegistrations lists, for every project with a worktree section, the
// registrations the daemon's registration watch has found missing for 2 periods
// (worktree.py stale_registrations): "project/uid/name age=Ns layers=N
// pinned_bytes=B", comma-separated. Reported only; nothing is removed.
//
// The second result is the owner passes reported with `wtchain -op seen`
// (information only): "project/uid uppers=DIR last=T pid=P names=N
// [failed=...]", comma-separated.
func staleRegistrations(cfg *Config) (string, string) {
	names, err := projectNames(cfg)
	if err != nil || cfg.WorktreeLayers == "" {
		return "", ""
	}
	var out, passes []string
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil || p.file.Worktree == nil {
			continue
		}
		cmd, err := wtchainCommand(cfg, p, "stale", "", "", "", false, "", "", "")
		if err != nil {
			out = append(out, name+": "+err.Error())
			continue
		}
		data, err := cmd.Output()
		if err != nil {
			out = append(out, fmt.Sprintf("%s: stale listing failed: %v", name, err))
			continue
		}
		for _, line := range strings.Split(string(data), "\n") {
			var e struct {
				UID         int     `json:"uid"`
				Name        string  `json:"name"`
				AgeSeconds  int64   `json:"age_seconds"`
				Layers      int     `json:"layers"`
				PinnedBytes int64   `json:"pinned_bytes"`
				Uppers      string  `json:"uppers"`
				At          float64 `json:"at"`
				PID         int     `json:"pid"`
				NamesFound  int     `json:"names_found"`
				Failed      string  `json:"failed"`
				OwnerPass   string  `json:"owner_pass"`
			}
			if json.Unmarshal([]byte(line), &e) != nil {
				continue
			}
			switch {
			case e.OwnerPass != "":
				entry := fmt.Sprintf("%s/%d uppers=%s last=%s pid=%d names=%d", name, e.UID, e.Uppers,
					time.Unix(int64(e.At), 0).UTC().Format(time.RFC3339), e.PID, e.NamesFound)
				if e.Failed != "" {
					entry += fmt.Sprintf(" failed=%q", e.Failed)
				}
				passes = append(passes, entry)
			case e.Name != "":
				out = append(out, fmt.Sprintf("%s/%d/%s age=%ds layers=%d pinned_bytes=%d", name, e.UID, e.Name, e.AgeSeconds, e.Layers, e.PinnedBytes))
			}
		}
	}
	return strings.Join(out, ","), strings.Join(passes, ",")
}

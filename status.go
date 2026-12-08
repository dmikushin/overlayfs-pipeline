package main

import (
	"context"
	"encoding/json"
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
		"config": cfg.path, "root": cfg.Root, "socket": cfg.Socket, "state": cfg.State, "view": cfg.View,
	}
	head, err := readHead(cfg.State)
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
	if info, err := os.Stat(filepath.Join(cfg.State, "maintenance.stamp")); err == nil {
		facts["last_sweep"] = info.ModTime().UTC().Format("2006-01-02T15:04:05Z")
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
	if entries, err := os.ReadDir(cfg.leaseDir()); err == nil {
		for _, entry := range entries {
			if isHeld, file, err := probeLease(filepath.Join(cfg.leaseDir(), entry.Name())); err == nil {
				if isHeld {
					held = append(held, strings.TrimSuffix(entry.Name(), ".lease"))
				} else if file != nil {
					file.Close()
				}
			}
		}
		facts["lease_files"] = len(entries)
	}
	if depth, err := publicationQueue(cfg).depth(cfg); err == nil {
		facts["publication_queue_depth"] = depth
	}
	if names, err := trainNames(cfg); err == nil {
		trains := map[string]int{}
		for _, name := range names {
			if depth, err := trainQueue(cfg, name).depth(cfg); err == nil {
				trains[name] = depth
			}
		}
		facts["train_queue_depth"] = trains
	}
	slices.Sort(held)
	facts["leases_held"] = strings.Join(held, ",")
	facts["stale_registrations"], facts["owner_passes"] = staleRegistrations(cfg)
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
	if asJSON {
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
	return nil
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
		cmd, err := wtchainCommand(cfg, p, "stale", "", "", "", false, "")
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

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
	"sync"
	"time"

	"golang.org/x/sys/unix"

	"github.com/containerd/containerd/v2/core/snapshots"
)

// status prints one fact per line (or one JSON object): configuration,
// publication head, pause flag, space, inventory, held leases and backend
// directories without a metadata record.
//
// Every filesystem read runs in an fs-read helper process (fsread.go), one
// per group, all at once, each waited for at most request_timeout_seconds
// from its own start: on a hung filesystem status answers within about one
// bound and exits; each field of a group that did not answer is null in the
// JSON (its reason in "errors") and "unknown (reason)" in the text form.
// The plugin calls (the walk of records, backend usage) are bounded by the
// plugin deadline (readonly_plugin_timeout_seconds).
func status(ctx context.Context, cfg *Config, asJSON bool) error {
	facts := map[string]any{
		"config": cfg.path, "audit_log": cfg.LogFile, "root": cfg.Root, "socket": cfg.Socket, "state": cfg.State, "view": cfg.View,
	}
	commit, _ := releaseID()
	facts["release"] = commit
	facts["state_format_version"] = stateFormatVersion
	errs := map[string]string{}
	var (
		st       statusStateFacts
		dirs     statusDirFacts
		projects statusProjectFacts
		space    []*spaceFS
		quota    string
		measured statusSpaceFacts
		records  statusRecordFacts
	)
	groups := []struct {
		name   string
		out    any
		fields []string
	}{
		{"state", &st, []string{"daemon_pid", "head", "paused", "admissions_counter", "admissions_counter_valid", "last_sweep",
			"discarded_bytes", "discarded_records", "space", "audit_records_dropped"}},
		{"dirs", &dirs, []string{"backend_dirs", "leases_held", "lease_files", "publication_queue_depth", "train_queue_depth"}},
		{"projects", &projects, []string{"stale_registrations", "owner_passes", "reserves", "repos_without_fsync"}},
		{"breakdown", &space, []string{"space_breakdown"}},
		{"quota", &quota, []string{"quota"}},
		{"space", &measured, []string{"fs_avail_bytes", "quota_checked", "admission_space"}},
		{"records", &records, []string{"records", "records_transient"}},
	}
	failed := make([]error, len(groups))
	var wg sync.WaitGroup
	for i, g := range groups {
		wg.Add(1)
		go func() {
			defer wg.Done()
			bound := cfg.fsTimeout()
			if g.name == "records" {
				bound += cfg.readonlyPluginTimeout()
			}
			failed[i] = fsRead(cfg, cfg.path, g.name, bound, g.out)
		}()
	}
	wg.Wait()
	ok := map[string]bool{}
	for i, g := range groups {
		ok[g.name] = failed[i] == nil
		if failed[i] != nil {
			for _, field := range g.fields {
				facts[field] = nil
				errs[field] = failed[i].Error()
			}
		}
	}
	if ok["state"] {
		for k, v := range st.Daemon {
			facts[k] = v
		}
		facts["head"] = st.Head
		if st.HeadError != "" {
			facts["head_error"] = st.HeadError
		}
		facts["paused"] = st.Paused
		if st.Admissions != nil {
			facts["admissions_counter"] = *st.Admissions
			facts["admissions_counter_valid"] = st.AdmissionsValid
		} else {
			delete(facts, "admissions_counter")
			delete(facts, "admissions_counter_valid")
		}
		if st.LastSweep != "" {
			facts["last_sweep"] = st.LastSweep
		} else {
			delete(facts, "last_sweep")
		}
		if st.DiscardedError != "" {
			facts["discarded_error"] = st.DiscardedError
		} else {
			facts["discarded_bytes"] = st.DiscardedBytes
			facts["discarded_records"] = st.DiscardedRecords
		}
		if st.Space != nil {
			facts["space"] = st.Space
			// The daemon's own memory ceiling (memory.max of its leaf
			// <service>/daemon, service_memory_max_bytes) and its usage,
			// as the sampler read them.
			if limit, ok := st.Space["daemon_memory_max"]; ok {
				facts["memory_limit_bytes"] = limit
				facts["memory_current_bytes"] = st.Space["daemon_memory_current"]
			}
		}
		if st.AuditDrops != nil {
			facts["audit_records_dropped"] = *st.AuditDrops
		} else {
			facts["audit_records_dropped"] = "unknown (counter missing)"
		}
	}
	if failed[len(groups)-1] != nil && !errors.Is(failed[len(groups)-1], errFSUnresponsive) {
		return fmt.Errorf("status: walk snapshots: %w", failed[len(groups)-1])
	}
	if ok["records"] {
		facts["records"] = records.Total
		for kind, n := range records.Kinds {
			facts["records_"+kind] = n
		}
		facts["records_transient"] = records.Managed
	}
	if ok["dirs"] {
		if dirs.BackendDirs != nil {
			facts["backend_dirs"] = *dirs.BackendDirs
		}
		facts["leases_held"] = strings.Join(dirs.LeasesHeld, ",")
		if dirs.LeaseFiles != nil {
			facts["lease_files"] = *dirs.LeaseFiles
		}
		if dirs.PublicationDepth != nil {
			facts["publication_queue_depth"] = *dirs.PublicationDepth
		}
		if dirs.TrainDepths != nil {
			facts["train_queue_depth"] = dirs.TrainDepths
		}
	}
	if ok["projects"] {
		facts["stale_registrations"], facts["owner_passes"] = projects.Stale, projects.Passes
		// Repositories whose core.fsync does not cover refs, loose objects
		// and packs; the next maintenance period (and daemon start) sets it.
		facts["repos_without_fsync"] = strings.Join(projects.ReposWithoutFsync, ",")
	}
	if ok["quota"] {
		facts["quota"] = quota
	}
	if ok["space"] {
		h, err := measured.Headroom, error(nil)
		switch {
		case measured.Error != "":
			err = errors.New(measured.Error)
		case cfg.MaxBackendBytes == 0:
		case !ok["records"]:
			err = fmt.Errorf("space check: backend usage: %s", errs["records"])
		case records.BackendError != "":
			err = fmt.Errorf("space check: backend usage: %s", records.BackendError)
		default:
			h.BackendBytes, h.BackendKnown = records.BackendBytes, true
		}
		delete(facts, "fs_avail_bytes")
		delete(facts, "quota_checked")
		delete(facts, "admission_space")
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
	}
	if asJSON {
		// "space" is the daemon's ledger (above); the measured consumers
		// are "space_breakdown". Unavailable fields are null; why is in
		// "errors" (always present, empty when everything answered).
		if ok["breakdown"] {
			facts["space_breakdown"] = space
		}
		if ok["projects"] {
			facts["reserves"] = projects.Reserves
		}
		facts["errors"] = errs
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
		if why, gone := errs[key]; gone {
			fmt.Fprintf(clientStdout, "%s=unknown (%s)\n", key, why)
			continue
		}
		fmt.Fprintf(clientStdout, "%s=%v\n", key, facts[key])
	}
	for _, r := range projects.Reserves {
		fmt.Fprintln(clientStdout, r.String())
	}
	printSpace(space)
	return nil
}

// statusStateFacts is the fs-read group "state": the files of the state
// directory status shows.
type statusStateFacts struct {
	Daemon           map[string]any `json:"daemon"`
	Head             string         `json:"head"`
	HeadError        string         `json:"head_error,omitempty"`
	Paused           string         `json:"paused"`
	Admissions       *int           `json:"admissions,omitempty"`
	AdmissionsValid  bool           `json:"admissions_valid"`
	LastSweep        string         `json:"last_sweep,omitempty"`
	DiscardedBytes   uint64         `json:"discarded_bytes"`
	DiscardedRecords int            `json:"discarded_records"`
	DiscardedError   string         `json:"discarded_error,omitempty"`
	Space            map[string]any `json:"space,omitempty"`
	AuditDrops       *int           `json:"audit_drops,omitempty"`
}

func readStatusState(cfg *Config) statusStateFacts {
	var st statusStateFacts
	st.Daemon = map[string]any{}
	daemonFacts(cfg, st.Daemon)
	delete(st.Daemon, "release") // computed by status itself
	delete(st.Daemon, "state_format_version")
	head, err := readHead(cfg.State)
	st.Head = head
	if err != nil {
		st.HeadError = err.Error()
	}
	if data, err := os.ReadFile(cfg.pausedFile()); err == nil {
		st.Paused = strings.TrimSpace(string(data))
	}
	if count, valid, err := atoiFile(filepath.Join(cfg.State, "admissions")); err == nil {
		st.Admissions, st.AdmissionsValid = &count, valid
	}
	stamp, stampErr := os.Stat(filepath.Join(cfg.State, "maintenance.stamp"))
	if stampErr == nil {
		st.LastSweep = stamp.ModTime().UTC().Format("2006-01-02T15:04:05Z")
	}
	if info, err := os.Stat(maintenanceDeferredPath(cfg)); err == nil && (stampErr != nil || info.ModTime().After(stamp.ModTime())) {
		st.LastSweep = "deferred at " + info.ModTime().UTC().Format("2006-01-02T15:04:05Z") + " (builds held the maintenance lock; retried with backoff)"
	}
	if n, recs, err := discardedBytes(cfg); err != nil {
		st.DiscardedError = err.Error()
	} else {
		st.DiscardedBytes, st.DiscardedRecords = n, recs
	}
	// The daemon's space ledger (B1-B4), as its sampler last wrote it.
	if data, err := os.ReadFile(spaceViewPath(cfg)); err == nil {
		var view map[string]any
		if json.Unmarshal(data, &view) == nil {
			st.Space = view
		}
	}
	if n, ok := (auditDrops{filepath.Join(reserveDir(cfg), reserveCounter)}).count(); ok {
		st.AuditDrops = &n
	}
	return st
}

// statusDirFacts is the fs-read group "dirs": the backend directories, the
// leases and the queues, read without taking a lock or removing anything.
type statusDirFacts struct {
	BackendDirs      *int           `json:"backend_dirs,omitempty"`
	LeasesHeld       []string       `json:"leases_held"`
	LeaseFiles       *int           `json:"lease_files,omitempty"`
	PublicationDepth *int           `json:"publication_depth,omitempty"`
	TrainDepths      map[string]int `json:"train_depths,omitempty"`
}

// heldReadOnly reports whether someone holds a lock on PATH, opening it
// read-only (a lease or a ticket; a read-only command takes no write access).
func heldReadOnly(path string) (bool, error) {
	f, err := os.Open(path)
	if errors.Is(err, os.ErrNotExist) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	defer f.Close()
	if err := unix.Flock(int(f.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
		if errors.Is(err, unix.EWOULDBLOCK) {
			return true, nil
		}
		return false, err
	}
	return false, nil
}

// liveTickets counts the held tickets of a queue directory (status's depth:
// no queue lock, no removal of a dead holder's ticket).
func liveTickets(dir string) (int, error) {
	entries, err := os.ReadDir(dir)
	if errors.Is(err, os.ErrNotExist) {
		return 0, nil
	}
	if err != nil {
		return 0, err
	}
	live := 0
	for _, entry := range entries {
		if !strings.HasSuffix(entry.Name(), ".ticket") {
			continue
		}
		if held, err := heldReadOnly(filepath.Join(dir, entry.Name())); err == nil && held {
			live++
		}
	}
	return live, nil
}

func readStatusDirs(cfg *Config) statusDirFacts {
	var d statusDirFacts
	if dirs, err := os.ReadDir(filepath.Join(cfg.Root, "snapshots")); err == nil {
		n := len(dirs)
		d.BackendDirs = &n
	}
	if entries, err := os.ReadDir(cfg.leaseDir()); err == nil {
		for _, entry := range entries {
			if held, err := heldReadOnly(filepath.Join(cfg.leaseDir(), entry.Name())); err == nil && held {
				d.LeasesHeld = append(d.LeasesHeld, strings.TrimSuffix(entry.Name(), ".lease"))
			}
		}
		slices.Sort(d.LeasesHeld)
		n := len(entries)
		d.LeaseFiles = &n
	}
	if depth, err := liveTickets(publicationQueue(cfg).dir); err == nil {
		d.PublicationDepth = &depth
	}
	if names, err := trainNames(cfg); err == nil {
		d.TrainDepths = map[string]int{}
		for _, name := range names {
			if depth, err := liveTickets(trainQueue(cfg, name).dir); err == nil {
				d.TrainDepths[name] = depth
			}
		}
	}
	return d
}

// statusProjectFacts is the fs-read group "projects".
type statusProjectFacts struct {
	Stale             string         `json:"stale"`
	Passes            string         `json:"passes"`
	Reserves          []reserveState `json:"reserves"`
	ReposWithoutFsync []string       `json:"repos_without_fsync"`
}

func readStatusProjects(cfg *Config) statusProjectFacts {
	var p statusProjectFacts
	p.Stale, p.Passes = staleRegistrations(cfg)
	p.Reserves = engineReserves(cfg)
	p.ReposWithoutFsync = reposWithoutFsync(cfg)
	return p
}

// statusRecordFacts is the fs-read group "records": the plugin's records
// and, when max_backend_bytes is set, its backend usage.
type statusRecordFacts struct {
	Total        int            `json:"total"`
	Kinds        map[string]int `json:"kinds"`
	Managed      int            `json:"managed"`
	BackendBytes uint64         `json:"backend_bytes"`
	BackendError string         `json:"backend_error,omitempty"`
}

func readStatusRecords(cfg *Config) (statusRecordFacts, error) {
	out := statusRecordFacts{Kinds: map[string]int{}}
	sn, closeConn, err := dial(cfg)
	if err != nil {
		return out, err
	}
	defer closeConn()
	ctx := context.Background()
	ro := readOnly{sn, cfg.readonlyPluginTimeout()}
	if err := ro.Walk(ctx, func(_ context.Context, info snapshots.Info) error {
		out.Total++
		out.Kinds[strings.ToLower(info.Kind.String())]++
		if managedName.MatchString(info.Name) {
			out.Managed++
		}
		return nil
	}); err != nil {
		return out, err
	}
	if cfg.MaxBackendBytes != 0 {
		if total, err := backendUsage(ctx, ro); err != nil {
			out.BackendError = err.Error()
		} else {
			out.BackendBytes = total
		}
	}
	return out, nil
}

// statusSpaceFacts is the fs-read group "space": measure without the
// plugin's backend usage (status adds it, under the plugin deadline).
type statusSpaceFacts struct {
	Headroom headroom `json:"headroom"`
	Error    string   `json:"error,omitempty"`
}

func readStatusSpace(cfg *Config) statusSpaceFacts {
	h, err := measure(context.Background(), cfg, nil)
	out := statusSpaceFacts{Headroom: h}
	if err != nil {
		out.Error = err.Error()
	}
	return out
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

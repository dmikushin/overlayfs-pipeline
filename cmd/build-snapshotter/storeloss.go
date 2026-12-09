package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"slices"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// R7: the store (snapshot backend, views, warm trees, caches) may live on
// tmpfs and vanish with a reboot, while the state, the canonical repositories
// and the projects' records survive on disk.
//
// Store loss. The store carries an id written at init (Root/.store-id) and
// recorded in the state (State/store-id); before it listens the daemon
// compares them. On a mismatch it records the time, resets the state that
// pointed into the store, reads the quota, and writes the new id last (a
// daemon killed at any step repeats it at its next start).
//
// Restart policy (the docker model). `up` stays the operator's manual action
// and `down` means "not running, do not bring back". A project file may say
// `restart: unless-stopped` (the default) or `restart: no`; for a project that is
// recorded up, the daemon restores what its runtime needs whenever it is
// missing (at start, every maintenance period, and when a request finds it
// missing): its landing path and cache directories, and the generation of its
// published tip. That is the container's start, not `up`: no ref moves, the
// epoch and the project record do not change. With `restart: no` nothing
// is restored: the project's land and exec refuse with 75 naming the
// missing part and its time; the service records it (status, logs). No
// refusal to a client names an operator command. No environment fault reaches the train:
// no rejection log ever blames a candidate for it.

func storeIDPath(cfg *Config) string    { return filepath.Join(cfg.Root, ".store-id") }
func recordedIDPath(cfg *Config) string { return filepath.Join(cfg.State, "store-id") }

// lossJournalPath is the store-loss journal: one JSON line per loss
// (lossRecord), appended and never rewritten, so every loss keeps its own
// time and what it took.
func lossJournalPath(cfg *Config) string { return filepath.Join(cfg.State, "store-losses.jsonl") }

// adoptPendingPath marks a store adopted without an id whose generation check
// (it needs the plugin server, so it runs after the daemon serves) has not
// completed yet: a daemon killed in between runs the check at its next start.
func adoptPendingPath(cfg *Config) string { return filepath.Join(cfg.State, "store-adopt-pending") }

// bootIDPath records the boot whose processes own the per-boot state (leases,
// mount points, the admission counter).
func bootIDPath(cfg *Config) string { return filepath.Join(cfg.State, "boot-id") }

// restoreStatePath keeps a project's restore series (restoreState) across
// daemon restarts.
func restoreStatePath(cfg *Config, name string) string {
	return filepath.Join(cfg.State, "restore", name+".json")
}

// runtimeStatePath is where the daemon shows each project's runtime state to
// request processes (status, worktree ls): display only, never a gate.
func runtimeStatePath(cfg *Config, name string) string {
	return filepath.Join(cfg.State, "runtime", name+".json")
}

// writeStoreID gives the store a new id, in the store and in the state.
func writeStoreID(cfg *Config) error {
	id := newID()
	if err := os.MkdirAll(cfg.Root, 0700); err != nil {
		return err
	}
	// The new id is journaled in the state first: a kill between the two
	// writes below leaves store == pending != recorded, which
	// finishStoreID completes instead of taking it for a store loss.
	if err := writeAtomic(pendingIDPath(cfg), []byte(id+"\n")); err != nil {
		return fmt.Errorf("journal store id: %w", err)
	}
	killPoint("storeid-pending")
	if err := writeAtomic(storeIDPath(cfg), []byte(id+"\n")); err != nil {
		return fmt.Errorf("write store id: %w", err)
	}
	killPoint("storeid-store")
	if err := writeAtomic(recordedIDPath(cfg), []byte(id+"\n")); err != nil {
		return fmt.Errorf("record store id: %w", err)
	}
	return os.Remove(pendingIDPath(cfg))
}

func pendingIDPath(cfg *Config) string { return filepath.Join(cfg.State, "store-id.pending") }

// finishStoreID resolves a writeStoreID that was killed: if the store
// already carries the pending id, the state records it (roll forward);
// otherwise the store was not touched and the journal is dropped (roll back).
// A store cleared after the store write (current empty) is a real loss.
func finishStoreID(cfg *Config) error {
	pending := readTrim(pendingIDPath(cfg))
	if pending == "" {
		_ = os.Remove(pendingIDPath(cfg))
		return nil
	}
	if readTrim(storeIDPath(cfg)) == pending && readTrim(recordedIDPath(cfg)) != pending {
		if err := writeAtomic(recordedIDPath(cfg), []byte(pending+"\n")); err != nil {
			return fmt.Errorf("record store id: %w", err)
		}
		logger.Warn("store id write interrupted earlier; finished", "store_id", pending)
	}
	return os.Remove(pendingIDPath(cfg))
}

func readTrim(path string) string {
	data, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	return strings.TrimSpace(string(data))
}

// storeKillPoint is a test hook: BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT=<step>
// kills the daemon at that step of the recovery.
func storeKillPoint(step string) {
	if testHook("STORE_HANG_AT") == step {
		select {} // a test's hung filesystem: the start deadline must name it
	}
	if testHook("STORE_KILL_AT") == step {
		_ = syscall.Kill(os.Getpid(), syscall.SIGKILL)
	}
}

// StoreRecoverySteps are the kill points of the daemon's start-time recovery
// (recoverStore and checkAdoption), in order.
var StoreRecoverySteps = []string{"boot-reset", "boot-id", "adopt-marked", "adopted-id", "record", "reset", "quota", "id", "adopt-recorded"}

// RestoreKillPoints are the kill points of a project's restore (startRestore).
var RestoreKillPoints = []string{"restore-started"}

// Causes of a loss record.
const (
	lossMismatch = "store id mismatch"
	lossAdopted  = "store adopted without an id; projects recorded up lacked their generation"
)

// lossRecord is one line of the store-loss journal.
type lossRecord struct {
	Time       string   `json:"time"`
	Cause      string   `json:"cause"`
	RecordedID string   `json:"recorded_id"`
	StoreID    string   `json:"store_id"`
	Projects   []string `json:"projects"`
	// Adoption is the id of the adoption a lossAdopted record is for.
	Adoption string `json:"adoption,omitempty"`
	// ObservedTime is the clock's time when it was older than the last
	// record's (Time then repeats the last record's).
	ObservedTime string `json:"observed_time,omitempty"`
	// Worktrees per project, as uid/name, from the worktree registry when it
	// survived the loss; a project whose registry is gone is absent.
	Worktrees map[string][]string `json:"worktrees,omitempty"`
}

// lossJournalKeep is how many records the journal keeps (the oldest go).
const lossJournalKeep = 1000

// appendLoss appends REC to the journal and makes it durable (file and
// directory synced) before it returns. Records stay in time order: a record
// older than the last one (a clock step back) takes the last one's time,
// and its own is kept as observed_time.
func appendLoss(cfg *Config, rec lossRecord) error {
	path := lossJournalPath(cfg)
	losses, err := readLosses(cfg)
	if err != nil {
		return fmt.Errorf("store-loss journal: read %s: %w", path, err)
	}
	if n := len(losses); n > 0 && rec.Time < losses[n-1].Time {
		logger.Warn("store-loss record older than the journal's last; recorded at the last one's time", "time", rec.Time, "last", losses[n-1].Time)
		rec.ObservedTime, rec.Time = rec.Time, losses[n-1].Time
	}
	if len(losses) >= lossJournalKeep {
		// Rotation: the newest lossJournalKeep-1 records are rewritten
		// atomically, then this one is appended.
		var kept []byte
		for _, old := range losses[len(losses)-(lossJournalKeep-1):] {
			line, _ := json.Marshal(old)
			kept = append(append(kept, line...), '\n')
		}
		if err := writeAtomic(path, kept); err != nil {
			return fmt.Errorf("store-loss journal: rotate %s: %w", path, err)
		}
	}
	data, err := json.Marshal(rec)
	if err != nil {
		return err
	}
	file, err := os.OpenFile(path, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0600)
	if err != nil {
		return fmt.Errorf("store-loss journal: open %s: %w", path, err)
	}
	_, werr := file.Write(append(data, '\n'))
	if werr == nil {
		werr = file.Sync()
	}
	if err := errors.Join(werr, file.Close()); err != nil {
		return fmt.Errorf("store-loss journal: append to %s: %w", path, err)
	}
	dir, err := os.Open(cfg.State)
	if err != nil {
		return err
	}
	defer dir.Close()
	return dir.Sync()
}

// readLosses reads the journal, oldest first. A line that does not parse (a
// write torn by a crash) is skipped and logged.
func readLosses(cfg *Config) ([]lossRecord, error) {
	data, err := os.ReadFile(lossJournalPath(cfg))
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	var out []lossRecord
	for i, line := range strings.Split(string(data), "\n") {
		if strings.TrimSpace(line) == "" {
			continue
		}
		var rec lossRecord
		if err := json.Unmarshal([]byte(line), &rec); err != nil {
			logger.Warn("store-loss journal: unreadable line skipped", "path", lossJournalPath(cfg), "line", i+1, "error", err)
			continue
		}
		out = append(out, rec)
	}
	return out, nil
}

// projectsUp lists the projects recorded up (not down), with their worktrees
// as the surviving worktree registries name them.
func projectsUp(cfg *Config) ([]string, map[string][]string) {
	names, err := projectNames(cfg)
	if err != nil {
		logger.Warn("store-loss record: list projects", "error", err)
	}
	up := []string{}
	worktrees := map[string][]string{}
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil || p.state.Down {
			continue
		}
		up = append(up, name)
		if cfg.WorktreeLayers == "" {
			continue
		}
		data, err := os.ReadFile(filepath.Join(cfg.WorktreeLayers, name, "registry.json"))
		if err != nil {
			continue
		}
		var reg map[string]json.RawMessage
		if json.Unmarshal(data, &reg) == nil {
			keys := make([]string, 0, len(reg))
			for k := range reg {
				keys = append(keys, k)
			}
			sort.Strings(keys)
			worktrees[name] = keys
		}
	}
	return up, worktrees
}

// currentBootID is the kernel's boot id (a test names another one with
// BUILD_SNAPSHOTTER_TEST_BOOT_ID to stand for a reboot).
func currentBootID() (string, error) {
	if id := testHook("BOOT_ID"); id != "" {
		return id, nil
	}
	data, err := os.ReadFile("/proc/sys/kernel/random/boot_id")
	if err != nil {
		return "", fmt.Errorf("read boot id: %w", err)
	}
	return strings.TrimSpace(string(data)), nil
}

// resetBoot clears the per-boot state a previous boot left (lease files,
// mount points, the admission counter): no process of that boot holds them.
// It is keyed by the boot id, not the store id: a store on disk keeps its id
// across a reboot, and a store lost without a reboot may still have live
// lease holders. The boot id is written last (killed in between, the next
// start repeats the reset).
func resetBoot(cfg *Config) error {
	boot, err := currentBootID()
	if err != nil {
		return err
	}
	recorded := readTrim(bootIDPath(cfg))
	if recorded == boot {
		return nil
	}
	if recorded == "" {
		// No boot recorded (the first start of this version, or a handover
		// from one without boot ids): the leases may be held by live
		// processes of this boot, so nothing is reset.
		logger.Warn("no boot id recorded: per-boot state kept as it is (its holders may be alive); recording this boot", "boot_id", boot)
		if err := os.MkdirAll(cfg.State, 0700); err != nil {
			return err
		}
		if err := writeAtomic(bootIDPath(cfg), []byte(boot+"\n")); err != nil {
			return fmt.Errorf("boot reset: record boot id: %w", err)
		}
		return nil
	}
	logger.Info("new boot: clearing the previous boot's leases, mount points and admission counter",
		"recorded_boot_id", readTrim(bootIDPath(cfg)), "boot_id", boot)
	if err := os.Remove(filepath.Join(cfg.State, "admissions")); err != nil && !errors.Is(err, os.ErrNotExist) {
		return fmt.Errorf("boot reset: %w", err)
	}
	for _, dir := range []string{cfg.leaseDir(), cfg.mountDir()} {
		entries, _ := os.ReadDir(dir)
		for _, e := range entries {
			// Mount points are empty directories after a reboot; anything
			// else is left and logged, never removed recursively.
			if err := os.Remove(filepath.Join(dir, e.Name())); err != nil {
				logger.Warn("boot reset: state entry left in place", "path", filepath.Join(dir, e.Name()), "error", err)
			}
		}
	}
	storeKillPoint("boot-reset")
	if err := os.MkdirAll(cfg.State, 0700); err != nil {
		return err
	}
	if err := writeAtomic(bootIDPath(cfg), []byte(boot+"\n")); err != nil {
		return fmt.Errorf("boot reset: record boot id: %w", err)
	}
	storeKillPoint("boot-id")
	return nil
}

// recoverStore runs before the daemon serves requests. What the projects need
// back is decided afterwards by the runtime checks, under each project's
// policy. Every loss appends its own record to the journal; a daemon killed at
// any step repeats it at its next start without a second record.
func recoverStore(cfg *Config) error {
	if err := resetBoot(cfg); err != nil {
		return err
	}
	if err := finishStoreID(cfg); err != nil {
		return err
	}
	recorded, current := readTrim(recordedIDPath(cfg)), readTrim(storeIDPath(cfg))
	if recorded == "" || recorded != current {
		// A new adoption or a loss: an adoption whose check never completed
		// (its daemon died after the id was written) is not this event's; it
		// is discarded before any record is written, so it never yields a
		// second, stale record.
		if mark := readTrim(adoptPendingPath(cfg)); mark != "" {
			logger.Warn("store recovery: discarding the mark of an earlier adoption whose check never completed",
				"mark", mark, "recorded_id", recorded, "store_id", current)
			if err := os.Remove(adoptPendingPath(cfg)); err != nil {
				return fmt.Errorf("store recovery: discard adoption mark: %w", err)
			}
		}
	}
	if recorded == "" && current == "" {
		// A pipeline from before store ids, or a fresh one, or both lost:
		// the store is adopted and given an id; checkAdoption (once the
		// plugin server runs) records a loss if a project lacks its
		// generation.
		// The mark: the adoption's time and id (a record names its adoption).
		mark := time.Now().UTC().Format(time.RFC3339) + " " + newID()
		if err := writeAtomic(adoptPendingPath(cfg), []byte(mark+"\n")); err != nil {
			return fmt.Errorf("store recovery: mark adoption: %w", err)
		}
		storeKillPoint("adopt-marked")
		if err := writeStoreID(cfg); err != nil {
			return err
		}
		storeKillPoint("adopted-id")
		return nil
	}
	if recorded != "" && recorded == current {
		return nil
	}
	losses, err := readLosses(cfg)
	if err != nil {
		return fmt.Errorf("store recovery: read %s: %w", lossJournalPath(cfg), err)
	}
	// The recorded id changes only when a recovery completes, so a record
	// with this recorded id is this loss's, written by a killed start.
	if n := len(losses); n == 0 || losses[n-1].Cause != lossMismatch || losses[n-1].RecordedID != recorded {
		projects, worktrees := projectsUp(cfg)
		rec := lossRecord{Time: time.Now().UTC().Format(time.RFC3339), Cause: lossMismatch, RecordedID: recorded,
			StoreID: current, Projects: projects, Worktrees: worktrees}
		if err := appendLoss(cfg, rec); err != nil {
			return fmt.Errorf("store recovery: %w", err)
		}
		logger.Error("store lost: its id does not match the state's (the store's filesystem was cleared, e.g. a reboot of tmpfs); recovering",
			"store", cfg.Root, "recorded_id", recorded, "store_id", current, "time", rec.Time, "projects", projects)
	}
	storeKillPoint("record")
	if err := os.Remove(filepath.Join(cfg.State, "head")); err != nil && !errors.Is(err, os.ErrNotExist) {
		return fmt.Errorf("store recovery: %w", err)
	}
	storeKillPoint("reset")
	if h, err := measure(context.Background(), cfg, nil); err != nil {
		logger.Error("store recovery: quota check fails closed until it is restored", "error", err)
	} else {
		logger.Info("store recovery: quota read", "checked", h.QuotaChecked, "limit_bytes", h.QuotaLimit, "used_bytes", h.QuotaUsed)
	}
	storeKillPoint("quota")
	if err := writeStoreID(cfg); err != nil {
		return err
	}
	storeKillPoint("id")
	return nil
}

// checkAdoption completes an adoption (recoverStore): the projects recorded
// up are checked for their generation; if any lacks it, the store was lost
// and a loss record is written with the adoption's time. It needs the plugin
// server; a check that fails keeps the mark and runs again next period.
func checkAdoption(ctx context.Context, cfg *Config) error {
	when, adoption, _ := strings.Cut(readTrim(adoptPendingPath(cfg)), " ")
	if when == "" {
		return nil
	}
	projects, worktrees := projectsUp(cfg)
	var lacking []string
	for _, name := range projects {
		p, err := loadProject(cfg, name)
		if err != nil {
			return err
		}
		if p.file.Landing == nil {
			continue
		}
		_, generationMissing, err := p.missingRuntime(ctx)
		if err != nil {
			return fmt.Errorf("adoption check of %s: %w", name, err)
		}
		if generationMissing {
			lacking = append(lacking, name)
		}
	}
	if len(lacking) > 0 {
		losses, err := readLosses(cfg)
		if err != nil {
			return err
		}
		if n := len(losses); n == 0 || losses[n-1].Cause != lossAdopted || losses[n-1].Adoption != adoption {
			if err := appendLoss(cfg, lossRecord{Time: when, Cause: lossAdopted, StoreID: readTrim(storeIDPath(cfg)),
				Projects: lacking, Adoption: adoption, Worktrees: worktrees}); err != nil {
				return err
			}
			logger.Error("store lost: the store had no id and projects recorded up lack their generation", "time", when, "projects", lacking)
		}
	}
	storeKillPoint("adopt-recorded")
	if err := os.Remove(adoptPendingPath(cfg)); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	return nil
}

// restarts reports the restart policy: unless-stopped (the default)
// restores a project that is up; no does not. A project that is down (the
// operator's down) is never brought back.
func (p *project) restarts() bool {
	return p.file.Restart == "unless-stopped"
}

// missingRuntime names what of the project's runtime is missing ("" when
// nothing): its landing path, a cache directory, the generation of its
// published line (generationMissing). An error means the check itself failed.
func (p *project) missingRuntime(ctx context.Context) (missing string, generationMissing bool, err error) {
	if p.file.Landing == nil {
		return "", false, nil
	}
	var parts []string
	if _, err := boundedStat(p.cfg, p.file.Landing.Path); errors.Is(err, os.ErrNotExist) {
		parts = append(parts, "its landing path "+p.file.Landing.Path)
	} else if err != nil {
		return "", false, fmt.Errorf("stat landing path %s: %w", p.file.Landing.Path, err)
	}
	for name, cache := range p.file.Landing.Caches {
		dir := cache.Path
		if _, err := boundedStat(p.cfg, dir); errors.Is(err, os.ErrNotExist) {
			parts = append(parts, fmt.Sprintf("its cache %s (%s)", name, dir))
		} else if err != nil {
			return "", false, fmt.Errorf("stat cache %s: %w", dir, err)
		}
	}
	sn, closeConn, err := dial(p.cfg)
	if err != nil {
		return "", false, err
	}
	records, err := walkRecords(ctx, sn)
	closeConn()
	if err != nil {
		return "", false, fmt.Errorf("walk the plugin's snapshot records (%s): %w", p.cfg.Socket, err)
	}
	generation, err := generationOf(ctx, p, records)
	if err != nil {
		return "", false, fmt.Errorf("git: find the generation of %s in %s: %w", publishedRef, p.repo, err)
	}
	if generation == "" {
		parts = append(parts, fmt.Sprintf("the snapshot of its published line (epoch %d)", p.state.Epoch))
	}
	return strings.Join(parts, ", "), generation == "", nil
}

// restoreState is one restartable project's restore series, in the daemon;
// all but running is kept in restoreStatePath, so a restarted daemon keeps
// the attempt count, the last error and the retry time.
type restoreState struct {
	since    time.Time // the restore (or its failing series) began
	running  bool
	failed   string    // the last restore's own error
	attempts int       // restores started in this series
	next     time.Time // a failed restore is retried from then on
	// While it runs: cancel ends it (an operator's up takes over), done
	// closes when it has ended and its supervisor is gone.
	cancel context.CancelFunc
	done   chan struct{}
}

type restoreRecord struct {
	Since    time.Time `json:"since"`
	Failed   string    `json:"failed,omitempty"`
	Attempts int       `json:"attempts"`
	Next     time.Time `json:"next"`
}

// persistRestore writes the project's restore series (nil: it ended). A
// failure is logged with its cause and returned.
func persistRestore(cfg *Config, name string, s *restoreState) error {
	path := restoreStatePath(cfg, name)
	var err error
	if s == nil {
		if err = os.Remove(path); errors.Is(err, os.ErrNotExist) {
			err = nil
		}
	} else if err = os.MkdirAll(filepath.Dir(path), 0700); err == nil {
		data, _ := json.Marshal(restoreRecord{Since: s.since, Failed: s.failed, Attempts: s.attempts, Next: s.next})
		err = writeAtomic(path, append(data, '\n'))
	}
	if err != nil {
		logger.Error("restore state not saved: a daemon restart would forget it", "project", name, "path", path, "error", err)
	}
	return err
}

// loadRestores reads the restore series a previous daemon left (at start,
// before any check): a series killed while running resumes with its count.
func loadRestores(cfg *Config) {
	dir := filepath.Dir(restoreStatePath(cfg, "x"))
	entries, err := os.ReadDir(dir)
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		logger.Error("restore state unreadable", "path", dir, "error", err)
	}
	restorer.Lock()
	defer restorer.Unlock()
	for _, e := range entries {
		name, ok := strings.CutSuffix(e.Name(), ".json")
		if !ok {
			continue
		}
		var rec restoreRecord
		data, err := os.ReadFile(filepath.Join(dir, e.Name()))
		if err == nil {
			err = json.Unmarshal(data, &rec)
		}
		if err != nil {
			logger.Error("restore state unreadable; the series starts again", "project", name, "error", err)
			continue
		}
		restorer.state[name] = &restoreState{since: rec.Since, failed: rec.Failed, attempts: rec.Attempts, next: rec.Next}
		logger.Info("restore state resumed", "project", name, "attempts", rec.Attempts, "failed", rec.Failed, "next", rec.Next)
	}
}

// forgetRestore ends the project's restore series (its runtime is complete).
func forgetRestore(cfg *Config, name string) {
	restorer.Lock()
	_, had := restorer.state[name]
	delete(restorer.state, name)
	restorer.Unlock()
	if had {
		_ = persistRestore(cfg, name, nil)
	}
}

var restorer = struct {
	sync.Mutex
	state map[string]*restoreState
	// takenOver: an operator's up runs for the project after cancelling
	// its restore; no restore starts until it has ended.
	takenOver map[string]bool
	self      string
}{state: map[string]*restoreState{}, takenOver: map[string]bool{}}

// takeOverRestore is an operator's up for the project: a restore of it that
// runs is cancelled (its supervisor's whole PID namespace ends) and waited
// for, so the up gets the up lock; no restore of it starts until
// releaseTakeOver. Other projects are not touched.
func takeOverRestore(name string) {
	restorer.Lock()
	restorer.takenOver[name] = true
	s := restorer.state[name]
	if s == nil || !s.running {
		restorer.Unlock()
		return
	}
	cancel, done := s.cancel, s.done
	restorer.Unlock()
	logger.Warn("up takes over the project's restore; cancelling it", "project", name)
	cancel()
	<-done
}

func releaseTakeOver(name string) {
	restorer.Lock()
	delete(restorer.takenOver, name)
	restorer.Unlock()
}

// gateReason is why a gated request to the project is refused now ("" when
// it is not): a restore running or failed.
func gateReason(name string) string {
	restorer.Lock()
	defer restorer.Unlock()
	s := restorer.state[name]
	switch {
	case s == nil:
		return ""
	case s.running:
		return fmt.Sprintf("project %s: restoring since %s (its runtime was missing; restart policy); retry when it is done",
			name, s.since.UTC().Format(time.RFC3339))
	case s.failed != "":
		return fmt.Sprintf("project %s: restoring-failed since %s: %s; the daemon retries from %s; the service recorded it",
			name, s.since.UTC().Format(time.RFC3339), s.failed, s.next.UTC().Format(time.RFC3339))
	}
	return ""
}

// showRuntime records the project's runtime state for display (status,
// worktree ls); the time is when this state was first seen. Returns it.
func showRuntime(cfg *Config, name, state, detail string) string {
	_ = os.MkdirAll(filepath.Dir(runtimeStatePath(cfg, name)), 0700)
	since := time.Now().UTC().Format(time.RFC3339)
	var old map[string]string
	if data, err := os.ReadFile(runtimeStatePath(cfg, name)); err == nil && json.Unmarshal(data, &old) == nil && old["state"] == state && old["time"] != "" {
		since = old["time"]
	}
	data, _ := json.Marshal(map[string]string{"state": state, "detail": detail, "time": since})
	if err := writeAtomic(runtimeStatePath(cfg, name), append(data, '\n')); err != nil {
		logger.Error("runtime state not shown: status and worktree ls read a stale one", "project", name, "state", state,
			"path", runtimeStatePath(cfg, name), "error", err)
	}
	return since
}

// checkRuntimes runs at daemon start and every maintenance period: for each
// project that is up, what its runtime lacks is restored under the restart
// policy, or shown (restart: no). A check that fails is logged and shown as
// `state unknown`, and runs again next period.
func checkRuntimes(ctx context.Context, cfg *Config) {
	dropStaleLeases(ctx, cfg)
	if err := checkAdoption(ctx, cfg); err != nil {
		logger.Error("adoption check failed; retried next period", "error", err)
	}
	enforceGitFsync(cfg)
	names, err := projectNames(cfg)
	if err != nil {
		logger.Error("runtime check: list projects", "error", err)
		return
	}
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil {
			logger.Error("runtime check: read project", "project", name, "error", err)
			showRuntime(cfg, name, "state unknown", err.Error())
			continue
		}
		if p.state.Down || p.file.Landing == nil {
			continue
		}
		restorer.Lock()
		s := restorer.state[name]
		busy := s != nil && (s.running || (s.failed != "" && time.Now().Before(s.next)))
		restorer.Unlock()
		if busy {
			continue
		}
		missing, _, err := p.missingRuntime(ctx)
		switch {
		case err != nil:
			logger.Error("runtime check failed; retried next period", "project", name, "error", err)
			showRuntime(cfg, name, "state unknown", err.Error())
		case missing == "":
			forgetRestore(cfg, name)
			showRuntime(cfg, name, "up", "")
		case p.restarts():
			startRestore(ctx, cfg, name, missing)
		default:
			showRuntime(cfg, name, "down (runtime missing)", missing+"; restart policy is no")
		}
	}
}

// recheckAfterUp: an operator's up may have brought back a project whose
// restore failed; its failure state goes once its runtime is complete.
func recheckAfterUp(ctx context.Context, cfg *Config) {
	restorer.Lock()
	var failed []string
	for name, s := range restorer.state {
		if !s.running {
			failed = append(failed, name)
		}
	}
	restorer.Unlock()
	for _, name := range failed {
		p, err := loadProject(cfg, name)
		if err != nil {
			continue
		}
		if missing, _, err := p.missingRuntime(ctx); err == nil && missing == "" {
			restorer.Lock()
			if s := restorer.state[name]; s != nil && !s.running {
				delete(restorer.state, name)
				_ = persistRestore(cfg, name, nil)
			}
			restorer.Unlock()
			showRuntime(cfg, name, "up", "brought back by up")
		}
	}
}

// startRestore starts the project's restore unless one runs.
func startRestore(ctx context.Context, cfg *Config, name, missing string) {
	restorer.Lock()
	s := restorer.state[name]
	if s == nil {
		s = &restoreState{since: time.Now()}
		restorer.state[name] = s
	}
	if s.running || restorer.takenOver[name] {
		restorer.Unlock()
		return
	}
	rctx, cancel := context.WithCancel(ctx)
	s.running, s.cancel, s.done = true, cancel, make(chan struct{})
	done := s.done
	s.attempts++
	_ = persistRestore(cfg, name, s)
	attempt := s.attempts
	restorer.Unlock()
	storeKillPoint("restore-started")
	showRuntime(cfg, name, "restoring", missing)
	logger.Warn("restoring the project's runtime (restart policy)", "project", name, "missing", missing, "attempt", attempt)
	go func() {
		// Each project's restore on its own: a stuck one gates only its
		// project. The seed runs the adapter's build, which goes through
		// admission like any.
		defer close(done)
		defer cancel()
		err := superviseRestore(rctx, cfg, name)
		restorer.Lock()
		s.running, s.cancel = false, nil
		if errors.Is(err, errUpBusy) || ctx.Err() != nil {
			delete(restorer.state, name)
			restorer.Unlock()
			return
		}
		if err != nil {
			s.failed = err.Error()
			// Bounded backoff: one maintenance period, doubling, at most 32.
			s.next = time.Now().Add(time.Duration(cfg.ReapIntervalSeconds) * time.Second * time.Duration(1<<min(s.attempts-1, 5)))
			next, attempts := s.next, s.attempts
			_ = persistRestore(cfg, name, s)
			restorer.Unlock()
			logger.Error("restore failed; retried later", "project", name, "error", err, "attempt", attempts, "next", next)
			showRuntime(cfg, name, "restoring-failed", err.Error())
			return
		}
		delete(restorer.state, name)
		_ = persistRestore(cfg, name, nil)
		restorer.Unlock()
		logger.Info("project runtime restored", "project", name)
		showRuntime(cfg, name, "up", "restored")
		go extendWorktreeChain(ctx, cfg, restorer.self, name)
		kickFolderPass() // the project's folders are rebuilt on the re-seeded tip
	}()
}

var errUpBusy = errors.New("an up, down or restore holds the project")

// restoreBusyLine is what `restore-runtime` prints (exit 75) when an up,
// down or restore holds the project.
const restoreBusyLine = "restore-runtime: the project's up lock is held"

// superviseRestore runs the project's restore (`restore-runtime`) under a
// request supervisor, as a client request runs: the seed and everything it
// starts live in the supervisor's PID namespace. The supervisor gets
// SIGKILL when this daemon thread dies (parent-death signal), so a daemon
// killed outright leaves no seed and no up lock behind; at
// restore_timeout_seconds, or when ctx ends (an up takes over, the daemon
// stops), it gets SIGTERM and kills the namespace after
// cleanup_timeout_seconds. Returns the restore's own error.
func superviseRestore(ctx context.Context, cfg *Config, name string) error {
	tctx, cancel := context.WithTimeout(ctx, cfg.restoreTimeout())
	defer cancel()
	cmd := exec.CommandContext(tctx, restorer.self, "request-supervisor", strconv.Itoa(cfg.CleanupTimeoutSeconds), "0",
		restorer.self, "restore-runtime", "-config", cfg.path, "-project", name)
	cmd.Env = append(scrubEnv(os.Environ()), peerUIDEnv+"="+strconv.Itoa(os.Getuid()))
	cmd.Cancel = func() error { return cmd.Process.Signal(syscall.SIGTERM) }
	cmd.WaitDelay = cfg.cleanupTimeout() + 5*time.Second
	var out, errOut strings.Builder
	cmd.Stdout, cmd.Stderr = &out, &errOut
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true, Pdeathsig: syscall.SIGKILL} // see TestSpawnsLeadSessions
	// Pdeathsig fires when the creating OS thread exits; keep it.
	runtime.LockOSThread()
	defer runtime.UnlockOSThread()
	err := cmd.Run()
	lines := strings.Split(strings.TrimSpace(out.String()), "\n")
	last := lines[len(lines)-1]
	if text := strings.TrimSpace(errOut.String()); text != "" {
		logger.Info("restore output", "project", name, "stderr", tail(text, 2000))
	}
	switch {
	case tctx.Err() == context.DeadlineExceeded && ctx.Err() == nil:
		return fmt.Errorf("the restore of %s did not end within restore_timeout_seconds=%d and was killed: %s",
			name, int(cfg.restoreTimeout().Seconds()), tail(strings.TrimSpace(out.String()+"\n"+errOut.String()), 400))
	case err == nil:
		return nil
	case last == restoreBusyLine:
		return errUpBusy
	case last != "":
		return errors.New(last)
	}
	return fmt.Errorf("the restore of %s failed (%v): %s", name, err, tail(strings.TrimSpace(errOut.String()), 400))
}

func tail(text string, n int) string {
	if len(text) > n {
		return text[len(text)-n:]
	}
	return text
}

// restoreRuntime is `restore-runtime -project NAME`, run by the daemon
// under a request supervisor: the project's restore, its error printed as
// the last line of stdout.
func restoreRuntime(ctx context.Context, cfg *Config, name string) error {
	err := restoreProject(ctx, cfg, name)
	switch {
	case err == nil:
		return nil
	case errors.Is(err, errUpBusy):
		fmt.Println(restoreBusyLine)
		return exitStatus(exitTempfail)
	}
	fmt.Println(strings.ReplaceAll(err.Error(), "\n", " "))
	return exitStatus(exitFailure)
}

// restoreProject recreates what the project's runtime lacks, under its up
// lock (an operator's up waits): the landing path and cache directories, and
// the generation of its published tip, seeded as up seeds it. No ref moves;
// the epoch and the project record do not change.
func restoreProject(ctx context.Context, cfg *Config, name string) error {
	lock, err := upLock(cfg, name, "restoring")
	if err != nil {
		var busy refusal
		if errors.As(err, &busy) {
			return errUpBusy // an up or down runs: the next period looks again
		}
		return err
	}
	defer lock.Close()
	p, err := loadProject(cfg, name)
	if err != nil {
		return err
	}
	if p.state.Down {
		return nil // stopped meanwhile: not brought back
	}
	if err := preparePath(p.file.Landing.Path); err != nil {
		return err
	}
	for _, cache := range p.file.Landing.Caches {
		if err := preparePath(cache.Path); err != nil {
			return err
		}
	}
	_, generationMissing, err := p.missingRuntime(ctx)
	if err != nil || !generationMissing {
		return err
	}
	if err := p.checkQuota(ctx); err != nil {
		return err
	}
	current, err := gitText(p.repo, "rev-parse", "--verify", publishedRef)
	if err != nil {
		return fmt.Errorf("read the published line: %w", err)
	}
	lease, err := acquireLease(cfg, p.prefix(p.state.Epoch)+current, unix.LOCK_SH)
	if err != nil {
		return err
	}
	defer lease.Close()
	cmd, err := p.adapterCmd(p.state.Epoch, "--seed", current)
	if err != nil {
		return err
	}
	var out strings.Builder
	cmd.Stdout, cmd.Stderr = &out, &out
	// Stopped (SIGTERM from the supervisor: deadline, an up taking over, the
	// daemon stopping): the seed is killed; what it started dies with the
	// supervisor's PID namespace when this process exits.
	cmd.WaitDelay = time.Second
	if err := cmd.Start(); err != nil {
		return err
	}
	waited := make(chan error, 1)
	go func() { waited <- cmd.Wait() }()
	select {
	case err = <-waited:
	case <-ctx.Done():
		_ = cmd.Process.Kill()
		<-waited
		return fmt.Errorf("the seed of %s at %s was stopped (%v): %s", name, current[:12], ctx.Err(), tail(strings.TrimSpace(out.String()), 400))
	}
	if err != nil {
		return fmt.Errorf("the seed of %s at %s failed (%v): %s", name, current[:12], err, tail(strings.TrimSpace(out.String()), 400))
	}
	return nil
}

// runtimeGate is the daemon's check of a gated request, before anything of it
// runs: a restore running or failed refuses (75); otherwise what the
// project's runtime lacks is restored under its restart policy (landing path
// and caches at once; the generation by a restore, refused with 75 while it
// runs) or the request is refused with the cause (restart: no). Returns the
// refusal, or "". ctx bounds the gate's own checks (the request's deadline,
// cancelled when the request ends); daemonCtx is the daemon's lifetime: a
// restore the gate starts runs on it and outlives the request.
func runtimeGate(daemonCtx, ctx context.Context, cfg *Config, name string) string {
	if reason := gateReason(name); reason != "" {
		return reason
	}
	// The project load is bounded by the fsguard (request_timeout_seconds):
	// concurrent gates of one project share one in-flight load, and the gate
	// only reads the project it returns.
	p, err := boundedFS("load project "+name+" (its record and file in "+cfg.Projects+")", cfg.fsTimeout(), func() (*project, error) { return loadProject(cfg, name) })
	if errors.Is(err, errFSUnresponsive) {
		return fmt.Sprintf("runtime gate of project %s: %v; nothing was built", name, err)
	}
	if err != nil || p.state.Down || p.file.Landing == nil {
		return "" // the request itself reports these
	}
	missing, generationMissing, err := p.missingRuntime(ctx)
	if err != nil && ctx.Err() != nil {
		return fmt.Sprintf("runtime gate of project %s: %v; it did not finish within %ds (request_timeout_seconds); nothing was built", name, err, cfg.RequestTimeoutSeconds)
	}
	// Every step that writes the state or the project's directories is
	// bounded too (one in-flight call per project and step); the daemon
	// also stops waiting for the gate at its deadline (daemon.go).
	show := func(state, detail string) (string, error) {
		return boundedFS("record the runtime state of project "+name+" in "+cfg.State, cfg.fsTimeout(), func() (string, error) {
			return showRuntime(cfg, name, state, detail), nil
		})
	}
	hung := func(err error) string {
		return fmt.Sprintf("runtime gate of project %s: %v; nothing was built", name, err)
	}
	switch {
	case err != nil:
		if _, serr := show("state unknown", err.Error()); errors.Is(serr, errFSUnresponsive) {
			return hung(serr)
		}
		return fmt.Sprintf("project %s: its runtime cannot be checked (%v); nothing was built", name, err)
	case missing == "":
		return ""
	case !p.restarts():
		since, serr := show("down (runtime missing)", missing+"; restart policy is no")
		if errors.Is(serr, errFSUnresponsive) {
			return hung(serr)
		}
		return fmt.Sprintf("project %s is down: %s missing since %s; the service recorded it", name, missing, since)
	case !generationMissing:
		why, err := boundedFS("recreate the runtime directories of project "+name, cfg.fsTimeout(), func() (string, error) {
			lock, err := upLock(cfg, name, "restoring")
			if err != nil {
				return fmt.Sprintf("project %s: its runtime lacks %s and its up lock is held (an up or a restore of it runs): %v; retry when it is done", name, missing, err), nil
			}
			defer lock.Close()
			for _, dir := range append([]string{p.file.Landing.Path}, mapValues(p.file.Landing.Caches)...) {
				if err := preparePath(dir); err != nil {
					return fmt.Sprintf("project %s: recreating %s: %v", name, dir, err), nil
				}
			}
			return "", nil
		})
		if err != nil {
			return hung(err)
		}
		if why != "" {
			return why
		}
		logger.Warn("project runtime directories recreated (restart policy)", "project", name, "missing", missing)
		return ""
	default:
		if _, err := boundedFS("start the restore of project "+name, cfg.fsTimeout(), func() (struct{}, error) {
			startRestore(daemonCtx, cfg, name, missing)
			return struct{}{}, nil
		}); err != nil {
			return hung(err)
		}
		return gateReason(name)
	}
}

func mapValues(m map[string]cacheVolume) []string {
	out := make([]string, 0, len(m))
	for _, v := range m {
		out = append(out, v.Path)
	}
	return out
}

// requireRuntime is land's and exec's own check (also when run directly
// with -config, without the daemon): a project whose runtime lacks something
// is refused with the cause (75), before anything is built and before a
// landing enters the train.
func (p *project) requireRuntime(ctx context.Context) error {
	if p.state.Down {
		return nil // the down project's own refusal follows
	}
	missing, _, err := p.missingRuntime(ctx)
	if err != nil {
		return refusal{fmt.Errorf("project %s: its runtime cannot be checked (%v); nothing was built and no landing entered the train", p.name, err)}
	}
	if missing != "" {
		return refusal{fmt.Errorf("project %s is down: %s missing; nothing was built and no landing entered the train; the service recorded it",
			p.name, missing)}
	}
	return nil
}

// gatedRequest: the requests a missing runtime would make fail or mislead
// (landing, exec, the generation, and the worktree operations that build or
// hand out chains). Read-only ones (status, logs, config, ls, info, list) and
// up and down stay available.
func gatedRequest(argv []string) bool {
	switch argv[0] {
	case "land", "exec", "generation":
		return true
	case "wtchain":
		switch flagValue(argv[1:], "op") {
		case "ensure", "register", "extend", "compact", "rechain", "switch", "dedup":
			return true
		}
	}
	return false
}

// dropStaleLeases removes, at every maintenance period, a lease file that
// nobody holds and whose snapshot no longer exists (a store loss leaves them
// pointing at nothing), audited.
func dropStaleLeases(ctx context.Context, cfg *Config) {
	entries, err := os.ReadDir(cfg.leaseDir())
	if err != nil || len(entries) == 0 {
		return
	}
	sn, closeConn, err := dial(cfg)
	if err != nil {
		logger.Error("stale lease check: dial", "error", err)
		return
	}
	records, err := walkRecords(ctx, sn)
	closeConn()
	if err != nil {
		logger.Error("stale lease check: records", "error", err)
		return
	}
	keys := map[string]bool{}
	for name := range records {
		keys[leaseKey(name)] = true
	}
	for _, e := range entries {
		key, ok := strings.CutSuffix(e.Name(), ".lease")
		if !ok || keys[key] {
			continue
		}
		path := filepath.Join(cfg.leaseDir(), e.Name())
		// A lease is created and then flocked: one younger than a minute
		// may be on its way to being held.
		if info, err := e.Info(); err != nil || time.Since(info.ModTime()) < time.Minute {
			continue
		}
		file, err := os.OpenFile(path, os.O_RDWR|syscall.O_CLOEXEC, 0)
		if err != nil {
			continue
		}
		if unix.Flock(int(file.Fd()), unix.LOCK_EX|unix.LOCK_NB) == nil {
			if err := os.Remove(path); err == nil {
				auditLogger.Info("stale lease dropped: its snapshot no longer exists", "lease", key)
				logger.Info("stale lease dropped: its snapshot no longer exists", "lease", key)
			}
		}
		file.Close()
	}
}

// worktreesLostPath is the service's list of lost worktrees: one JSON line
// per worktree an owner's pass unregistered because its upper is gone, or a
// store loss took ({"time", "project", "uid", "name"}); entries older than
// worktreesLostKeep are dropped at the next append and by every
// maintenance round (pruneWorktreesLost). It pins no chain.
func worktreesLostPath(cfg *Config) string { return filepath.Join(cfg.State, "worktrees-lost.jsonl") }

const worktreesLostKeep = 30 * 24 * time.Hour

type worktreeLost struct {
	Time    string `json:"time"`
	Project string `json:"project"`
	UID     string `json:"uid"`
	Name    string `json:"name"`
}

// readWorktreesLost returns the unexpired entries of the list and whether
// any line was dropped (expired or unreadable). The caller holds the lock.
func readWorktreesLost(cfg *Config, now time.Time) (keep []worktreeLost, dropped bool) {
	data, err := os.ReadFile(worktreesLostPath(cfg))
	if err != nil {
		return nil, false
	}
	for _, line := range strings.Split(string(data), "\n") {
		if line == "" {
			continue
		}
		var e worktreeLost
		if json.Unmarshal([]byte(line), &e) != nil {
			dropped = true
			continue
		}
		if t, err := time.Parse(time.RFC3339, e.Time); err == nil && now.Sub(t) <= worktreesLostKeep {
			keep = append(keep, e)
		} else {
			dropped = true
		}
	}
	return keep, dropped
}

func writeWorktreesLost(cfg *Config, keep []worktreeLost) error {
	var out []byte
	for _, e := range keep {
		line, _ := json.Marshal(e)
		out = append(append(out, line...), '\n')
	}
	return writeAtomic(worktreesLostPath(cfg), out)
}

// recordWorktreeLost appends one entry (one per project, uid and name: a
// repeated report keeps the first time) and drops the expired ones.
func recordWorktreeLost(cfg *Config, project, uid, name string) error {
	lock, err := lockFile(cfg, "worktrees-lost.lock", unix.LOCK_EX, cfg.lockTimeout(), "lost worktrees")
	if err != nil {
		return err
	}
	defer lock.Close()
	now := time.Now().UTC()
	keep, _ := readWorktreesLost(cfg, now)
	if !slices.ContainsFunc(keep, func(e worktreeLost) bool { return e.Project == project && e.UID == uid && e.Name == name }) {
		keep = append(keep, worktreeLost{Time: now.Format(time.RFC3339), Project: project, UID: uid, Name: name})
	}
	return writeWorktreesLost(cfg, keep)
}

// pruneWorktreesLost is the reclaim rule of the list: each background
// maintenance round (maintenance.go startStoreMaintenance) rewrites it
// atomically without the entries older than worktreesLostKeep, so the list
// is bounded even when no worktree is lost again (an append also prunes).
func pruneWorktreesLost(cfg *Config) error {
	lock, err := lockFile(cfg, "worktrees-lost.lock", unix.LOCK_EX, cfg.lockTimeout(), "lost worktrees")
	if err != nil {
		return err
	}
	defer lock.Close()
	keep, dropped := readWorktreesLost(cfg, time.Now().UTC())
	if !dropped {
		return nil
	}
	return writeWorktreesLost(cfg, keep)
}

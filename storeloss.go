package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strings"
	"sync"
	"syscall"
	"time"
)

// R7: the store (snapshot backend, views, warm trees) may live on tmpfs and
// vanish with a reboot, while the state, the canonical repositories and the
// projects' records survive on disk. The store carries an id written at init
// (Root/.store-id) and recorded in the state (State/store-id); the daemon
// compares them before it listens. On a mismatch it records the loss, resets
// the state that points into the store, reads the quota, gates every request
// to the affected projects (in memory: never a persisted down), re-seeds each
// project's published tip and lets the first maintenance round rebuild the
// worktree layers. The new id is written last, so a daemon killed at any
// step finds the mismatch again at its next start and repeats the recovery.

func storeIDPath(cfg *Config) string    { return filepath.Join(cfg.Root, ".store-id") }
func recordedIDPath(cfg *Config) string { return filepath.Join(cfg.State, "store-id") }
func lossRecordPath(cfg *Config) string { return filepath.Join(cfg.State, "store-lost.json") }

// lastLossPath keeps the time of the last store loss after its record is
// done (worktree ls names it for the worktrees the loss took).
func lastLossPath(cfg *Config) string { return filepath.Join(cfg.State, "store-lost-at") }

// storeLoss is the loss record kept on disk until every affected project is
// re-seeded: Pending projects stay gated, also across a daemon restart.
type storeLoss struct {
	Time     string            `json:"time"`
	Projects []string          `json:"projects"`
	Pending  []string          `json:"pending"`
	Failed   map[string]string `json:"failed,omitempty"`
}

// storeGate refuses every request to a project whose store was lost until
// its re-seed succeeds.
var storeGate = struct {
	sync.Mutex
	reason    map[string]string
	reseeding map[string]bool // its automatic re-seed is queued or running
}{reason: map[string]string{}, reseeding: map[string]bool{}}

func setReseeding(name string, on bool) {
	storeGate.Lock()
	defer storeGate.Unlock()
	if on {
		storeGate.reseeding[name] = true
	} else {
		delete(storeGate.reseeding, name)
	}
}

// reseedingReason is the refusal of a request that would wait for the
// project's up lock while the daemon re-seeds it (down: gpt R7-13).
func reseedingReason(name string) string {
	storeGate.Lock()
	defer storeGate.Unlock()
	if storeGate.reseeding[name] {
		return storeGate.reason[name]
	}
	return ""
}

func gateReason(name string) string {
	storeGate.Lock()
	defer storeGate.Unlock()
	return storeGate.reason[name]
}

func setGate(name, reason string) {
	storeGate.Lock()
	defer storeGate.Unlock()
	if reason == "" {
		delete(storeGate.reason, name)
	} else {
		storeGate.reason[name] = reason
	}
}

// writeStoreID gives the store a new id, in the store and in the state.
func writeStoreID(cfg *Config) error {
	id := newID()
	if err := os.MkdirAll(cfg.Root, 0700); err != nil {
		return err
	}
	if err := writeAtomic(storeIDPath(cfg), []byte(id+"\n")); err != nil {
		return fmt.Errorf("write store id: %w", err)
	}
	if err := writeAtomic(recordedIDPath(cfg), []byte(id+"\n")); err != nil {
		return fmt.Errorf("record store id: %w", err)
	}
	return nil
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
	if os.Getenv("BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT") == step {
		_ = syscall.Kill(os.Getpid(), syscall.SIGKILL)
	}
}

// StoreRecoverySteps are the steps of recoverStore, in order (kill points).
var StoreRecoverySteps = []string{"record", "reset", "quota", "id"}

// recoverStore runs before the daemon listens. It returns the projects to
// re-seed (those of a new loss, or still pending from an earlier one).
func recoverStore(cfg *Config) ([]string, error) {
	recorded, current := readTrim(recordedIDPath(cfg)), readTrim(storeIDPath(cfg))
	if recorded == "" && current == "" {
		// A pipeline from before store ids, or a fresh one: nothing to
		// compare with; the store is taken as it is and given an id.
		if err := writeStoreID(cfg); err != nil {
			return nil, err
		}
		return pendingFromRecord(cfg)
	}
	if recorded != "" && recorded == current {
		return pendingFromRecord(cfg)
	}
	// (1)-(2) The loss record, on disk first.
	// Every mismatch is a new loss: Pending is every project that is up
	// (one re-seeded after an earlier loss is lost again), with a new time.
	loss := storeLoss{Time: time.Now().UTC().Format(time.RFC3339)}
	names, err := upProjects(cfg)
	if err != nil {
		return nil, err
	}
	loss.Projects, loss.Pending = names, slices.Clone(names)
	data, _ := json.MarshalIndent(loss, "", "  ")
	if err := writeAtomic(lossRecordPath(cfg), append(data, '\n')); err != nil {
		return nil, fmt.Errorf("store recovery: write the loss record: %w", err)
	}
	if err := writeAtomic(lastLossPath(cfg), []byte(loss.Time+"\n")); err != nil {
		return nil, fmt.Errorf("store recovery: write %s: %w", lastLossPath(cfg), err)
	}
	logger.Error("store lost: its id does not match the state's (the store's filesystem was cleared, e.g. a reboot of tmpfs); recovering",
		"store", cfg.Root, "recorded_id", recorded, "store_id", current, "projects", loss.Projects, "time", loss.Time)
	storeKillPoint("record")
	// (3) State that points into the store.
	_ = os.Remove(filepath.Join(cfg.State, "head"))
	_ = os.Remove(filepath.Join(cfg.State, "admissions"))
	for _, dir := range []string{cfg.leaseDir(), cfg.mountDir()} {
		entries, _ := os.ReadDir(dir)
		for _, e := range entries {
			// Mount points are empty directories after a reboot; anything
			// else is left and logged, never removed recursively.
			if err := os.Remove(filepath.Join(dir, e.Name())); err != nil {
				logger.Warn("store recovery: state entry left in place", "path", filepath.Join(dir, e.Name()), "error", err)
			}
		}
	}
	storeKillPoint("reset")
	// (4) The quota as the filesystem reports it now (the unit re-applies the
	// configured one before the daemon starts).
	if h, err := measure(context.Background(), cfg, nil); err != nil {
		logger.Error("store recovery: quota check fails closed until it is restored", "error", err)
	} else {
		logger.Info("store recovery: quota read", "checked", h.QuotaChecked, "limit_bytes", h.QuotaLimit, "used_bytes", h.QuotaUsed)
	}
	storeKillPoint("quota")
	// (5) The new id, last.
	if err := writeStoreID(cfg); err != nil {
		return nil, err
	}
	storeKillPoint("id")
	return armGates(&loss), nil
}

// upProjects are the projects that are up with a landing section (those a
// store holds a generation of).
func upProjects(cfg *Config) ([]string, error) {
	names, err := projectNames(cfg)
	if err != nil {
		return nil, fmt.Errorf("store recovery: list projects: %w", err)
	}
	var out []string
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil || p.state.Down || p.file.Landing == nil {
			continue
		}
		out = append(out, name)
	}
	return out, nil
}

// generationCheck runs at every daemon start, once the plugin serves: every
// project that is up (and not already being re-seeded) must have its
// generation in the store; one that has none (a store without an id was
// adopted, a partial loss, a generation removed) counts as lost: recorded,
// gated and re-seeded like a detected loss (gpt R7-6, R7-14).
func generationCheck(ctx context.Context, cfg *Config, skip []string) []string {
	names, err := upProjects(cfg)
	if err != nil {
		logger.Error("store adoption check", "error", err)
		return nil
	}
	sn, closeConn, err := dial(cfg)
	if err != nil {
		logger.Error("store adoption check: dial", "error", err)
		return nil
	}
	records, err := walkRecords(ctx, sn)
	closeConn()
	if err != nil {
		logger.Error("store adoption check: records", "error", err)
		return nil
	}
	var lost []string
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil || slices.Contains(skip, name) {
			continue
		}
		if generation, err := generationOf(ctx, p, records); err == nil && generation == "" {
			lost = append(lost, name)
		}
	}
	if len(lost) == 0 {
		return nil
	}
	lossRecordMu.Lock()
	var loss storeLoss
	if data, err := os.ReadFile(lossRecordPath(cfg)); err != nil || json.Unmarshal(data, &loss) != nil || loss.Time == "" {
		loss = storeLoss{Time: time.Now().UTC().Format(time.RFC3339)}
	}
	for _, name := range lost {
		if !slices.Contains(loss.Projects, name) {
			loss.Projects = append(loss.Projects, name)
		}
		if !slices.Contains(loss.Pending, name) {
			loss.Pending = append(loss.Pending, name)
		}
	}
	data, _ := json.MarshalIndent(loss, "", "  ")
	_ = writeAtomic(lossRecordPath(cfg), append(data, '\n'))
	_ = writeAtomic(lastLossPath(cfg), []byte(loss.Time+"\n"))
	lossRecordMu.Unlock()
	logger.Error("projects that are up have no generation in the store (a store without an id adopted, or a partial loss): treated as a store loss",
		"projects", lost, "time", loss.Time)
	armGates(&storeLoss{Time: loss.Time, Pending: lost})
	return lost
}

func pendingFromRecord(cfg *Config) ([]string, error) {
	data, err := os.ReadFile(lossRecordPath(cfg))
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	var loss storeLoss
	if err := json.Unmarshal(data, &loss); err != nil {
		return nil, fmt.Errorf("store recovery: parse %s: %w", lossRecordPath(cfg), err)
	}
	return armGates(&loss), nil
}

func armGates(loss *storeLoss) []string {
	for _, name := range loss.Pending {
		setReseeding(name, true)
		setGate(name, fmt.Sprintf("project %s: its store was lost at %s (the store's filesystem was cleared, e.g. a reboot); "+
			"the daemon is re-seeding its published tip; retry when it is done", name, loss.Time))
	}
	return slices.Clone(loss.Pending)
}

var lossRecordMu sync.Mutex

// gatedRequest: the requests a lost store would make fail or mislead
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

// clearSeededGates lifts the gate of every gated project that has a
// generation again (an operator's up after a failed automatic re-seed), and
// takes it out of the loss record.
func clearSeededGates(ctx context.Context, cfg *Config) {
	storeGate.Lock()
	names := make([]string, 0, len(storeGate.reason))
	for name := range storeGate.reason {
		names = append(names, name)
	}
	storeGate.Unlock()
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil {
			continue
		}
		sn, closeConn, err := dial(cfg)
		if err != nil {
			continue
		}
		records, err := walkRecords(ctx, sn)
		closeConn()
		if err != nil {
			continue
		}
		if generation, err := generationOf(ctx, p, records); err == nil && generation != "" {
			setGate(name, "")
			lossRecordMu.Lock()
			var loss storeLoss
			if data, rerr := os.ReadFile(lossRecordPath(cfg)); rerr == nil && json.Unmarshal(data, &loss) == nil {
				loss.Pending = slices.DeleteFunc(loss.Pending, func(n string) bool { return n == name })
				delete(loss.Failed, name)
				if len(loss.Pending) == 0 {
					_ = os.Remove(lossRecordPath(cfg))
				} else if data, merr := json.MarshalIndent(loss, "", "  "); merr == nil {
					_ = writeAtomic(lossRecordPath(cfg), append(data, '\n'))
				}
			}
			lossRecordMu.Unlock()
			logger.Info("store recovery: project up again", "project", name)
		}
	}
}

// reseedAfterLoss re-seeds each project as `up` does from its recorded
// project file, then lets the worktree maintenance rebuild its layers. A
// project whose seed fails stays gated with the reason.
func reseedAfterLoss(ctx context.Context, cfg *Config, self string, names []string) {
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil {
			setGate(name, fmt.Sprintf("project %s: its store was lost and its record cannot be read: %v", name, err))
			continue
		}
		r, w, err := os.Pipe()
		if err != nil {
			setGate(name, fmt.Sprintf("project %s: re-seed after the store loss could not start: %v", name, err))
			continue
		}
		cmd := exec.CommandContext(ctx, self, "up", "-config", cfg.path, "-file-fd", "3")
		cmd.ExtraFiles = []*os.File{r}
		cmd.Stdout, cmd.Stderr = os.Stderr, os.Stderr
		err = cmd.Start()
		r.Close()
		if err == nil {
			_, _ = w.Write(p.fileBytes())
			w.Close()
			err = cmd.Wait()
		} else {
			w.Close()
		}
		setReseeding(name, false)
		lossRecordMu.Lock()
		var loss storeLoss
		if data, rerr := os.ReadFile(lossRecordPath(cfg)); rerr == nil {
			_ = json.Unmarshal(data, &loss)
		}
		if err != nil {
			reason := fmt.Sprintf("project %s: its store was lost at %s and the automatic re-seed failed (%v); "+
				"an operator runs `up -f %s.yml` after fixing the cause", name, loss.Time, err, name)
			setGate(name, reason)
			if loss.Failed == nil {
				loss.Failed = map[string]string{}
			}
			loss.Failed[name] = err.Error()
			logger.Error("store recovery: re-seed failed", "project", name, "error", err)
		} else {
			setGate(name, "")
			loss.Pending = slices.DeleteFunc(loss.Pending, func(n string) bool { return n == name })
			delete(loss.Failed, name)
			logger.Info("store recovery: project re-seeded", "project", name)
			go extendWorktreeChain(ctx, cfg, self, name)
		}
		if len(loss.Pending) == 0 {
			_ = os.Remove(lossRecordPath(cfg))
		} else if data, merr := json.MarshalIndent(loss, "", "  "); merr == nil {
			_ = writeAtomic(lossRecordPath(cfg), append(data, '\n'))
		}
		lossRecordMu.Unlock()
	}
}

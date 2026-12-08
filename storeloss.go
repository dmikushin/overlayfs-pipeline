package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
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

// lastLossPath keeps the time of the last store loss (worktree ls names it
// for the worktrees the loss took).
func lastLossPath(cfg *Config) string { return filepath.Join(cfg.State, "store-lost-at") }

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

// recoverStore runs before the daemon listens. What the projects need back
// is decided afterwards by the runtime checks, under each project's policy.
func recoverStore(cfg *Config) error {
	recorded, current := readTrim(recordedIDPath(cfg)), readTrim(storeIDPath(cfg))
	if recorded == "" && current == "" {
		// A pipeline from before store ids, or a fresh one: the store is
		// taken as it is and given an id; the runtime checks find what it
		// lacks.
		return writeStoreID(cfg)
	}
	if recorded != "" && recorded == current {
		return nil
	}
	when := time.Now().UTC().Format(time.RFC3339)
	if err := writeAtomic(lastLossPath(cfg), []byte(when+"\n")); err != nil {
		return fmt.Errorf("store recovery: write %s: %w", lastLossPath(cfg), err)
	}
	logger.Error("store lost: its id does not match the state's (the store's filesystem was cleared, e.g. a reboot of tmpfs); recovering",
		"store", cfg.Root, "recorded_id", recorded, "store_id", current, "time", when)
	storeKillPoint("record")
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
	if _, err := os.Stat(p.file.Landing.Path); errors.Is(err, os.ErrNotExist) {
		parts = append(parts, "its landing path "+p.file.Landing.Path)
	} else if err != nil {
		return "", false, fmt.Errorf("stat landing path %s: %w", p.file.Landing.Path, err)
	}
	for name, dir := range p.file.Landing.Caches {
		if _, err := os.Stat(dir); errors.Is(err, os.ErrNotExist) {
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
		return "", false, err
	}
	generation, err := generationOf(ctx, p, records)
	if err != nil {
		return "", false, err
	}
	if generation == "" {
		parts = append(parts, fmt.Sprintf("the snapshot of its published line (epoch %d)", p.state.Epoch))
	}
	return strings.Join(parts, ", "), generation == "", nil
}

// restoreState is one restartable project's restore, in the daemon.
type restoreState struct {
	since    time.Time // the restore (or its failing series) began
	running  bool
	failed   string // the last restore's own error
	attempts int
	next     time.Time // a failed restore is retried from then on
	// While it runs: cancel ends it (an operator's up takes over), done
	// closes when it has ended and its supervisor is gone.
	cancel    context.CancelFunc
	done      chan struct{}
	cancelled bool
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
	s.cancelled = true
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
	_ = writeAtomic(runtimeStatePath(cfg, name), append(data, '\n'))
	return since
}

// checkRuntimes runs at daemon start and every maintenance period: for each
// project that is up, what its runtime lacks is restored under the restart
// policy, or shown (restart: no). A check that fails is logged and shown as
// `state unknown`, and runs again next period.
func checkRuntimes(ctx context.Context, cfg *Config) {
	dropStaleLeases(ctx, cfg)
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
			restorer.Lock()
			delete(restorer.state, name)
			restorer.Unlock()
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
	s.running, s.cancelled, s.cancel, s.done = true, false, cancel, make(chan struct{})
	done := s.done
	restorer.Unlock()
	showRuntime(cfg, name, "restoring", missing)
	logger.Warn("restoring the project's runtime (restart policy)", "project", name, "missing", missing)
	go func() {
		// Each project's restore on its own: a stuck one gates only its
		// project. The seed runs the adapter's build, which goes through
		// admission like any.
		defer close(done)
		defer cancel()
		err := superviseRestore(rctx, cfg, name)
		restorer.Lock()
		s.running, s.cancel = false, nil
		if errors.Is(err, errUpBusy) || s.cancelled || ctx.Err() != nil {
			delete(restorer.state, name)
			restorer.Unlock()
			return
		}
		if err != nil {
			s.attempts++
			s.failed = err.Error()
			// Bounded backoff: one maintenance period, doubling, at most 32.
			s.next = time.Now().Add(time.Duration(cfg.ReapIntervalSeconds) * time.Second * time.Duration(1<<min(s.attempts-1, 5)))
			next, attempts := s.next, s.attempts
			restorer.Unlock()
			logger.Error("restore failed; retried later", "project", name, "error", err, "attempt", attempts, "next", next)
			showRuntime(cfg, name, "restoring-failed", err.Error())
			return
		}
		delete(restorer.state, name)
		restorer.Unlock()
		logger.Info("project runtime restored", "project", name)
		showRuntime(cfg, name, "up", "restored")
		go extendWorktreeChain(ctx, cfg, restorer.self, name)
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
	cmd.Env = append(os.Environ(), peerUIDEnv+"="+strconv.Itoa(os.Getuid()))
	cmd.Cancel = func() error { return cmd.Process.Signal(syscall.SIGTERM) }
	cmd.WaitDelay = cfg.cleanupTimeout() + 5*time.Second
	var out, errOut strings.Builder
	cmd.Stdout, cmd.Stderr = &out, &errOut
	cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGKILL}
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
			name, cfg.RestoreTimeoutSeconds, tail(strings.TrimSpace(out.String()+"\n"+errOut.String()), 400))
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
	for _, dir := range p.file.Landing.Caches {
		if err := preparePath(dir); err != nil {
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
// refusal, or "".
func runtimeGate(ctx context.Context, cfg *Config, name string) string {
	if reason := gateReason(name); reason != "" {
		return reason
	}
	p, err := loadProject(cfg, name)
	if err != nil || p.state.Down || p.file.Landing == nil {
		return "" // the request itself reports these
	}
	missing, generationMissing, err := p.missingRuntime(ctx)
	switch {
	case err != nil:
		showRuntime(cfg, name, "state unknown", err.Error())
		return fmt.Sprintf("project %s: its runtime cannot be checked (%v); nothing was built", name, err)
	case missing == "":
		return ""
	case !p.restarts():
		since := showRuntime(cfg, name, "down (runtime missing)", missing+"; restart policy is no")
		return fmt.Sprintf("project %s is down: %s missing since %s; the service recorded it", name, missing, since)
	case !generationMissing:
		lock, err := upLock(cfg, name, "restoring")
		if err != nil {
			return err.Error()
		}
		defer lock.Close()
		for _, dir := range append([]string{p.file.Landing.Path}, mapValues(p.file.Landing.Caches)...) {
			if err := preparePath(dir); err != nil {
				return fmt.Sprintf("project %s: recreating %s: %v", name, dir, err)
			}
		}
		logger.Warn("project runtime directories recreated (restart policy)", "project", name, "missing", missing)
		return ""
	default:
		startRestore(ctx, cfg, name, missing)
		return gateReason(name)
	}
}

func mapValues(m map[string]string) []string {
	out := make([]string, 0, len(m))
	for _, v := range m {
		out = append(out, v)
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

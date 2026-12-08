package main

// Self-balancing of the daemon (ENGINE-GOALS.md B1, B2, B3, B4, B8).
//
//	B1  a sampler, every S, measures every filesystem the engine writes
//	    (bytes and inodes, and the service's user quota on the store's), the
//	    memory headroom of the daemon's cgroup (or MemAvailable), PSI memory
//	    and CPU, swap in use, open fds and the cgroup's process count;
//	B2  one ledger under one mutex holds every admitted (live) and queued
//	    job's reservation; it lives in memory only and starts empty with the
//	    daemon (no job outlives the daemon that admitted it);
//	B3  a landing, an exec and a worktree create (`wtchain -op ensure -name`)
//	    state a reservation and are admitted only while
//	    free - SUM(Q x reservation) - E > LOW on the filesystem they write,
//	    and free inodes - E_inodes > LOW_inodes;
//	B4  reclaim, started by the sampler when bytes, inodes or memory are short
//	    (or by a queued admission that does not fit), runs ordered steps and
//	    stops as soon as HIGH holds; afterwards the queue resumes in order, at
//	    most k admissions per P;
//	B8  an admission that does not fit waits in the queue while reclaim can
//	    still free something, up to T; it is refused at once only when an
//	    episode that started after it queued has run every step and it still
//	    does not fit.

import (
	"bufio"
	"cmp"
	"context"
	"encoding/json"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"sync"
	"time"

	"golang.org/x/sys/unix"
)

// Constants of ENGINE-GOALS.md ("Constants").
const (
	spaceSampleInterval = 5 * time.Second   // S
	reclaimPeriod       = 30 * time.Second  // P
	recoveryDeadline    = 2 * reclaimPeriod // T
	reservationFactor   = 2                 // Q
	resumePerPeriod     = 4                 // k
	lowBytesCap         = 16 << 30
	lowInodesCap        = 1_000_000
	psiMemoryShort      = 20.0 // PSI memory some avg10, percent
	reservationHistory  = 5    // measured jobs kept per (kind, project)
)

// thresholds of one resource of one filesystem; E is Critical.
type thresholds struct{ Low, High, Critical uint64 }

func thresholdsFor(size, ceiling uint64) thresholds {
	low := min(size/10, ceiling)
	return thresholds{Low: low, High: 2 * low, Critical: low / 2}
}

// fsView is one sample of one filesystem the engine writes.
type fsView struct {
	Dev        uint64
	Paths      []string // engine paths on it
	Size, Free uint64   // bytes; Free is f_bavail, or the quota left when smaller
	Inodes     uint64
	FreeInodes uint64
	Quota      bool
	QuotaLimit uint64
	QuotaUsed  uint64
	Err        string // a configured check that could not be read: fails closed
}

func (v fsView) bytes() thresholds {
	size := v.Size
	if v.Quota && v.QuotaLimit != 0 && v.QuotaLimit < size {
		size = v.QuotaLimit
	}
	return thresholdsFor(size, lowBytesCap)
}

func (v fsView) inodes() thresholds { return thresholdsFor(v.Inodes, lowInodesCap) }

type spaceSample struct {
	At          time.Time
	FS          []fsView
	MemHeadroom uint64
	MemSource   string
	PSIMem      float64
	PSICPU      float64
	SwapUsed    uint64
	FDs, Procs  int
	// FUSE mounts in the mount table and the host's mount_max
	// (/etc/fuse.conf, 1000 when unset): a worktree create mounts one more.
	FuseMounts, FuseMountMax int
}

func (s spaceSample) fs(dev uint64) *fsView {
	for i := range s.FS {
		if s.FS[i].Dev == dev {
			return &s.FS[i]
		}
	}
	return nil
}

// memoryShort: the headroom is below LOW of the store's filesystem, or PSI
// memory some avg10 is above 20 %.
func (s spaceSample) memoryShort() bool {
	if s.PSIMem > psiMemoryShort {
		return true
	}
	return len(s.FS) != 0 && s.MemSource != "" && s.MemHeadroom < s.FS[0].bytes().Low
}

type spaceJob struct {
	id        uint64
	kind      string // land, exec, worktree
	project   string
	reserve   uint64
	basis     string // "measured" or "warm tree"
	dev       uint64 // the filesystem it writes
	admitted  bool
	startUsed uint64
	peakUsed  uint64
}

// reclaimStep is one step of B4, in order.
type reclaimStep struct {
	name string
	run  func(ctx context.Context, protect map[string]bool) error
}

type spaceLedger struct {
	mu      sync.Mutex
	cond    *sync.Cond
	sample  spaceSample
	measure func() spaceSample
	warm    func(kind, project string) uint64
	devOf   func(kind string) uint64
	steps   []reclaimStep
	// consumers names the largest consumers of a filesystem, for refusals.
	consumers func(v fsView, inodes bool) string

	// trash: project -> "<uid>/<name>" -> bytes in that worktree's trash, as
	// its owner's client last reported (wtchain -op event -event trash-bytes).
	trash map[string]map[string]uint64
	// statePath: where every sample and the ledger are written for status.
	statePath string

	live    map[uint64]*spaceJob
	queue   []*spaceJob
	history map[string][]uint64
	nextID  uint64

	trigger       chan struct{}
	running       bool
	episodes      uint64 // episodes ended
	exhaustedSeq  uint64 // the last episode that ran every step and stayed short
	exhaustedAt   time.Time
	episodeStarts uint64 // episodes started
	throttled     bool
	admittedAt    []time.Time
}

var theLedger *spaceLedger

func newSpaceLedger() *spaceLedger {
	l := &spaceLedger{live: map[uint64]*spaceJob{}, history: map[string][]uint64{}, trash: map[string]map[string]uint64{}, trigger: make(chan struct{}, 1)}
	l.cond = sync.NewCond(&l.mu)
	return l
}

// admissionKind maps a client request to the job kind B3 admits, "" for
// requests that are not admitted against space.
func admissionKind(argv []string) string {
	switch argv[0] {
	case "land", "exec":
		return argv[0]
	case "wtchain":
		if flags := flagPairs(argv[1:]); flags["op"] == "ensure" && flags["name"] != "" {
			return "worktree"
		}
	}
	return ""
}

// flagPairs reads "-flag value" pairs of a checked request up to "--".
func flagPairs(args []string) map[string]string {
	out := map[string]string{}
	for i := 0; i+1 < len(args) && args[i] != "--"; i += 2 {
		out[strings.TrimLeft(args[i], "-")] = args[i+1]
	}
	return out
}

func (l *spaceLedger) reservation(kind, project string) (uint64, string) {
	l.mu.Lock()
	past := slices.Clone(l.history[kind+"/"+project])
	l.mu.Unlock()
	if len(past) != 0 {
		return slices.Max(past), "measured"
	}
	return l.warm(kind, project), "warm tree"
}

// sums returns Q x the reservations booked on dev: every live job and every
// queued job up to and including upTo (all queued jobs when upTo is nil).
func (l *spaceLedger) sums(dev uint64, upTo *spaceJob) (uint64, int) {
	var total uint64
	n := 0
	for _, j := range l.live {
		if j.dev == dev {
			total += reservationFactor * j.reserve
			n++
		}
	}
	for _, j := range l.queue {
		if j.dev == dev {
			total += reservationFactor * j.reserve
			n++
		}
		if j == upTo {
			break
		}
	}
	return total, n
}

// fits decides B3 for j against s; why names the failing check with its
// measured numbers, and the filesystem whose consumers should be named.
func (l *spaceLedger) fits(s spaceSample, j *spaceJob) (ok bool, why string, short *fsView) {
	if j.kind == "worktree" && s.FuseMountMax > 0 {
		creating := 0
		for _, o := range l.live {
			if o.kind == "worktree" {
				creating++
			}
		}
		for _, o := range l.queue {
			if o.kind == "worktree" {
				creating++
			}
			if o == j {
				break
			}
		}
		if s.FuseMounts+creating > s.FuseMountMax {
			return false, fmt.Sprintf("FUSE mount limit: %d FUSE mounts are mounted and %d worktree creates are admitted or queued (this one included), mount_max=%d in %s; remove unused worktrees (worktree reap) or raise mount_max",
				s.FuseMounts, creating, s.FuseMountMax, fuseConfPath()), nil
		}
	}
	for i := range s.FS {
		v := &s.FS[i]
		if v.Err != "" {
			return false, fmt.Sprintf("filesystem of %s cannot be measured: %s", v.Paths[0], v.Err), nil
		}
		ti := v.inodes()
		if v.FreeInodes < ti.Critical+ti.Low+1 {
			return false, fmt.Sprintf("inode exhaustion on the filesystem of %s: %d of %d inodes free, E=%d, LOW=%d: free inodes - E <= LOW",
				strings.Join(v.Paths, ","), v.FreeInodes, v.Inodes, ti.Critical, ti.Low), v
		}
		tb := v.bytes()
		booked, n := l.sums(v.Dev, j)
		if v.Free < booked+tb.Critical+tb.Low+1 {
			what := "filesystem"
			if v.Quota && v.QuotaLimit != 0 {
				what = fmt.Sprintf("filesystem (user quota %d bytes, %d used)", v.QuotaLimit, v.QuotaUsed)
			}
			return false, fmt.Sprintf("%s of %s: free %d of %d bytes, reservations %d x %d bytes over %d jobs = %d, E=%d, LOW=%d: free - %d x reservations - E = %d <= LOW",
				what, strings.Join(v.Paths, ","), v.Free, v.Size, reservationFactor, booked/reservationFactor, n, booked, tb.Critical, tb.Low,
				reservationFactor, int64(v.Free)-int64(booked)-int64(tb.Critical)), v
		}
	}
	return true, "", nil
}

// healthy: HIGH holds everywhere and memory is not short (B4's target).
func (l *spaceLedger) healthy(s spaceSample) bool {
	for _, v := range s.FS {
		if v.Err != "" {
			continue // not reclaimable by freeing space
		}
		ti, tb := v.inodes(), v.bytes()
		booked, _ := l.sums(v.Dev, nil)
		if v.FreeInodes < ti.Critical+ti.High || v.Free < booked+tb.Critical+tb.High {
			return false
		}
	}
	return !s.memoryShort()
}

// short: LOW broken on bytes or inodes, memory short, or a queued job waits.
func (l *spaceLedger) short(s spaceSample) bool {
	for _, v := range s.FS {
		if v.Err == "" && (v.Free < v.bytes().Low || v.FreeInodes < v.inodes().Low) {
			return true
		}
	}
	return s.memoryShort() || len(l.queue) != 0
}

func (l *spaceLedger) kick() {
	select {
	case l.trigger <- struct{}{}:
	default:
	}
}

func (l *spaceLedger) rateOK(now time.Time) bool {
	if !l.throttled {
		return true
	}
	recent := 0
	for _, at := range l.admittedAt {
		if now.Sub(at) < reclaimPeriod {
			recent++
		}
	}
	return recent < resumePerPeriod
}

// admit queues a job and returns once it is admitted, or a refusal (exit 75)
// with the measured numbers and the filesystem's largest consumers.
func (l *spaceLedger) admit(ctx context.Context, kind, project string) (*spaceJob, error) {
	reserve, basis := l.reservation(kind, project)
	l.mu.Lock()
	l.nextID++
	j := &spaceJob{id: l.nextID, kind: kind, project: project, reserve: reserve, basis: basis, dev: l.devOf(kind)}
	l.queue = append(l.queue, j)
	queuedAfter := l.episodeStarts
	deadline := time.Now().Add(recoveryDeadline)
	for {
		s := l.measure()
		l.sample = s
		now := time.Now()
		ok, why, short := l.fits(s, j)
		if ok && l.queue[0] == j && l.rateOK(now) {
			l.dequeue(j)
			j.admitted = true
			if v := s.fs(j.dev); v != nil {
				j.startUsed = v.Size - v.Free
				j.peakUsed = j.startUsed
			}
			l.live[j.id] = j
			if l.throttled {
				l.admittedAt = append(l.admittedAt, now)
			}
			if len(l.queue) == 0 {
				l.throttled, l.admittedAt = false, nil
			}
			l.cond.Broadcast()
			l.mu.Unlock()
			return j, nil
		}
		// Refused at once when reclaim has nothing left (an episode started
		// after this job queued ran every step), else at T, or with the client.
		final := strings.HasPrefix(why, "FUSE mount limit")
		if !ok && (final || l.exhaustedSeq > queuedAfter || now.After(deadline) || ctx.Err() != nil) {
			l.dequeue(j)
			l.cond.Broadcast()
			l.mu.Unlock()
			consumers := ""
			if short != nil && l.consumers != nil {
				consumers = "; largest consumers: " + l.consumers(*short, strings.HasPrefix(why, "inode exhaustion"))
			}
			what := "space"
			if final {
				what = "FUSE mounts"
			}
			return nil, refusal{fmt.Errorf("admission refused (%s): %s of project %s reserves %d bytes (%s); %s%s",
				what, kind, project, reserve, basis, why, consumers)}
		}
		if !ok {
			l.kick()
		}
		wake := time.AfterFunc(250*time.Millisecond, func() { l.mu.Lock(); l.cond.Broadcast(); l.mu.Unlock() })
		l.cond.Wait()
		wake.Stop()
	}
}

func (l *spaceLedger) dequeue(j *spaceJob) {
	l.queue = slices.DeleteFunc(l.queue, func(o *spaceJob) bool { return o == j })
}

// release ends a live job: its measured write volume (peak growth of the used
// bytes of its filesystem while it ran) becomes the next reservation basis.
func (l *spaceLedger) release(j *spaceJob) {
	if j == nil {
		return
	}
	s := l.measure()
	l.mu.Lock()
	defer l.mu.Unlock()
	if v := s.fs(j.dev); v != nil {
		j.peakUsed = max(j.peakUsed, v.Size-v.Free)
	}
	key := j.kind + "/" + j.project
	h := append(l.history[key], j.peakUsed-min(j.startUsed, j.peakUsed))
	if len(h) > reservationHistory {
		h = h[len(h)-reservationHistory:]
	}
	l.history[key] = h
	delete(l.live, j.id)
	l.sample = s
	l.cond.Broadcast()
}

func (l *spaceLedger) noteTrash(project, key string, n uint64) {
	l.mu.Lock()
	if l.trash[project] == nil {
		l.trash[project] = map[string]uint64{}
	}
	l.trash[project][key] = n
	l.mu.Unlock()
	l.publish()
}

func (l *spaceLedger) trashOf(project string) map[string]uint64 {
	l.mu.Lock()
	defer l.mu.Unlock()
	out := map[string]uint64{}
	for k, v := range l.trash[project] {
		out[k] = v
	}
	return out
}

// view is what status shows of the ledger: the last sample, every live and
// queued reservation, the thresholds and the reported trash.
func (l *spaceLedger) view() map[string]any {
	l.mu.Lock()
	defer l.mu.Unlock()
	type jobView struct {
		Kind, Project, Basis string
		Reserve              uint64
		Admitted             bool
	}
	var jobs []jobView
	for _, j := range l.live {
		jobs = append(jobs, jobView{j.kind, j.project, j.basis, j.reserve, true})
	}
	for _, j := range l.queue {
		jobs = append(jobs, jobView{j.kind, j.project, j.basis, j.reserve, false})
	}
	var fss []map[string]any
	for _, v := range l.sample.FS {
		tb, ti := v.bytes(), v.inodes()
		booked, _ := l.sums(v.Dev, nil)
		fss = append(fss, map[string]any{"paths": v.Paths, "size": v.Size, "free": v.Free, "inodes": v.Inodes, "free_inodes": v.FreeInodes,
			"low": tb.Low, "high": tb.High, "e": tb.Critical, "low_inodes": ti.Low, "high_inodes": ti.High, "e_inodes": ti.Critical,
			"reserved_q": booked, "quota": v.Quota, "quota_limit": v.QuotaLimit, "quota_used": v.QuotaUsed, "error": v.Err})
	}
	return map[string]any{"at": l.sample.At.UTC().Format(time.RFC3339), "filesystems": fss, "jobs": jobs,
		"mem_headroom": l.sample.MemHeadroom, "mem_source": l.sample.MemSource, "psi_memory_some_avg10": l.sample.PSIMem,
		"psi_cpu_some_avg10": l.sample.PSICPU, "swap_used": l.sample.SwapUsed, "fds": l.sample.FDs, "procs": l.sample.Procs,
		"fuse_mounts": l.sample.FuseMounts, "fuse_mount_max": l.sample.FuseMountMax, "memory_short": l.sample.memoryShort(),
		"reclaim_running": l.running, "reclaim_episodes": l.episodes, "worktree_trash_bytes": l.trash}
}

// publish writes the view for status (a report, never read back by the
// ledger: B2 rebuilds from live jobs only).
func (l *spaceLedger) publish() {
	if l.statePath == "" {
		return
	}
	data, err := json.Marshal(l.view())
	if err == nil {
		err = writeAtomic(l.statePath, append(data, '\n'))
	}
	if err != nil {
		logger.Warn("space ledger: write status view", "path", l.statePath, "error", err)
	}
}

// observe records a sample: peaks of live jobs, and whether reclaim is due.
func (l *spaceLedger) observe(s spaceSample) bool {
	l.mu.Lock()
	defer l.mu.Unlock()
	l.sample = s
	for _, j := range l.live {
		if v := s.fs(j.dev); v != nil {
			j.peakUsed = max(j.peakUsed, v.Size-v.Free)
		}
	}
	l.cond.Broadcast()
	return l.short(s)
}

// episode runs the reclaim steps in order until HIGH holds.
func (l *spaceLedger) episode(ctx context.Context) {
	l.mu.Lock()
	if l.running {
		l.mu.Unlock()
		return
	}
	l.running = true
	l.episodeStarts++
	l.mu.Unlock()
	reached, ran := false, 0
	for _, step := range l.steps {
		s := l.measure()
		l.mu.Lock()
		l.sample = s
		reached = l.healthy(s)
		protect := map[string]bool{}
		for _, j := range l.live {
			protect[j.project] = true
		}
		for _, j := range l.queue {
			protect[j.project] = true
		}
		l.mu.Unlock()
		if reached || ctx.Err() != nil {
			break
		}
		before := uint64(0)
		if len(s.FS) != 0 {
			before = s.FS[0].Free
		}
		err := step.run(ctx, protect)
		after := l.measure()
		ran++
		logger.Info("reclaim step", "step", step.name, "free_before", before, "free_after", firstFree(after), "error", errString(err))
	}
	s := l.measure()
	l.mu.Lock()
	l.sample = s
	reached = reached || l.healthy(s)
	l.running = false
	l.episodes++
	if !reached {
		l.exhaustedSeq = l.episodeStarts
		l.exhaustedAt = time.Now()
	} else if len(l.queue) != 0 {
		l.throttled, l.admittedAt = true, nil
	}
	l.cond.Broadcast()
	l.mu.Unlock()
	logger.Info("reclaim finished", "reached_high", reached, "steps_run", ran, "free", firstFree(s),
		"mem_headroom", s.MemHeadroom, "psi_mem_avg10", s.PSIMem)
}

func firstFree(s spaceSample) uint64 {
	if len(s.FS) == 0 {
		return 0
	}
	return s.FS[0].Free
}

func errString(err error) string {
	if err == nil {
		return ""
	}
	return err.Error()
}

// loop is the sampler (B1) and the reclaim trigger (B4): every S, and at once
// when an admission does not fit.
func (l *spaceLedger) loop(ctx context.Context) {
	ticker := time.NewTicker(spaceSampleInterval)
	defer ticker.Stop()
	for {
		kicked := false
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
		case <-l.trigger:
			kicked = true
		}
		s := l.measure()
		short := l.observe(s)
		l.publish()
		if !short {
			continue
		}
		l.mu.Lock()
		// After an episode that could not reach HIGH, the sampler alone
		// retries once per P; an admission that waits retries at once.
		idle := !kicked && !l.exhaustedAt.IsZero() && time.Since(l.exhaustedAt) < reclaimPeriod && len(l.queue) == 0
		l.mu.Unlock()
		if !idle {
			go l.episode(ctx)
		}
	}
}

// ---------------------------------------------------------------- sampling

// enginePaths lists every directory the engine writes, the store's first.
func enginePaths(cfg *Config) []string {
	paths := []string{cfg.Root, cfg.State}
	if cfg.WorktreeLayers != "" {
		paths = append(paths, cfg.WorktreeLayers)
	}
	if cfg.Projects != "" {
		paths = append(paths, cfg.Projects)
	}
	names, _ := projectNames(cfg)
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil || p.file.Landing == nil {
			continue
		}
		paths = append(paths, p.file.Landing.Path)
		for _, dir := range p.file.Landing.Caches {
			paths = append(paths, dir)
		}
	}
	return paths
}

func deviceOf(path string) (uint64, bool) {
	var st unix.Stat_t
	if unix.Stat(path, &st) != nil {
		return 0, false
	}
	return st.Dev, true
}

func sampleSpace(ctx context.Context, cfg *Config) spaceSample {
	s := spaceSample{At: time.Now()}
	for _, path := range enginePaths(cfg) {
		dev, ok := deviceOf(path)
		if !ok {
			continue
		}
		if v := s.fs(dev); v != nil {
			v.Paths = append(v.Paths, path)
			continue
		}
		v := fsView{Dev: dev, Paths: []string{path}}
		var st unix.Statfs_t
		if err := unix.Statfs(path, &st); err != nil {
			v.Err = fmt.Sprintf("statfs %s: %v", path, err)
		} else {
			v.Size, v.Free = st.Blocks*uint64(st.Bsize), st.Bavail*uint64(st.Bsize)
			v.Inodes, v.FreeInodes = st.Files, st.Ffree
		}
		if path == cfg.Root {
			// The service's user quota on the store (measure: B9 fails closed).
			h, err := measure(ctx, cfg, nil)
			if err != nil {
				v.Err = err.Error()
			} else if h.QuotaChecked {
				v.Quota, v.QuotaLimit, v.QuotaUsed = true, h.QuotaLimit, h.QuotaUsed
				v.Free = h.available()
			}
		}
		s.FS = append(s.FS, v)
	}
	s.MemHeadroom, s.MemSource = memoryHeadroom()
	cg := selfCgroup()
	s.PSIMem = psiSomeAvg10(cg, "memory")
	s.PSICPU = psiSomeAvg10(cg, "cpu")
	s.SwapUsed = meminfo("SwapTotal") - min(meminfo("SwapTotal"), meminfo("SwapFree"))
	if fds, err := os.ReadDir("/proc/self/fd"); err == nil {
		s.FDs = len(fds)
	}
	if cg != "" {
		if data, err := os.ReadFile(filepath.Join(cg, "cgroup.procs")); err == nil {
			s.Procs = len(strings.Fields(string(data)))
		}
	}
	s.FuseMounts, s.FuseMountMax = fuseMounts()
	return s
}

func fuseConfPath() string {
	if path := os.Getenv("BUILD_SNAPSHOTTER_TEST_FUSE_CONF"); path != "" {
		return path // test hook: a host mount_max the test chooses
	}
	return "/etc/fuse.conf"
}

// fuseMounts counts the FUSE mounts of the mount table and reads mount_max,
// as fusermount does (default 1000).
func fuseMounts() (count, limit int) {
	limit = 1000
	if data, err := os.ReadFile(fuseConfPath()); err == nil {
		for _, line := range strings.Split(string(data), "\n") {
			line = strings.TrimSpace(strings.SplitN(line, "#", 2)[0])
			if key, value, ok := strings.Cut(line, "="); ok && strings.TrimSpace(key) == "mount_max" {
				if n, err := strconv.Atoi(strings.TrimSpace(value)); err == nil {
					limit = n
				}
			}
		}
	}
	data, err := os.ReadFile("/proc/self/mountinfo")
	if err != nil {
		return 0, limit
	}
	for _, line := range strings.Split(string(data), "\n") {
		if _, rest, ok := strings.Cut(line, " - "); ok && strings.HasPrefix(rest, "fuse") {
			count++
		}
	}
	return count, limit
}

// selfCgroup is the daemon's cgroup v2 directory, "" when unknown.
func selfCgroup() string {
	data, err := os.ReadFile("/proc/self/cgroup")
	if err != nil {
		return ""
	}
	for _, line := range strings.Split(string(data), "\n") {
		if rest, ok := strings.CutPrefix(line, "0::"); ok {
			return filepath.Join("/sys/fs/cgroup", rest)
		}
	}
	return ""
}

// memoryHeadroom: the cgroup's memory.max - memory.current when it has a
// limit, else MemAvailable.
func memoryHeadroom() (uint64, string) {
	if cg := selfCgroup(); cg != "" {
		maxText, err1 := os.ReadFile(filepath.Join(cg, "memory.max"))
		curText, err2 := os.ReadFile(filepath.Join(cg, "memory.current"))
		if err1 == nil && err2 == nil && strings.TrimSpace(string(maxText)) != "max" {
			limit, e1 := strconv.ParseUint(strings.TrimSpace(string(maxText)), 10, 64)
			cur, e2 := strconv.ParseUint(strings.TrimSpace(string(curText)), 10, 64)
			if e1 == nil && e2 == nil {
				return limit - min(limit, cur), "cgroup"
			}
		}
	}
	if avail := meminfo("MemAvailable"); avail != 0 {
		return avail, "MemAvailable"
	}
	return 0, ""
}

func meminfo(key string) uint64 {
	f, err := os.Open("/proc/meminfo")
	if err != nil {
		return 0
	}
	defer f.Close()
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		fields := strings.Fields(sc.Text())
		if len(fields) >= 2 && fields[0] == key+":" {
			kb, _ := strconv.ParseUint(fields[1], 10, 64)
			return kb << 10
		}
	}
	return 0
}

// psiSomeAvg10 reads "some avg10=" of the cgroup's pressure file, or the
// host's when the cgroup has none.
func psiSomeAvg10(cg, resource string) float64 {
	data, err := os.ReadFile(filepath.Join(cg, resource+".pressure"))
	if cg == "" || err != nil {
		data, err = os.ReadFile("/proc/pressure/" + resource)
		if err != nil {
			return 0
		}
	}
	for _, line := range strings.Split(string(data), "\n") {
		if rest, ok := strings.CutPrefix(line, "some avg10="); ok {
			value, _ := strconv.ParseFloat(strings.Fields(rest)[0], 64)
			return value
		}
	}
	return 0
}

// ---------------------------------------------------------------- consumers

// mountRoot climbs from path while the device stays the same.
func mountRoot(path string) string {
	dev, ok := deviceOf(path)
	if !ok {
		return path
	}
	for path != "/" {
		parent := filepath.Dir(path)
		if d, ok := deviceOf(parent); !ok || d != dev {
			break
		}
		path = parent
	}
	return path
}

// treeBytes sums the allocated bytes below root on its filesystem, each inode
// once; unreadable directories count with what is visible.
func treeBytes(root string, dev uint64, seen map[uint64]bool) uint64 {
	total, _ := treeUsage(root, dev, seen)
	return total
}

// treeUsage returns the bytes and inodes below root on its filesystem.
func treeUsage(root string, dev uint64, seen map[uint64]bool) (total, inodes uint64) {
	_ = filepath.WalkDir(root, func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return nil
		}
		var st unix.Stat_t
		if unix.Lstat(path, &st) != nil {
			return nil
		}
		if st.Dev != dev {
			if d.IsDir() {
				return filepath.SkipDir
			}
			return nil
		}
		if !seen[st.Ino] {
			seen[st.Ino] = true
			total += uint64(st.Blocks) * 512
			inodes++
		}
		return nil
	})
	return total, inodes
}

// largestConsumers names the five largest entries below the filesystem's
// mount root, by bytes or by inodes, cached for P.
var consumerCache = struct {
	sync.Mutex
	at   map[[2]uint64]time.Time
	text map[[2]uint64]string
}{at: map[[2]uint64]time.Time{}, text: map[[2]uint64]string{}}

func largestConsumers(v fsView, byInodes bool) string {
	c := &consumerCache
	c.Lock()
	defer c.Unlock()
	key := [2]uint64{v.Dev, 0}
	if byInodes {
		key[1] = 1
	}
	if at, ok := c.at[key]; ok && time.Since(at) < reclaimPeriod {
		return c.text[key]
	}
	root := mountRoot(v.Paths[0])
	entries, err := os.ReadDir(root)
	if err != nil {
		return fmt.Sprintf("unknown (%v)", err)
	}
	type usage struct {
		path          string
		bytes, inodes uint64
	}
	var all []usage
	seen := map[uint64]bool{}
	for _, e := range entries {
		path := filepath.Join(root, e.Name())
		b, n := treeUsage(path, v.Dev, seen)
		all = append(all, usage{path, b, n})
	}
	slices.SortFunc(all, func(a, b usage) int {
		if byInodes {
			return cmp.Compare(b.inodes, a.inodes)
		}
		return cmp.Compare(b.bytes, a.bytes)
	})
	var parts []string
	for _, u := range all[:min(5, len(all))] {
		if byInodes {
			parts = append(parts, fmt.Sprintf("%s %d inodes", u.path, u.inodes))
		} else {
			parts = append(parts, fmt.Sprintf("%s %d bytes", u.path, u.bytes))
		}
	}
	c.at[key], c.text[key] = time.Now(), strings.Join(parts, ", ")
	return c.text[key]
}

// ---------------------------------------------------------------- reclaim steps

// worktreeProjects lists the projects in worktree mode.
func worktreeProjects(cfg *Config) []string {
	names, _ := projectNames(cfg)
	var out []string
	for _, name := range names {
		if p, err := loadProject(cfg, name); err == nil && p.file.Worktree != nil {
			out = append(out, name)
		}
	}
	return out
}

func runWtchainSteps(ctx context.Context, cfg *Config, self string, ops ...[]string) error {
	var failed []string
	for _, name := range worktreeProjects(cfg) {
		for _, op := range ops {
			if out, err, _ := runMaintenanceStep(ctx, cfg, self, name, op); err != nil {
				failed = append(failed, fmt.Sprintf("%s %s: %v %s", name, op[0], err, strings.TrimSpace(string(out))))
			}
		}
	}
	if failed != nil {
		return fmt.Errorf("%s", strings.Join(failed, "; "))
	}
	return nil
}

// trimCache removes the least recently used files of dir (by the later of
// atime and mtime) until it holds at most soft bytes.
func trimCache(dir string, soft uint64) (removed int, err error) {
	type file struct {
		path  string
		used  int64
		bytes uint64
	}
	var files []file
	var total uint64
	err = filepath.WalkDir(dir, func(path string, d fs.DirEntry, err error) error {
		if err != nil || d.IsDir() {
			return nil
		}
		var st unix.Stat_t
		if unix.Lstat(path, &st) != nil {
			return nil
		}
		used := max(st.Atim.Sec, st.Mtim.Sec)
		size := uint64(st.Blocks) * 512
		files = append(files, file{path, used, size})
		total += size
		return nil
	})
	slices.SortFunc(files, func(a, b file) int { return cmp.Compare(a.used, b.used) })
	for _, f := range files {
		if total <= soft {
			break
		}
		if os.Remove(f.path) == nil {
			total -= f.bytes
			removed++
		}
	}
	return removed, err
}

func spaceSteps(cfg *Config, self string) []reclaimStep {
	return []reclaimStep{
		{"garbage", func(ctx context.Context, _ map[string]bool) error {
			// The snapshot store's sweep keeps every root and held lease
			// (builds, pins, project generations); worktree gc keeps every
			// registered chain.
			var errs []string
			if sn, closeConn, err := dial(cfg); err != nil {
				errs = append(errs, err.Error())
			} else {
				if _, err := sweep(ctx, cfg, sn, nil, true, false, nil); err != nil {
					errs = append(errs, "sweep: "+err.Error())
				}
				closeConn()
			}
			sweepExecDirs(cfg)
			if err := runWtchainSteps(ctx, cfg, self, []string{"recover"}, []string{"gc", "-apply"}); err != nil {
				errs = append(errs, err.Error())
			}
			if errs != nil {
				return fmt.Errorf("%s", strings.Join(errs, "; "))
			}
			return nil
		}},
		{"caches", func(ctx context.Context, protect map[string]bool) error {
			names, _ := projectNames(cfg)
			for _, name := range names {
				p, err := loadProject(cfg, name)
				if err != nil || p.file.Landing == nil || p.file.Landing.CacheSoftSize == "" {
					continue
				}
				if protect[name] {
					// Its admitted or queued jobs may use the caches now.
					logger.Info("reclaim: caches kept, the project has admitted jobs", "project", name)
					continue
				}
				soft, _ := parseSize(p.file.Landing.CacheSoftSize)
				for cache, dir := range p.file.Landing.Caches {
					n, err := trimCache(dir, soft)
					logger.Info("reclaim: cache trimmed to its soft size", "project", name, "cache", cache, "soft_bytes", soft, "files_removed", n, "error", errString(err))
				}
			}
			return nil
		}},
		{"dedup", func(ctx context.Context, _ map[string]bool) error {
			return runWtchainSteps(ctx, cfg, self, []string{"dedup", "-apply"}, []string{"compact"}, []string{"gc", "-apply"})
		}},
		{"worktrees", func(ctx context.Context, _ map[string]bool) error {
			// R3: an agent's files go only with its owner's discard, or when
			// the worktree is proven clean and saved; that proof reads the
			// upper and the git registration, which live in the owner's uid
			// (0700) where the service cannot look. The service therefore
			// deletes no worktree; it names them for their owners.
			for _, name := range worktreeProjects(cfg) {
				reg := map[string]json.RawMessage{}
				data, err := os.ReadFile(filepath.Join(cfg.WorktreeLayers, name, "registry.json"))
				if err == nil {
					_ = json.Unmarshal(data, &reg)
				}
				keys := slices.Sorted(func(yield func(string) bool) {
					for k := range reg {
						if !yield(k) {
							return
						}
					}
				})
				// A worktree whose owner reported trash holds work (R3, R6).
				var withTrash []string
				for key, n := range theLedgerTrash(name) {
					if n > 0 {
						withTrash = append(withTrash, fmt.Sprintf("%s:%d", key, n))
					}
				}
				slices.Sort(withTrash)
				logger.Warn("reclaim: worktrees kept (R3: only their owners can prove them saved)", "project", name,
					"worktrees", strings.Join(keys, ","), "count", len(keys), "with_trash_bytes", strings.Join(withTrash, ","))
			}
			return nil
		}},
	}
}

func theLedgerTrash(project string) map[string]uint64 {
	if theLedger == nil {
		return nil
	}
	return theLedger.trashOf(project)
}

// spaceViewPath is where the daemon's ledger view is written for status.
func spaceViewPath(cfg *Config) string { return filepath.Join(cfg.State, "space.json") }

// startSpaceLoop builds the daemon's ledger and starts its sampler.
func startSpaceLoop(ctx context.Context, cfg *Config, self string) *spaceLedger {
	l := newSpaceLedger()
	l.measure = func() spaceSample { return sampleSpace(ctx, cfg) }
	l.devOf = func(kind string) uint64 {
		path := cfg.Root
		if kind == "worktree" && cfg.WorktreeLayers != "" {
			path = cfg.WorktreeLayers
		}
		dev, _ := deviceOf(path)
		return dev
	}
	l.warm = func(kind, project string) uint64 { return warmSize(ctx, cfg, kind, project) }
	l.steps = spaceSteps(cfg, self)
	l.consumers = largestConsumers
	l.statePath = spaceViewPath(cfg)
	l.sample = l.measure()
	l.publish()
	go l.loop(ctx)
	return l
}

// warmSize is the first-time reservation: the project's generation snapshot
// for a landing or exec, its worktree layers for a worktree.
func warmSize(ctx context.Context, cfg *Config, kind, project string) uint64 {
	if kind == "worktree" {
		dir := filepath.Join(cfg.WorktreeLayers, project)
		dev, _ := deviceOf(dir)
		return treeBytes(dir, dev, map[uint64]bool{})
	}
	p, err := loadProject(cfg, project)
	if err != nil {
		return 0
	}
	sn, closeConn, err := dial(cfg)
	if err != nil {
		return 0
	}
	defer closeConn()
	records, err := walkRecords(ctx, sn)
	if err != nil {
		return 0
	}
	generation, err := generationOf(ctx, p, records)
	if err != nil || generation == "" {
		return 0
	}
	for _, name := range []string{generation, "flat-" + generation} {
		if _, ok := records[name]; ok {
			if usage, err := sn.Usage(ctx, name); err == nil {
				return uint64(max(usage.Size, 0))
			}
		}
	}
	return 0
}

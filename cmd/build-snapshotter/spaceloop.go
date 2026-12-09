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
	"errors"
	"fmt"
	"io/fs"
	"maps"
	"math"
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
	// MemSize is MemTotal: memory thresholds derive from it. The store is
	// tmpfs, the host's RAM, so admission reads the host (MemAvailable),
	// never a cgroup limit.
	MemSize uint64
	// DaemonMemMax and DaemonMemCurrent: memory.max and memory.current of
	// the daemon's own leaf cgroup (status; 0 max: none).
	DaemonMemMax, DaemonMemCurrent uint64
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

// memory: thresholds of memory, from MemTotal, not from the store's
// filesystem (whose size, on a quota or a small store, says nothing about
// the RAM jobs write to).
func (s spaceSample) memory() thresholds { return thresholdsFor(s.MemSize, lowBytesCap) }

// memoryShort: the headroom is below memory's LOW, or PSI memory some avg10
// is above 20 %.
func (s spaceSample) memoryShort() bool {
	if s.PSIMem > psiMemoryShort {
		return true
	}
	return s.MemSource != "" && s.MemHeadroom < s.memory().Low
}

type spaceJob struct {
	id      uint64
	kind    string // land, exec, worktree, folder
	project string
	key     string // worktree: "<uid>/<name>"
	reserve uint64
	basis   string // "measured", "warm tree" or "default"
	dev     uint64 // the filesystem it writes
	// created: a worktree whose create succeeded; it stays booked for its
	// lifetime (until unregistered).
	created bool
	// upper: a worktree's upper bytes as its owner last reported them.
	// They are already out of the filesystem's free space, so only the rest
	// of the worktree's allowance is booked (review SP-2: no double count).
	upper uint64
	// shadow: a folder's second booking, its shadow repository's cap on the
	// filesystem that holds it (ruling F5); upper is then its size.
	shadow bool
}

// booked is what j holds back from free space: Q x its reservation, less
// what a worktree has already written.
func (j *spaceJob) booked() uint64 {
	if j.kind == "folder" {
		// The cap itself, from create to release: the fork refuses growth
		// of the upper (the trash not counted) beyond it. Upper is what the
		// upper holds now (charged), reported by the folder pass.
		return j.reserve
	}
	b := satMul(reservationFactor, j.reserve)
	if j.kind == "worktree" {
		b -= min(b, j.upper)
	}
	return b
}

// satAdd and satMul saturate at the largest uint64 instead of wrapping
// (review SP-2: a reported 2^63 wrapped a sum of bookings to less).
func satAdd(a, b uint64) uint64 {
	if a > math.MaxUint64-b {
		return math.MaxUint64
	}
	return a + b
}

func satMul(a, b uint64) uint64 {
	if a != 0 && b > math.MaxUint64/a {
		return math.MaxUint64
	}
	return a * b
}

// satSub is a - b, or a negative number when b is larger, for messages.
func satSub(a, b uint64) int64 {
	if a >= b {
		return int64(min(a-b, math.MaxInt64))
	}
	return -int64(min(b-a, math.MaxInt64))
}

// reclaimStep is one step of B4, in order.
type reclaimStep struct {
	name string
	run  func(ctx context.Context) error
}

type spaceLedger struct {
	mu      sync.Mutex
	cond    *sync.Cond
	sample  spaceSample
	measure func() spaceSample
	warm    func(kind, project string) uint64
	devOf   func(kind, project string) uint64
	steps   []reclaimStep
	// consumers names the largest consumers of a filesystem, for refusals.
	consumers func(v fsView, inodes bool) string
	// registered lists the "<uid>/<name>" keys of a project's registered
	// worktrees (nil: unknown, nothing is dropped).
	registered func(project string) map[string]bool
	// defaultReserve: the reservation of a landing or exec never measured
	// whose warm tree is unknown or smaller (never 0); defaultWorktree the
	// same for a worktree.
	defaultReserve, defaultWorktree uint64
	// ceiling is the absolute cap of a reservation and what sets it (nil:
	// none): a measured or warm-tree reservation otherwise ratchets up with
	// every job, and its memory.max (Q x it) with it.
	ceiling func(kind, project string) (uint64, string)
	// exceeded counts the jobs their own cgroup ended at memory.max.
	exceeded uint64
	// folderCap: a folder's booking, its project's upper cap (folder.go).
	folderCap func(project string) uint64
	// fsSize is the size of the filesystem a job kind of a project writes:
	// the bound of any reported upper size.
	fsSize func(kind, project string) uint64

	// trash: project -> "<uid>/<name>" -> bytes in that worktree's trash, as
	// its owner's client last reported (wtchain -op event -event trash-bytes).
	trash map[string]map[string]uint64
	// trimming: projects whose caches reclaim is cutting now; their jobs wait.
	trimming map[string]bool
	// statePath: where every sample and the ledger are written for status.
	statePath string
	// delegation: "ok", or why landings and execs are refused (status).
	delegation string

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
	l := &spaceLedger{live: map[uint64]*spaceJob{}, history: map[string][]uint64{}, trash: map[string]map[string]uint64{},
		trimming: map[string]bool{}, trigger: make(chan struct{}, 1)}
	l.cond = sync.NewCond(&l.mu)
	return l
}

// admissionKind maps a client request to the job kind B3 admits, "" for
// requests that are not admitted against space.
func admissionKind(argv []string) string {
	switch argv[0] {
	case "land", "exec":
		return argv[0]
	case "folder":
		// A folder books its upper cap from its create (or adopt) to its release.
		if flags := flagPairs(argv); flags["op"] == "create" || flags["op"] == "adopt" {
			return "folder"
		}
	case "wtchain":
		if flags := parseFlags(argv[1:]); flags["op"] == "ensure" && flags["name"] != "" {
			return "worktree"
		}
	}
	return ""
}

// flagPairs reads the flags of a checked request ARGV up to "--": "-flag
// value" pairs, and the schema's bool flags ("true"), which take no value
// (read as pairs, a bool before -project shifted every later flag: a folder
// create with -json first was booked under no project and no id).
func flagPairs(argv []string) map[string]string {
	schema := requestSchemas[argv[0]]
	out := map[string]string{}
	args := argv[1:]
	for i := 0; i < len(args) && args[i] != "--"; {
		name := strings.TrimLeft(args[i], "-")
		if slices.Contains(schema.bools, name) {
			out[name] = "true"
			i++
			continue
		}
		if i+1 >= len(args) {
			break
		}
		out[name] = args[i+1]
		i += 2
	}
	return out
}

// reservation: the largest measured write volume of the project's last jobs
// of this kind; never measured: the warm tree's size, but at least the
// configured default (a job's memory.max is Q x its reservation, and its
// processes need memory besides what it writes). Never 0.
func (l *spaceLedger) reservation(kind, project string) (uint64, string) {
	l.mu.Lock()
	past := slices.Clone(l.history[kind+"/"+project])
	l.mu.Unlock()
	if kind == "folder" && l.folderCap != nil {
		return max(l.folderCap(project), 1), "folder cap"
	}
	floor := l.defaultReserve
	if kind == "worktree" && l.defaultWorktree != 0 {
		floor = l.defaultWorktree
	}
	// The default is a floor, never undercut by a measurement: shmem + anon
	// is polled (every 200 ms), so a short job's peak can be missed, and a
	// job of the same kind may do more next time (measured: an exec measured
	// at 15 MiB reserved 30 MiB, and the next exec of the project, a tar
	// export, was OOM-killed at memory.max = 59 MiB).
	r, basis := max(floor, 1), "default"
	if len(past) != 0 && slices.Max(past) > floor {
		r, basis = slices.Max(past), "measured"
	} else if w := l.warm(kind, project); w > floor {
		r, basis = w, "warm tree"
	}
	if l.ceiling != nil {
		if c, why := l.ceiling(kind, project); c != 0 && r > c {
			return c, basis + ", capped at " + why
		}
	}
	return r, basis
}

// jobExceeded counts a job its own cgroup ended at memory.max (status:
// jobs_exceeded_memory_limit).
func (l *spaceLedger) jobExceeded() {
	l.mu.Lock()
	l.exceeded++
	l.mu.Unlock()
}

// reservationCeiling: the smaller of the project's
// landing.max_reservation_bytes (landings and execs) and 25 % of MemTotal;
// 0 when neither is known.
func reservationCeiling(cfg *Config, kind, project string, memTotal uint64) (uint64, string) {
	c, why := memTotal/4, "25% of MemTotal"
	if kind == "worktree" {
		return c, why
	}
	if p, err := loadProject(cfg, project); err == nil && p.file.Landing != nil && p.file.Landing.MaxReservationBytes != "" {
		if n, err := parseSize(p.file.Landing.MaxReservationBytes); err == nil && n > 0 && (c == 0 || uint64(n) < c) {
			c, why = uint64(n), "landing.max_reservation_bytes"
		}
	}
	return c, why
}

// sums returns Q x the reservations booked on dev (every dev when dev is
// 0): every live job and every queued job up to and including upTo (all
// queued jobs when upTo is nil).
func (l *spaceLedger) sums(dev uint64, upTo *spaceJob) (uint64, int) {
	var total uint64
	n := 0
	for _, j := range l.live {
		if dev == 0 || j.dev == dev {
			total = satAdd(total, j.booked())
			n++
		}
	}
	for _, j := range l.queue {
		if dev == 0 || j.dev == dev {
			total = satAdd(total, j.booked())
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
	if (j.kind == "worktree" || j.kind == "folder") && s.FuseMountMax > 0 {
		creating := 0
		for _, o := range l.live {
			if o.kind == "worktree" && !o.created {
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
		if v.Free < satAdd(booked, tb.Critical+tb.Low+1) {
			what := "filesystem"
			if v.Quota && v.QuotaLimit != 0 {
				what = fmt.Sprintf("filesystem (user quota %d bytes, %d used)", v.QuotaLimit, v.QuotaUsed)
			}
			return false, fmt.Sprintf("%s of %s: free %d of %d bytes, booked %d over %d jobs (%d x reservation, less a worktree's upper already written), E=%d, LOW=%d: free - booked - E = %d <= LOW",
				what, strings.Join(v.Paths, ","), v.Free, v.Size, booked, n, reservationFactor, tb.Critical, tb.Low,
				satSub(v.Free, satAdd(booked, tb.Critical))), v
		}
	}
	// Memory is short exactly as bytes are: tmpfs is memory, and every job's
	// reservation is charged to its cgroup.
	if s.PSIMem > psiMemoryShort {
		return false, fmt.Sprintf("memory short: PSI memory some avg10=%.2f > %.0f", s.PSIMem, psiMemoryShort), nil
	}
	if s.MemSource != "" {
		tb := s.memory()
		booked, n := l.sums(0, j)
		if s.MemHeadroom < satAdd(booked, tb.Critical+tb.Low+1) {
			return false, fmt.Sprintf("memory short: headroom %d bytes (%s), booked %d over %d jobs, E=%d, LOW=%d: headroom - booked - E = %d <= LOW",
				s.MemHeadroom, s.MemSource, booked, n, tb.Critical, tb.Low, satSub(s.MemHeadroom, satAdd(booked, tb.Critical))), nil
		}
	}
	return true, "", nil
}

// healthy: HIGH holds everywhere, for memory too (B4's target).
func (l *spaceLedger) healthy(s spaceSample) bool {
	for _, v := range s.FS {
		if v.Err != "" {
			continue // not reclaimable by freeing space
		}
		ti, tb := v.inodes(), v.bytes()
		booked, _ := l.sums(v.Dev, nil)
		if v.FreeInodes < ti.Critical+ti.High || v.Free < satAdd(booked, tb.Critical+tb.High) {
			return false
		}
	}
	if s.PSIMem > psiMemoryShort {
		return false
	}
	if s.MemSource != "" {
		tb := s.memory()
		booked, _ := l.sums(0, nil)
		if s.MemHeadroom < satAdd(booked, tb.Critical+tb.High) {
			return false
		}
	}
	return true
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
// with the measured numbers and the filesystem's largest consumers. key
// names a worktree ("<uid>/<name>"), "" for other kinds.
func (l *spaceLedger) admit(ctx context.Context, kind, project, key string) (*spaceJob, error) {
	reserve, basis := l.reservation(kind, project)
	dev := l.devOf(kind, project)
	l.mu.Lock()
	l.nextID++
	j := &spaceJob{id: l.nextID, kind: kind, project: project, key: key, reserve: reserve, basis: basis, dev: dev}
	l.queue = append(l.queue, j)
	queuedAfter := l.episodeStarts
	deadline := time.Now().Add(recoveryDeadline)
	for {
		s := l.measure()
		l.sample = s
		now := time.Now()
		ok, why, short := l.fits(s, j)
		// A job of a project whose caches reclaim is cutting waits for it.
		if ok && l.queue[0] == j && l.rateOK(now) && !l.trimming[project] {
			l.dequeue(j)
			l.live[j.id] = j
			if l.throttled {
				l.admittedAt = append(l.admittedAt, now)
			}
			if len(l.queue) == 0 {
				l.throttled, l.admittedAt = false, nil
			}
			l.cond.Broadcast()
			l.mu.Unlock()
			l.publish()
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
			switch {
			case final:
				what = "FUSE mounts"
			case strings.HasPrefix(why, "memory short"):
				what = "memory"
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

func (l *spaceLedger) remember(kind, project string, measured uint64) {
	key := kind + "/" + project
	h := append(l.history[key], measured)
	if len(h) > reservationHistory {
		h = h[len(h)-reservationHistory:]
	}
	l.history[key] = h
}

// finish ends a landing or exec: measured is its cgroup's memory.peak, the
// next reservation basis (0: not measured, nothing remembered).
func (l *spaceLedger) finish(j *spaceJob, measured uint64) {
	if j == nil {
		return
	}
	l.mu.Lock()
	if measured > 0 {
		l.remember(j.kind, j.project, measured)
	}
	delete(l.live, j.id)
	l.cond.Broadcast()
	l.mu.Unlock()
	l.publish()
}

// worktreeCreated ends a worktree create request: a created worktree stays
// booked for its lifetime; a failed create releases its reservation.
func (l *spaceLedger) worktreeCreated(j *spaceJob, ok bool) {
	l.mu.Lock()
	if ok {
		j.created = true
	} else {
		delete(l.live, j.id)
	}
	l.cond.Broadcast()
	l.mu.Unlock()
	l.publish()
}

// dropWorktree releases a worktree's booking (it was unregistered).
func (l *spaceLedger) dropWorktree(project, key string) {
	l.mu.Lock()
	for id, j := range l.live {
		if j.kind == "worktree" && j.project == project && j.key == key && j.created {
			delete(l.live, id)
		}
	}
	l.cond.Broadcast()
	l.mu.Unlock()
	l.publish()
}

// dropFolder releases a folder's booking (`folder release`).
func (l *spaceLedger) dropFolder(id string) {
	l.mu.Lock()
	for k, j := range l.live {
		if j.kind == "folder" && j.key == id && j.created {
			delete(l.live, k)
		}
	}
	l.cond.Broadcast()
	l.mu.Unlock()
	l.publish()
}

// folderShadowBooking: what the ledger books for a folder's shadow
// repository: its cap on the device holding it, and its size now.
type folderShadowBooking struct {
	project string
	cap     uint64
	bytes   uint64
	dev     uint64
}

// syncFolders brings the folder bookings to the folders that exist (the
// folder pass's measurement, id -> the upper's bytes): a folder gone without a
// release request (reaped) loses its bookings; each booking records the
// bytes its upper holds (charged; the booking stays the cap). Each folder
// also has a booking of its shadow repository's cap (SHADOWS), made here
// the first time the pass sees the folder.
func (l *spaceLedger) syncFolders(charged map[string]uint64, shadows map[string]folderShadowBooking) {
	l.mu.Lock()
	booked := map[string]bool{}
	for k, j := range l.live {
		if j.kind != "folder" || !j.created {
			continue
		}
		n, ok := charged[j.key]
		if !ok {
			delete(l.live, k)
			continue
		}
		if j.shadow {
			booked[j.key] = true
			if b, ok := shadows[j.key]; ok {
				j.upper, j.reserve = b.bytes, max(b.cap, 1)
			}
			continue
		}
		j.upper = n
	}
	for id, b := range shadows {
		if _, ok := charged[id]; !ok || booked[id] {
			continue
		}
		l.nextID++
		l.live[l.nextID] = &spaceJob{id: l.nextID, kind: "folder", project: b.project, key: id, reserve: max(b.cap, 1),
			basis: "folder shadow cap", dev: b.dev, created: true, shadow: true, upper: b.bytes}
	}
	l.cond.Broadcast()
	l.mu.Unlock()
	l.publish()
}

// bookFolder books a folder found at daemon start (B2), at its recorded cap.
func (l *spaceLedger) bookFolder(project, id string, cap uint64) {
	dev := l.devOf("folder", project)
	l.mu.Lock()
	l.nextID++
	l.live[l.nextID] = &spaceJob{id: l.nextID, kind: "folder", project: project, key: id, reserve: max(cap, 1), basis: "folder cap", dev: dev, created: true}
	l.mu.Unlock()
}

// bookWorktree books a registered worktree found at daemon start (B2: the
// ledger is rebuilt from live jobs, never read from disk).
func (l *spaceLedger) bookWorktree(project, key string) {
	reserve, basis := l.reservation("worktree", project)
	dev := l.devOf("worktree", project)
	l.mu.Lock()
	l.nextID++
	l.live[l.nextID] = &spaceJob{id: l.nextID, kind: "worktree", project: project, key: key, reserve: reserve, basis: basis, dev: dev, created: true}
	l.mu.Unlock()
}

// checkReport bounds a size a client reports: no upper or trash can hold
// more than the filesystem it is on (review SP-2: 2^63 was taken as is).
func (l *spaceLedger) checkReport(what, project, key string, n uint64) error {
	if l.fsSize == nil {
		return nil
	}
	if size := l.fsSize("worktree", project); size != 0 && n > size {
		logger.Warn("client report refused: larger than its filesystem", "what", what, "project", project, "worktree", key, "bytes", n, "fs_size", size)
		return fmt.Errorf("%s of worktree %s of project %s reported as %d bytes, more than its filesystem holds (%d bytes); not recorded", what, key, project, n, size)
	}
	return nil
}

// noteUpper records a worktree's upper bytes as its owner's client reported
// them (only it can read the upper): the measured volume of worktrees of
// the project; the worktree's reservation grows to it, and its booking is
// what is left of Q x that reservation beyond those bytes.
func (l *spaceLedger) noteUpper(project, key string, n uint64) error {
	if err := l.checkReport("upper", project, key, n); err != nil {
		return err
	}
	l.mu.Lock()
	if n > 0 {
		l.remember("worktree", project, n)
	}
	for _, j := range l.live {
		if j.kind == "worktree" && j.project == project && j.key == key {
			j.upper = n
			if n > j.reserve {
				j.reserve, j.basis = n, "measured"
			}
		}
	}
	l.cond.Broadcast()
	l.mu.Unlock()
	l.publish()
	return nil
}

// beginTrim marks project's caches as being cut, unless it has admitted or
// queued jobs (they may use the caches now); endTrim lets its jobs in again.
func (l *spaceLedger) beginTrim(project string) bool {
	l.mu.Lock()
	defer l.mu.Unlock()
	for _, j := range l.live {
		if j.project == project && j.kind != "worktree" {
			return false
		}
	}
	for _, j := range l.queue {
		if j.project == project && j.kind != "worktree" {
			return false
		}
	}
	l.trimming[project] = true
	return true
}

func (l *spaceLedger) endTrim(project string) {
	l.mu.Lock()
	delete(l.trimming, project)
	l.cond.Broadcast()
	l.mu.Unlock()
}

func (l *spaceLedger) noteTrash(project, key string, n uint64) error {
	if err := l.checkReport("trash", project, key, n); err != nil {
		return err
	}
	l.mu.Lock()
	if l.trash[project] == nil {
		l.trash[project] = map[string]uint64{}
	}
	l.trash[project][key] = n
	l.mu.Unlock()
	l.publish()
	return nil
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
		Kind, Project, Key, Basis string
		Reserve, Upper, Booked    uint64
		Admitted                  bool
	}
	var jobs []jobView
	for _, j := range l.live {
		jobs = append(jobs, jobView{j.kind, j.project, j.key, j.basis, j.reserve, j.upper, j.booked(), true})
	}
	for _, j := range l.queue {
		jobs = append(jobs, jobView{j.kind, j.project, j.key, j.basis, j.reserve, j.upper, j.booked(), false})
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
		"mem_headroom": l.sample.MemHeadroom, "mem_source": l.sample.MemSource, "mem_total": l.sample.MemSize, "daemon_memory_max": l.sample.DaemonMemMax, "daemon_memory_current": l.sample.DaemonMemCurrent, "psi_memory_some_avg10": l.sample.PSIMem,
		"psi_cpu_some_avg10": l.sample.PSICPU, "swap_used": l.sample.SwapUsed, "fds": l.sample.FDs, "procs": l.sample.Procs,
		"fuse_mounts": l.sample.FuseMounts, "fuse_mount_max": l.sample.FuseMountMax, "memory_short": l.sample.memoryShort(),
		"reclaim_running": l.running, "reclaim_episodes": l.episodes, "jobs_exceeded_memory_limit": l.exceeded, "worktree_trash_bytes": l.trash, "cgroup_delegation": l.delegation}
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

// observe records a sample, drops bookings of worktrees no longer registered,
// and says whether reclaim is due.
func (l *spaceLedger) observe(s spaceSample) bool {
	projects := map[string]bool{}
	l.mu.Lock()
	for _, j := range l.live {
		if j.kind == "worktree" && j.created {
			projects[j.project] = true
		}
	}
	l.mu.Unlock()
	registered := map[string]map[string]bool{}
	if l.registered != nil {
		for project := range projects {
			registered[project] = l.registered(project)
		}
	}
	l.mu.Lock()
	defer l.mu.Unlock()
	l.sample = s
	for id, j := range l.live {
		if reg := registered[j.project]; j.kind == "worktree" && j.created && reg != nil && !reg[j.key] {
			delete(l.live, id)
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
		l.mu.Unlock()
		if reached || ctx.Err() != nil {
			break
		}
		before := uint64(0)
		if len(s.FS) != 0 {
			before = s.FS[0].Free
		}
		err := step.run(ctx)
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
		if err != nil {
			continue
		}
		if p.file.Worktree != nil {
			paths = append(paths, p.file.Worktree.Root) // where the uppers live
		}
		if p.file.Landing == nil {
			continue
		}
		paths = append(paths, p.file.Landing.Path)
		for _, cache := range p.file.Landing.Caches {
			paths = append(paths, cache.Path)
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

// serviceCgroup is the daemon's delegated cgroup (memory headroom, PSI and
// process count are read there: it holds the daemon and every job).
var serviceCgroup string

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
	cg := serviceCgroup
	if cg == "" {
		cg = selfCgroup()
	}
	s.MemHeadroom, s.MemSource, s.MemSize = meminfo("MemAvailable"), "MemAvailable", meminfo("MemTotal")
	if s.MemHeadroom == 0 {
		s.MemSource = ""
	}
	s.DaemonMemMax, s.DaemonMemCurrent = cgroupMemory(selfCgroup())
	s.PSIMem = psiSomeAvg10(cg, "memory")
	s.PSICPU = psiSomeAvg10(cg, "cpu")
	s.SwapUsed = meminfo("SwapTotal") - min(meminfo("SwapTotal"), meminfo("SwapFree"))
	if fds, err := os.ReadDir("/proc/self/fd"); err == nil {
		s.FDs = len(fds)
	}
	if cg != "" {
		if data, err := os.ReadFile(filepath.Join(cg, "pids.current")); err == nil {
			s.Procs, _ = strconv.Atoi(strings.TrimSpace(string(data)))
		}
	}
	s.FuseMounts, s.FuseMountMax = fuseMounts()
	return s
}

func fuseConfPath() string {
	if path := testHook("FUSE_CONF"); path != "" {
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

// cgroupMemory: memory.max (0: "max" or unreadable) and memory.current of cg.
func cgroupMemory(cg string) (limit, current uint64) {
	if cg == "" {
		return 0, 0
	}
	if data, err := os.ReadFile(filepath.Join(cg, "memory.max")); err == nil {
		limit, _ = strconv.ParseUint(strings.TrimSpace(string(data)), 10, 64)
	}
	if data, err := os.ReadFile(filepath.Join(cg, "memory.current")); err == nil {
		current, _ = strconv.ParseUint(strings.TrimSpace(string(data)), 10, 64)
	}
	return limit, current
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

func spaceSteps(cfg *Config, self string, l *spaceLedger) []reclaimStep {
	return []reclaimStep{
		{"garbage", func(ctx context.Context) error {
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
		{"caches", func(ctx context.Context) error {
			names, _ := projectNames(cfg)
			for _, name := range names {
				p, err := loadProject(cfg, name)
				if err != nil || p.file.Landing == nil {
					continue
				}
				for cache, volume := range p.file.Landing.Caches {
					// Decided per cache under the ledger's lock: a project with
					// an admitted or queued landing or exec keeps its caches;
					// otherwise its new jobs wait until this cut is done.
					if !l.beginTrim(name) {
						logger.Info("reclaim: cache kept, the project has admitted jobs", "project", name, "cache", cache)
						continue
					}
					n, err := trimCache(volume.Path, volume.SoftBytes)
					l.endTrim(name)
					logger.Info("reclaim: cache trimmed to its soft size", "project", name, "cache", cache, "soft_bytes", volume.SoftBytes, "files_removed", n, "error", errString(err))
				}
			}
			return nil
		}},
		{"dedup", func(ctx context.Context) error {
			return runWtchainSteps(ctx, cfg, self, []string{"dedup", "-apply"}, []string{"compact"}, []string{"gc", "-apply"})
		}},
		{"worktrees", func(ctx context.Context) error {
			// R3: an agent's files go only with its owner's discard, or when
			// the worktree is proven clean and saved; that proof reads the
			// upper and the git registration, which live in the owner's uid
			// (0700) where the service cannot look. The service therefore
			// deletes no worktree; it names them for their owners.
			for _, name := range worktreeProjects(cfg) {
				keys := slices.Sorted(maps.Keys(registeredWorktrees(cfg, name)))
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

// registeredWorktrees reads a project's worktree registry ("<uid>/<name>"
// keys); nil when it cannot be read.
func registeredWorktrees(cfg *Config, project string) map[string]bool {
	data, err := os.ReadFile(filepath.Join(cfg.WorktreeLayers, project, "registry.json"))
	if errors.Is(err, os.ErrNotExist) {
		return map[string]bool{}
	}
	reg := map[string]json.RawMessage{}
	if err != nil || json.Unmarshal(data, &reg) != nil {
		return nil
	}
	out := map[string]bool{}
	for key := range reg {
		out[key] = true
	}
	return out
}

// delegationMissing starts every refusal and status line about it.
const delegationMissing = "cgroup delegation missing: the unit needs Delegate=yes"

// theCgroups bounds and measures every landing and exec (B3 (a)).
var theCgroups *jobCgroups

// startSpaceLoop builds the daemon's ledger (with the registered worktrees,
// booked for their lifetime) and starts its sampler.
func startSpaceLoop(ctx context.Context, cfg *Config, self string, cgroups *jobCgroups) *spaceLedger {
	l := newSpaceLedger()
	serviceCgroup = cgroups.service
	l.measure = func() spaceSample { return sampleSpace(ctx, cfg) }
	l.devOf = func(kind, project string) uint64 {
		path := cfg.Root
		if kind == "worktree" {
			path = cfg.WorktreeLayers
			if p, err := loadProject(cfg, project); err == nil && p.file.Worktree != nil {
				path = p.file.Worktree.Root
			}
		}
		dev, _ := deviceOf(path)
		return dev
	}
	l.warm = func(kind, project string) uint64 { return warmSize(ctx, cfg, kind, project) }
	l.ceiling = func(kind, project string) (uint64, string) { return reservationCeiling(cfg, kind, project, meminfo("MemTotal")) }
	l.defaultReserve = cfg.defaultReservation()
	l.defaultWorktree = cfg.defaultWorktreeReservation()
	l.fsSize = func(kind, project string) uint64 {
		var st unix.Statfs_t
		dev := l.devOf(kind, project)
		for _, path := range enginePaths(cfg) {
			if d, ok := deviceOf(path); ok && d == dev && unix.Statfs(path, &st) == nil {
				return st.Blocks * uint64(st.Bsize)
			}
		}
		return 0
	}
	l.delegation = "ok"
	if cgroups.err != nil {
		l.delegation = fmt.Sprintf("%s: %v", delegationMissing, cgroups.err)
	}
	l.registered = func(project string) map[string]bool { return registeredWorktrees(cfg, project) }
	l.steps = spaceSteps(cfg, self, l)
	l.consumers = largestConsumers
	l.statePath = spaceViewPath(cfg)
	for _, name := range worktreeProjects(cfg) {
		for key := range registeredWorktrees(cfg, name) {
			l.bookWorktree(name, key)
		}
	}
	l.folderCap = func(project string) uint64 {
		p, err := loadProject(cfg, project)
		if err != nil {
			return 0
		}
		capBytes, _ := p.folderCaps(cfg)
		return capBytes
	}
	if files, err := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.json")); err == nil {
		for _, f := range files {
			if r, err := loadFolder(cfg, strings.TrimSuffix(filepath.Base(f), ".json")); err == nil {
				l.bookFolder(r.Project, r.ID, r.MaxUpperBytes)
			}
		}
	}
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

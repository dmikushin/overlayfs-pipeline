package main

// Per-job cgroups (ENGINE-GOALS B3 (a)). Every landing and exec request runs
// in a cgroup of its own below the daemon's (delegated) cgroup:
//
//	<service>/daemon     the daemon and its maintenance children
//	<service>/job-<id>   one admitted request: memory.max = Q x reservation,
//	                     memory.swap.max = 0, memory.oom.group = 1
//
// The measured write volume of a job is the largest shmem + anon of its
// memory.stat while it ran (polled, and read once more at its end): tmpfs
// pages it writes are shmem, its processes' heaps are anon. Page cache
// ("file") is left out: reading files writes nothing, and the kernel
// reclaims that cache at memory.max instead of failing (review SP-1:
// memory.peak, which counts it, grew a read-only exec's reservation
// 140 -> 281 -> 353 MB).
//
// The daemon needs a cgroup of its own with the memory controller available
// (systemd: Delegate=yes). Without one it still serves; landings and execs
// are refused with exit 78 (EX_CONFIG) and `status` names the cause.

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"sync"
	"time"

	"golang.org/x/sys/unix"
)

type jobCgroups struct {
	service string // the delegated cgroup directory
	err     error  // why jobs cannot be bounded; nil when they can
}

// setupJobCgroups moves the daemon into <service>/daemon and enables the
// memory controller for its children.
func setupJobCgroups() *jobCgroups {
	own := selfCgroup()
	if own == "" {
		return &jobCgroups{err: errors.New("the daemon's cgroup v2 is unknown (/proc/self/cgroup)")}
	}
	service := own
	if filepath.Base(own) == "daemon" {
		service = filepath.Dir(own) // already moved (a restart within the same cgroup)
	}
	fail := func(format string, args ...any) *jobCgroups {
		return &jobCgroups{service: service, err: fmt.Errorf("per-job cgroups unavailable under %s: %s; run the daemon in a delegated cgroup of its own (systemd Delegate=yes)",
			service, fmt.Sprintf(format, args...))}
	}
	controllers, err := os.ReadFile(filepath.Join(service, "cgroup.controllers"))
	if err != nil {
		return fail("%v", err)
	}
	if !slices.Contains(strings.Fields(string(controllers)), "memory") {
		return fail("the memory controller is not delegated (cgroup.controllers: %q)", strings.TrimSpace(string(controllers)))
	}
	if service == own {
		procs, err := os.ReadFile(filepath.Join(own, "cgroup.procs"))
		if err != nil {
			return fail("%v", err)
		}
		self := strconv.Itoa(os.Getpid())
		var others []string
		for _, pid := range strings.Fields(string(procs)) {
			if pid != self {
				others = append(others, pid)
			}
		}
		if len(others) != 0 {
			return fail("the cgroup also holds pids %s", strings.Join(others, ","))
		}
		leaf := filepath.Join(service, "daemon")
		if err := os.Mkdir(leaf, 0755); err != nil && !errors.Is(err, os.ErrExist) {
			return fail("%v", err)
		}
		if err := os.WriteFile(filepath.Join(leaf, "cgroup.procs"), []byte(self), 0); err != nil {
			return fail("move the daemon to %s: %v", leaf, err)
		}
	}
	if err := os.WriteFile(filepath.Join(service, "cgroup.subtree_control"), []byte("+memory"), 0); err != nil {
		return fail("enable +memory in cgroup.subtree_control: %v", err)
	}
	// Job cgroups a previous daemon left (it was killed) are empty by now
	// unless their processes still run; empty ones go.
	old, _ := filepath.Glob(filepath.Join(service, "job-*"))
	for _, dir := range old {
		_ = unix.Rmdir(dir)
	}
	return &jobCgroups{service: service}
}

// limitDaemonLeaf caps the daemon's own leaf <service>/daemon: memory.max =
// limit and no swap (incident 2026-12-09: an uncapped build-snapshotter
// process reached 421 GB), and no memory.high: measured with a 1 GiB leaf
// and memory.high at 80 %, a daemon allocating without bound was throttled
// from 897 MB at 8 s to 1020 MB at 118 s without being killed (with no swap
// nothing can be reclaimed): a stalled daemon for minutes, at 16 GiB about
// an hour, where memory.max alone kills it at once and the unit's restart
// policy brings it back. Only the daemon and
// its maintenance children live there: jobs are siblings with limits of
// their own, and admission reads the host's memory, not this limit.
func limitDaemonLeaf(service string, limit uint64) error {
	leaf := filepath.Join(service, "daemon")
	for _, w := range [][2]string{{"memory.max", strconv.FormatUint(limit, 10)}, {"memory.swap.max", "0"}} {
		if err := os.WriteFile(filepath.Join(leaf, w[0]), []byte(w[1]), 0); err != nil {
			return fmt.Errorf("%s/%s: %w", leaf, w[0], err)
		}
	}
	return nil
}

// jobCgroup is one job's cgroup, open for CLONE_INTO_CGROUP.
type jobCgroup struct {
	dir   string
	fd    int
	limit uint64
	// written: the largest shmem + anon seen; stop ends the poller.
	mu      sync.Mutex
	written uint64
	stop    chan struct{}
	stopped chan struct{}
}

// jobPollInterval: how often a live job's memory.stat is read.
const jobPollInterval = 200 * time.Millisecond

// writtenBytes is shmem + anon of a memory.stat text.
func writtenBytes(stat string) uint64 {
	var total uint64
	for _, line := range strings.Split(stat, "\n") {
		key, value, ok := strings.Cut(line, " ")
		if ok && (key == "shmem" || key == "anon") {
			n, _ := strconv.ParseUint(strings.TrimSpace(value), 10, 64)
			total += n
		}
	}
	return total
}

// oomCounts reads memory.events: oom counts charges that failed at
// memory.max after reclaim (a write() to tmpfs then fails with ENOMEM or
// ENOSPC; the OOM killer runs only for page faults), oom_kill the processes
// the OOM killer ended.
func oomCounts(events string) (ooms, kills uint64) {
	for _, line := range strings.Split(events, "\n") {
		key, value, _ := strings.Cut(line, " ")
		n, _ := strconv.ParseUint(strings.TrimSpace(value), 10, 64)
		switch key {
		case "oom":
			ooms = n
		case "oom_kill":
			kills = n
		}
	}
	return ooms, kills
}

// exceeded decides B3 (a)'s named result: the OOM killer ended the job, or
// it failed after a charge failed at memory.max. A job that exits 0 has not
// exceeded anything, whatever its oom count (review SP-1: cold read-only
// walks had 74-881 "oom" events and exit 0; page cache was reclaimed).
func exceeded(exitCode int, ooms, kills uint64) bool {
	return kills != 0 || exitCode != 0 && ooms != 0
}

// killableByOOM makes this process (the daemon, a request supervisor) and its
// children killable by the OOM killer:
// a parent with oom_score_adj -1000 (an OOM-protected session) passes it on,
// and the kernel then never kills them; at memory.max the job livelocks
// (measured: 104124 "oom" events, 0 kills, a 50 MiB cgroup's process spinning
// until killed by hand). Raising the value needs no privilege.
func killableByOOM() {
	data, err := os.ReadFile("/proc/self/oom_score_adj")
	if err != nil {
		return
	}
	if n, err := strconv.Atoi(strings.TrimSpace(string(data))); err == nil && n < 0 {
		if err := os.WriteFile("/proc/self/oom_score_adj", []byte("0"), 0); err != nil {
			logger.Warn("oom_score_adj stays negative: a memory.max cannot kill this process", "value", n, "error", err)
		}
	}
}

func (g *jobCgroup) sample() {
	if data, err := os.ReadFile(filepath.Join(g.dir, "memory.stat")); err == nil {
		n := writtenBytes(string(data))
		g.mu.Lock()
		g.written = max(g.written, n)
		g.mu.Unlock()
	}
}

func (g *jobCgroup) poll() {
	defer close(g.stopped)
	ticker := time.NewTicker(jobPollInterval)
	defer ticker.Stop()
	for {
		select {
		case <-g.stop:
			return
		case <-ticker.C:
			g.sample()
		}
	}
}

func (c *jobCgroups) create(id uint64, limit uint64) (*jobCgroup, error) {
	if c.err != nil {
		return nil, c.err
	}
	dir := filepath.Join(c.service, fmt.Sprintf("job-%d-%d", os.Getpid(), id))
	if err := os.Mkdir(dir, 0755); err != nil {
		return nil, fmt.Errorf("job cgroup: %w", err)
	}
	if err := os.WriteFile(filepath.Join(dir, "memory.max"), []byte(strconv.FormatUint(limit, 10)), 0); err != nil {
		_ = unix.Rmdir(dir)
		return nil, fmt.Errorf("job cgroup: set memory.max=%d: %w", limit, err)
	}
	// One job is one unit: an OOM ends all of its processes, not one of them.
	if err := os.WriteFile(filepath.Join(dir, "memory.oom.group"), []byte("1"), 0); err != nil {
		_ = unix.Rmdir(dir)
		return nil, fmt.Errorf("job cgroup: set memory.oom.group=1: %w", err)
	}
	// Shmem pushed to swap would leave the bound; no swap for jobs.
	if _, err := os.Stat(filepath.Join(dir, "memory.swap.max")); err == nil {
		if err := os.WriteFile(filepath.Join(dir, "memory.swap.max"), []byte("0"), 0); err != nil {
			_ = unix.Rmdir(dir)
			return nil, fmt.Errorf("job cgroup: set memory.swap.max=0: %w", err)
		}
	}
	fd, err := unix.Open(dir, unix.O_DIRECTORY|unix.O_RDONLY|unix.O_CLOEXEC, 0)
	if err != nil {
		_ = unix.Rmdir(dir)
		return nil, fmt.Errorf("job cgroup: open: %w", err)
	}
	g := &jobCgroup{dir: dir, fd: fd, limit: limit, stop: make(chan struct{}), stopped: make(chan struct{})}
	go g.poll()
	return g, nil
}

// finish returns the job's measured write volume and OOM counts and removes
// its cgroup once its processes are gone (the request's PID namespace ends
// with the supervisor).
func (g *jobCgroup) finish() (written, ooms, kills uint64) {
	close(g.stop)
	<-g.stopped
	g.sample() // tmpfs files the job left are still charged to it
	unix.Close(g.fd)
	g.mu.Lock()
	written = g.written
	g.mu.Unlock()
	if data, err := os.ReadFile(filepath.Join(g.dir, "memory.events")); err == nil {
		ooms, kills = oomCounts(string(data))
	}
	for range 100 {
		if err := unix.Rmdir(g.dir); err == nil || errors.Is(err, unix.ENOENT) {
			return written, ooms, kills
		}
		time.Sleep(20 * time.Millisecond)
	}
	logger.Warn("job cgroup still busy; the next daemon start removes it", "cgroup", g.dir)
	return written, ooms, kills
}

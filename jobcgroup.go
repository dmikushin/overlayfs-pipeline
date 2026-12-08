package main

// Per-job cgroups (ENGINE-GOALS B3 (a)). Every landing and exec request runs
// in a cgroup of its own below the daemon's (delegated) cgroup:
//
//	<service>/daemon     the daemon and its maintenance children
//	<service>/job-<id>   one admitted request: memory.max = Q x reservation,
//	                     memory.swap.max = 0; tmpfs pages the job writes
//	                     (shmem) are charged to it, so memory.peak is its
//	                     measured write volume (plus its processes' memory)
//
// The daemon needs a cgroup of its own with the memory controller available
// (systemd: Delegate=yes). Without one, landings and execs are refused: there
// is nothing to bound what they write.

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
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

// jobCgroup is one job's cgroup, open for CLONE_INTO_CGROUP.
type jobCgroup struct {
	dir   string
	fd    int
	limit uint64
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
	return &jobCgroup{dir: dir, fd: fd, limit: limit}, nil
}

// finish reads the job's peak and OOM events and removes its cgroup once its
// processes are gone (the request's PID namespace ends with the supervisor).
func (g *jobCgroup) finish() (peak, oomKills uint64) {
	unix.Close(g.fd)
	if data, err := os.ReadFile(filepath.Join(g.dir, "memory.peak")); err == nil {
		peak, _ = strconv.ParseUint(strings.TrimSpace(string(data)), 10, 64)
	}
	if data, err := os.ReadFile(filepath.Join(g.dir, "memory.events")); err == nil {
		for _, line := range strings.Split(string(data), "\n") {
			// "oom": an allocation failed at memory.max (a process may then
			// die of it without an OOM kill); "oom_kill": the OOM killer ran.
			key, value, _ := strings.Cut(line, " ")
			if key == "oom" || key == "oom_kill" {
				n, _ := strconv.ParseUint(strings.TrimSpace(value), 10, 64)
				oomKills = max(oomKills, n)
			}
		}
	}
	for range 100 {
		if err := unix.Rmdir(g.dir); err == nil || errors.Is(err, unix.ENOENT) {
			return peak, oomKills
		}
		time.Sleep(20 * time.Millisecond)
	}
	logger.Warn("job cgroup still busy; the next daemon start removes it", "cgroup", g.dir)
	return peak, oomKills
}

package engine

// The daemon's delegated cgroup (ENGINE-GOALS B3 (a)):
//
//	<service>/daemon     the daemon and its maintenance children, capped by
//	                     limitDaemonLeaf
//
// The per-request job cgroups <service>/job-<pid>-<id> of the retired engine
// land and exec requests are no longer created; a start removes empty ones a
// previous release left.
//
// The daemon needs a cgroup of its own with the memory controller available
// (systemd: Delegate=yes). Without one it still serves, without its own
// memory cap, and `status` names the cause.

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strconv"
	"strings"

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
// policy brings it back. Only the daemon and its maintenance children live
// there; admission reads the host's memory, not this limit.
func limitDaemonLeaf(service string, limit uint64) error {
	leaf := filepath.Join(service, "daemon")
	for _, w := range [][2]string{{"memory.max", strconv.FormatUint(limit, 10)}, {"memory.swap.max", "0"}} {
		if err := os.WriteFile(filepath.Join(leaf, w[0]), []byte(w[1]), 0); err != nil {
			return fmt.Errorf("%s/%s: %w", leaf, w[0], err)
		}
	}
	return nil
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

package main

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strings"

	"golang.org/x/sys/unix"
)

// isolation is what the mount worker removes from a build command's view of
// the host. Builds run project code as the service user (root of their user
// namespace), so without it a build could delete snapshots, forge leases or
// named roots, talk to the plugin socket, or rewrite a canonical repository.
type isolation struct {
	// Hidden directories are covered by an empty read-only tmpfs.
	Hidden []string `json:"hidden"`
	// ReadOnly directories stay visible (a build fetches the candidate from
	// the canonical repository) but cannot be written.
	ReadOnly []string `json:"read_only"`
	// Network keeps the host's network; without it the build gets a network
	// namespace of its own with only loopback.
	Network bool `json:"network"`
}

// isolation hides the backend, the state, the plugin socket's directory, the
// audit log's directory and the daemon's control socket directory, and makes
// the projects directory read-only.
func (c *Config) isolation() *isolation {
	hidden := []string{c.Root, c.State, filepath.Dir(c.Socket)}
	if c.LogFile != "" {
		hidden = append(hidden, filepath.Dir(c.LogFile))
	}
	// Set by `daemon` for everything it runs.
	if control := os.Getenv(controlEnv); absolute(control) {
		hidden = append(hidden, filepath.Dir(control))
	}
	// A project's build (the adapter names its project) sees its own cache
	// volumes and no other project's, and the host network only if its file
	// says network: true. Other builds keep the host network and see no
	// project's caches.
	network, current := true, os.Getenv("OVERLAY_LAND_PROJECT")
	if names, err := projectNames(c); err == nil {
		for _, name := range names {
			p, err := loadProject(c, name)
			if err != nil || p.file.Landing == nil {
				continue
			}
			if name == current {
				network = p.file.Landing.Network != nil && *p.file.Landing.Network
				continue
			}
			for _, dir := range p.file.Landing.Caches {
				hidden = append(hidden, dir)
			}
		}
	}
	slices.Sort(hidden)
	hidden = slices.Compact(hidden)
	// A directory inside another hidden one is already invisible; mounting
	// over it after its parent is covered would fail.
	var outer []string
	for _, dir := range hidden {
		if !slices.ContainsFunc(outer, func(o string) bool { return strings.HasPrefix(dir, o+"/") }) {
			outer = append(outer, dir)
		}
	}
	iso := &isolation{Hidden: outer, Network: network}
	if c.Projects != "" {
		iso.ReadOnly = []string{c.Projects}
	}
	return iso
}

// lockedFlags are the per-mount flags a user namespace may not clear on a
// mount it inherited; a read-only remount must repeat them (statfs reports
// them with the same bit values as the MS_ flags).
const lockedFlags = unix.MS_NOSUID | unix.MS_NODEV | unix.MS_NOEXEC | unix.MS_NOATIME | unix.MS_NODIRATIME | unix.MS_RELATIME

// apply runs in the mount worker's private mount namespace.
func (iso *isolation) apply() error {
	if iso == nil {
		return nil
	}
	for _, dir := range iso.ReadOnly {
		if err := unix.Mount(dir, dir, "", unix.MS_BIND|unix.MS_REC, ""); err != nil {
			return fmt.Errorf("mount worker: bind %s for a read-only view: %w", dir, err)
		}
		var st unix.Statfs_t
		if err := unix.Statfs(dir, &st); err != nil {
			return fmt.Errorf("mount worker: statfs %s: %w", dir, err)
		}
		if err := unix.Mount("", dir, "", unix.MS_BIND|unix.MS_REMOUNT|unix.MS_RDONLY|uintptr(st.Flags)&lockedFlags, ""); err != nil {
			return fmt.Errorf("mount worker: remount %s read-only: %w", dir, err)
		}
	}
	// The build's own /proc: only the processes of its PID namespace, so
	// it cannot open /proc/PID/root, cwd or fd of service processes.
	if err := unix.Mount("proc", "/proc", "proc", unix.MS_NOSUID|unix.MS_NODEV|unix.MS_NOEXEC, ""); err != nil {
		return fmt.Errorf("mount worker: mount the build's /proc: %w", err)
	}
	for _, dir := range iso.Hidden {
		if _, err := os.Stat(dir); errors.Is(err, os.ErrNotExist) {
			continue
		}
		if err := unix.Mount("build-snapshotter-hidden", dir, "tmpfs", unix.MS_RDONLY|unix.MS_NOSUID|unix.MS_NODEV|unix.MS_NOEXEC, "size=4k,mode=0555"); err != nil {
			return fmt.Errorf("mount worker: hide %s from the build: %w", dir, err)
		}
	}
	return nil
}

// isolateNetwork gives the calling thread, and every process it starts from
// now on, a network namespace of its own with loopback up. The caller keeps
// the goroutine on this thread (runtime.LockOSThread) until it has started
// the build.
func isolateNetwork() error {
	if err := unix.Unshare(unix.CLONE_NEWNET); err != nil {
		return fmt.Errorf("mount worker: new network namespace: %w", err)
	}
	fd, err := unix.Socket(unix.AF_INET, unix.SOCK_DGRAM|unix.SOCK_CLOEXEC, 0)
	if err != nil {
		return fmt.Errorf("mount worker: socket for loopback: %w", err)
	}
	defer unix.Close(fd)
	ifr, err := unix.NewIfreq("lo")
	if err != nil {
		return err
	}
	if err := unix.IoctlIfreq(fd, unix.SIOCGIFFLAGS, ifr); err != nil {
		return fmt.Errorf("mount worker: read loopback flags: %w", err)
	}
	ifr.SetUint16(ifr.Uint16() | unix.IFF_UP)
	if err := unix.IoctlIfreq(fd, unix.SIOCSIFFLAGS, ifr); err != nil {
		return fmt.Errorf("mount worker: bring loopback up: %w", err)
	}
	return nil
}

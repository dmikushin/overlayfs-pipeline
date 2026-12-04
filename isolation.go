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
	iso := &isolation{Hidden: outer}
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

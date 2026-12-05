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
// namespace), so without it a build could delete snapshots, forge leases,
// talk to the plugin socket, read other projects' repositories, or reach
// host services.
type isolation struct {
	// Covers are directories covered by an empty tmpfs: read-only, or a
	// fresh private writable one (Writable: /tmp and the project path
	// prefixes of a build without network).
	Covers []cover `json:"covers"`
	// Exposes are directories under a cover that the build still sees: the
	// original directory bound back in (read-only unless Writable).
	Exposes []cover `json:"exposes"`
	// Network keeps the host's network; without it the build gets a network
	// namespace of its own with only loopback.
	Network bool `json:"network"`
}

type cover struct {
	Dir      string `json:"dir"`
	Writable bool   `json:"writable"`
}

// isolation covers the backend, the state, the plugin socket's, the audit
// log's and the daemon's control socket directories, other projects' cache
// volumes, and the projects directory, binding back only the build's own
// project's canonical repository and submodule mirrors (read-only). A project
// build without network: true also gets a read-only empty /run, a private
// /tmp and a private tmpfs over every project_paths prefix, in which only
// the snapshot view, its own build path and its own caches are bound back:
// no host Unix socket is reachable by path.
func (c *Config) isolation() *isolation {
	ro := []string{c.Root, c.State, filepath.Dir(c.Socket)}
	if c.LogFile != "" {
		ro = append(ro, filepath.Dir(c.LogFile))
	}
	// Set by `daemon` for everything it runs.
	if control := os.Getenv(controlEnv); absolute(control) {
		ro = append(ro, filepath.Dir(control))
	}
	if c.Projects != "" {
		ro = append(ro, c.Projects)
	}
	iso := &isolation{Network: true}
	// The build's own project is named by the adapter's environment (set by
	// the service from the accepted file: during a first seed there is no
	// record yet).
	current := os.Getenv("OVERLAY_LAND_PROJECT")
	if names, err := projectNames(c); err == nil {
		for _, name := range names {
			p, err := loadProject(c, name)
			if err != nil || p.file.Landing == nil || name == current {
				continue
			}
			for _, dir := range p.file.Landing.Caches {
				ro = append(ro, dir)
			}
		}
	}
	var covers []cover
	for _, dir := range ro {
		covers = append(covers, cover{Dir: dir})
	}
	if current != "" {
		iso.Network = os.Getenv("OVERLAY_LAND_NETWORK") == "true"
		iso.Exposes = append(iso.Exposes, cover{Dir: os.Getenv("OVERLAY_LAND_REPO")}, cover{Dir: os.Getenv("OVERLAY_LAND_MODULES")})
		if !iso.Network {
			covers = append(covers, cover{Dir: "/run"}, cover{Dir: "/tmp", Writable: true})
			for _, prefix := range c.ProjectPaths {
				covers = append(covers, cover{Dir: prefix, Writable: true})
			}
			iso.Exposes = append(iso.Exposes, cover{Dir: c.View, Writable: true}, cover{Dir: os.Getenv("OVERLAY_LAND_PATH"), Writable: true})
			for _, dir := range filepath.SplitList(os.Getenv("OVERLAY_LAND_CACHES")) {
				iso.Exposes = append(iso.Exposes, cover{Dir: dir, Writable: true})
			}
		}
	}
	iso.Exposes = slices.DeleteFunc(iso.Exposes, func(e cover) bool { return !absolute(e.Dir) })
	// A directory inside another covered one is already covered; mounting
	// over it after its parent is covered would fail. Writable covers win
	// over read-only ones on the same directory.
	slices.SortFunc(covers, func(a, b cover) int { return strings.Compare(a.Dir, b.Dir) })
	for _, cv := range covers {
		if n := len(iso.Covers); n > 0 && iso.Covers[n-1].Dir == cv.Dir {
			iso.Covers[n-1].Writable = iso.Covers[n-1].Writable || cv.Writable
			continue
		}
		if slices.ContainsFunc(iso.Covers, func(o cover) bool { return strings.HasPrefix(cv.Dir, o.Dir+"/") }) {
			continue
		}
		iso.Covers = append(iso.Covers, cv)
	}
	return iso
}

func under(dir, parent string) bool { return strings.HasPrefix(dir, parent+"/") }

// lockedFlags are the per-mount flags a user namespace may not clear on a
// mount it inherited; a read-only remount must repeat them (statfs reports
// them with the same bit values as the MS_ flags).
const lockedFlags = unix.MS_NOSUID | unix.MS_NODEV | unix.MS_NOEXEC | unix.MS_NOATIME | unix.MS_NODIRATIME | unix.MS_RELATIME

// apply runs in the mount worker's private mount namespace.
func (iso *isolation) apply() error {
	if iso == nil {
		return nil
	}
	// The directories to bind back are opened before anything covers them.
	type opened struct {
		cover
		fd int
	}
	var exposes []opened
	for _, ex := range iso.Exposes {
		if !slices.ContainsFunc(iso.Covers, func(c cover) bool { return under(ex.Dir, c.Dir) }) {
			continue // not covered: visible as it is
		}
		fd, err := unix.Open(ex.Dir, unix.O_PATH|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
		if errors.Is(err, unix.ENOENT) {
			continue
		}
		if err != nil {
			return fmt.Errorf("mount worker: open %s to bind it back: %w", ex.Dir, err)
		}
		defer unix.Close(fd)
		exposes = append(exposes, opened{ex, fd})
	}
	// The build's own /proc: only the processes of its PID namespace, so
	// it cannot open /proc/PID/root, cwd or fd of service processes.
	if err := unix.Mount("proc", "/proc", "proc", unix.MS_NOSUID|unix.MS_NODEV|unix.MS_NOEXEC, ""); err != nil {
		return fmt.Errorf("mount worker: mount the build's /proc: %w", err)
	}
	var covered []cover
	for _, cv := range iso.Covers {
		if _, err := os.Stat(cv.Dir); errors.Is(err, os.ErrNotExist) {
			continue
		}
		mode := "0755"
		if cv.Dir == "/tmp" {
			mode = "1777"
		}
		if err := unix.Mount("build-snapshotter-cover", cv.Dir, "tmpfs", unix.MS_NOSUID|unix.MS_NODEV, "mode="+mode); err != nil {
			return fmt.Errorf("mount worker: cover %s: %w", cv.Dir, err)
		}
		covered = append(covered, cv)
	}
	for _, ex := range exposes {
		if err := os.MkdirAll(ex.Dir, 0755); err != nil {
			return fmt.Errorf("mount worker: make the mount point %s: %w", ex.Dir, err)
		}
		if err := unix.Mount(fmt.Sprintf("/proc/self/fd/%d", ex.fd), ex.Dir, "", unix.MS_BIND|unix.MS_REC, ""); err != nil {
			return fmt.Errorf("mount worker: bind %s back: %w", ex.Dir, err)
		}
		if !ex.Writable {
			var st unix.Statfs_t
			if err := unix.Statfs(ex.Dir, &st); err != nil {
				return fmt.Errorf("mount worker: statfs %s: %w", ex.Dir, err)
			}
			if err := unix.Mount("", ex.Dir, "", unix.MS_BIND|unix.MS_REMOUNT|unix.MS_RDONLY|uintptr(st.Flags)&lockedFlags, ""); err != nil {
				return fmt.Errorf("mount worker: remount %s read-only: %w", ex.Dir, err)
			}
		}
	}
	for _, cv := range covered {
		if cv.Writable {
			continue
		}
		if err := unix.Mount("", cv.Dir, "", unix.MS_REMOUNT|unix.MS_RDONLY|unix.MS_NOSUID|unix.MS_NODEV, ""); err != nil {
			return fmt.Errorf("mount worker: make the cover of %s read-only: %w", cv.Dir, err)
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

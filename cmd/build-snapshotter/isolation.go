package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strconv"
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
	// Forbidden are the directories a declared mount may not be, lie inside
	// or contain, compared by identity (device and inode), not by path.
	Forbidden []string `json:"forbidden"`
	// MinimalRoot (project builds) replaces the whole tree with a new root:
	// the system directories read-only, a minimal /dev, its own /proc, private
	// /tmp and /run, and the Exposes; Covers are then not used.
	MinimalRoot bool `json:"minimal_root"`
	// ForkDevice (set by the mount worker for a verification folder, never
	// sent): /dev/fuse is bound into the minimal root for the fork's helper,
	// and detached again before the build starts (forkFiles.mount).
	ForkDevice bool `json:"-"`
	// ForkLayers (the same) are the verification folder's layer directories,
	// bound at forkLayerDir/<index> for the helper and detached again.
	ForkLayers []string `json:"-"`
	// ForkBinary (the same) is the fork's binary, bound at forkBinaryPath:
	// the daemon executes it from the minimal root, never from the host
	// tree, whose detached mounts an executable it runs would keep alive.
	ForkBinary string `json:"-"`
}

// forkLayerDir holds the verification folder's layers in the minimal root
// while the fork's helper mounts it (forkFiles.mount).
const (
	forkLayerDir   = "/.overlayfs-pipeline/layers"
	forkBinaryPath = "/.overlayfs-pipeline/fuse-overlayfs"
)

// systemDirs are bound read-only into a minimal root (symlinks, as /bin on
// merged-/usr systems, are recreated as symlinks).
var systemDirs = []string{"/usr", "/etc", "/opt", "/bin", "/sbin", "/lib", "/lib64", "/lib32"}

// devices are bound from the host's /dev into a minimal root.
var devices = []string{"null", "zero", "full", "random", "urandom", "tty"}

type cover struct {
	Dir      string `json:"dir"`
	Writable bool   `json:"writable"`
	// Mount marks a landing.mounts entry: checked by identity against
	// Forbidden when it is opened for the build.
	Mount bool `json:"mount"`
	// Single binds the directory alone (no MS_REC): a mount placed inside it
	// (a worktree's FUSE mount under a cache or the build path) is not
	// carried into the build.
	Single bool `json:"single,omitempty"`
	// Private (a cache volume in a verification folder): the directory is
	// the read-only lower of an overlay whose upper is a private tmpfs of
	// this build, so the build writes to it and nothing reaches the shared
	// directory; the upper goes with the build's mount namespace.
	Private bool `json:"private,omitempty"`
}

// privateUppers is where a verification folder's cache uppers live while
// they are mounted (detached again before the build starts).
const privateUppers = "/.overlayfs-pipeline/cache-uppers"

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
	if c.Projects != "" {
		ro = append(ro, c.Projects)
	}
	if absolute(c.Control) {
		ro = append(ro, filepath.Dir(c.Control))
	}
	iso := &isolation{Network: true}
	// The build's own project is named by the adapter's environment (set by
	// the service from the accepted file: during a first seed there is no
	// record yet).
	current := os.Getenv("OVERLAY_LAND_PROJECT")
	// What no declared mount may be, lie inside or contain: the pipeline's
	// own directories, the kernel and runtime trees, and every other
	// project's claimed directories. A build outside a project (an operator
	// run) does not see any project's claimed directories either.
	iso.Forbidden = append(pipelineDirs(c), "/run", "/proc", "/sys")
	if files, err := filepath.Glob(filepath.Join(c.Projects, "*.claim")); c.Projects != "" && err == nil {
		for _, file := range files {
			name := strings.TrimSuffix(filepath.Base(file), ".claim")
			var entries, dirs []string
			if data, err := os.ReadFile(file); err == nil && json.Unmarshal(data, &entries) == nil {
				// A worktree claim is a root and a name pattern, not a
				// directory to cover: no build mounts that root, and an
				// operator's run keeps it (the worktrees are client mounts).
				for _, entry := range entries {
					if _, root, ok := parseWorktreeClaim(entry); ok {
						if name != current {
							iso.Forbidden = append(iso.Forbidden, root)
						}
					} else {
						dirs = append(dirs, entry)
					}
				}
				if name != current {
					iso.Forbidden = append(iso.Forbidden, dirs...)
				}
				if current == "" {
					ro = append(ro, dirs...)
				}
			}
		}
	}
	var covers []cover
	for _, dir := range ro {
		covers = append(covers, cover{Dir: dir})
	}
	if current != "" {
		// A project build gets a minimal root, with or without network:
		// nothing of the host but the system directories, its own view,
		// build path, caches, repository, mirrors and declared mounts.
		iso.MinimalRoot = true
		iso.Network = os.Getenv("OVERLAY_LAND_NETWORK") == "true"
		iso.Exposes = append(iso.Exposes, cover{Dir: os.Getenv("OVERLAY_LAND_REPO")}, cover{Dir: os.Getenv("OVERLAY_LAND_MODULES")},
			cover{Dir: c.View, Writable: true}, cover{Dir: os.Getenv("OVERLAY_LAND_PATH"), Writable: true, Single: true})
		// An exec -commit request's own private directory (its candidate's
		// repository and mirrors), read-only, to its own build only.
		if dir := os.Getenv("OVERLAY_LAND_EXEC_DIR"); dir != "" {
			iso.Exposes = append(iso.Exposes, cover{Dir: dir, Single: true})
		}
		// A verification folder (verify, exec) gets each cache volume as a
		// read-only lower with a private upper (design C6, A8): the build
		// writes its caches as usual and reads its own writes back, and nothing that code in
		// a verification writes (the candidate's build, the client's exec
		// command) reaches the shared directory a later verdict reads. Only
		// the seed (`up`) writes the shared cache volumes.
		private := os.Getenv("OVERLAY_LAND_CACHES_PRIVATE") == "1"
		for _, dir := range filepath.SplitList(os.Getenv("OVERLAY_LAND_CACHES")) {
			// Test builds only: the harness's I/O volume stays shared.
			shared := !private || testHooksBuilt && dir == os.Getenv("OVERLAY_LAND_TEST_IO")
			iso.Exposes = append(iso.Exposes, cover{Dir: dir, Writable: shared, Single: true, Private: !shared})
		}
		for _, dir := range filepath.SplitList(os.Getenv("OVERLAY_LAND_MOUNTS")) {
			iso.Exposes = append(iso.Exposes, cover{Dir: dir, Mount: true})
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

// coverSubmounts mounts an empty read-only tmpfs over every mount below dir
// (deepest first is not needed: a cover hides everything beneath it).
func coverSubmounts(dir string) error {
	data, err := os.ReadFile("/proc/self/mountinfo")
	if err != nil {
		return err
	}
	var below []string
	for _, line := range strings.Split(string(data), "\n") {
		fields := strings.Fields(line)
		if len(fields) > 4 && under(fields[4], dir) {
			below = append(below, fields[4])
		}
	}
	slices.Sort(below)
	var covered []string
	for _, mp := range below {
		if slices.ContainsFunc(covered, func(c string) bool { return mp == c || under(mp, c) }) {
			continue
		}
		if err := unix.Mount("build-snapshotter-cover", mp, "tmpfs", unix.MS_RDONLY|unix.MS_NOSUID|unix.MS_NODEV, "mode=0555"); err != nil {
			return fmt.Errorf("cover %s: %w", mp, err)
		}
		covered = append(covered, mp)
	}
	return nil
}

// workerBinary is where a minimal root holds the mount worker's binary.
const workerBinary = "/.overlayfs-pipeline/build-snapshotter"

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
	if iso.MinimalRoot {
		return iso.pivot()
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

// resolverDirs are the host directories under /run a network build gets for
// name resolution: exactly /run/systemd/resolve. The target of
// /etc/resolv.conf (TARGET, possibly relative) is never followed and widens
// nothing: a target elsewhere under /run/systemd (whose other entries are
// io.systemd.Manager, notify and credentials sockets) or outside it is not
// exposed; only a target inside /run/systemd/resolve resolves in the build.
func resolverDirs(target string) []string {
	_ = target
	return []string{"/run/systemd/resolve"}
}

// pivot builds the minimal root of a project build and makes it the root of
// this mount namespace; the old root is detached. Every source is opened
// (O_PATH) before the new root's tmpfs exists, then bound from
// /proc/self/fd.
func (iso *isolation) pivot() error {
	type source struct {
		cover
		fd      int
		link    string
		isFile  bool
		missing bool
	}
	open := func(path string, file bool) (int, error) {
		flags := unix.O_PATH | unix.O_CLOEXEC
		if !file {
			flags |= unix.O_DIRECTORY
		}
		return unix.Open(path, flags, 0)
	}
	var sources []source
	add := func(c cover, file bool) error {
		if target, err := os.Readlink(c.Dir); err == nil && !file {
			sources = append(sources, source{cover: c, link: target})
			return nil
		}
		fd, err := open(c.Dir, file)
		if errors.Is(err, unix.ENOENT) {
			return nil
		}
		if err != nil {
			return fmt.Errorf("mount worker: open %s for the build's root: %w", c.Dir, err)
		}
		sources = append(sources, source{cover: c, fd: fd, isFile: file})
		return nil
	}
	for _, dir := range systemDirs {
		if err := add(cover{Dir: dir}, false); err != nil {
			return err
		}
	}
	for _, ex := range iso.Exposes {
		fd, err := openNoSymlinks(ex.Dir)
		if errors.Is(err, unix.ENOENT) {
			continue
		}
		if err != nil {
			return fmt.Errorf("mount worker: %s for the build: %w", ex.Dir, err)
		}
		if ex.Mount {
			if err := checkMountIdentity(fd, ex.Dir, iso.Forbidden); err != nil {
				unix.Close(fd)
				return fmt.Errorf("mount worker: %w", err)
			}
		}
		sources = append(sources, source{cover: ex, fd: fd})
	}
	devs := devices
	if iso.ForkDevice {
		devs = append(slices.Clone(devices), "fuse")
	}
	for _, dev := range devs {
		if err := add(cover{Dir: "/dev/" + dev, Writable: true}, true); err != nil {
			return err
		}
	}
	// Name resolution with the host network: the host's /etc/resolv.conf is
	// commonly a symlink into /run/systemd/resolve, and nss `resolve` talks
	// to systemd-resolved through its socket there; the build's /run is
	// private, so exactly that directory is bound read-only, whatever
	// resolv.conf points to (resolverDirs). Without the network, nothing of
	// the host's /run.
	if iso.Network {
		target, _ := os.Readlink("/etc/resolv.conf")
		dirs := resolverDirs(target)
		for _, dir := range dirs {
			fd, err := openNoSymlinks(dir)
			if errors.Is(err, unix.ENOENT) {
				continue
			}
			if err != nil {
				return fmt.Errorf("mount worker: %s for name resolution: %w", dir, err)
			}
			sources = append(sources, source{cover: cover{Dir: dir}, fd: fd})
		}
	}
	var layers []int
	for _, dir := range iso.ForkLayers {
		fd, err := open(dir, false)
		if err != nil {
			return fmt.Errorf("mount worker: open the layer %s: %w", dir, err)
		}
		layers = append(layers, fd)
	}
	forkBinary := -1
	if iso.ForkBinary != "" {
		var err error
		if forkBinary, err = open(iso.ForkBinary, true); err != nil {
			return fmt.Errorf("mount worker: open the fork %s: %w", iso.ForkBinary, err)
		}
		layers = append(layers, forkBinary) // closed with them
	}
	defer func() {
		for _, fd := range layers {
			unix.Close(fd)
		}
	}()
	defer func() {
		for _, src := range sources {
			if src.link == "" {
				unix.Close(src.fd)
			}
		}
	}()
	// The new root lives on a tmpfs mounted over /tmp of this namespace
	// (every source is already open).
	const newRoot = "/tmp"
	if err := unix.Mount("build-snapshotter-root", newRoot, "tmpfs", unix.MS_NOSUID|unix.MS_NODEV, "mode=0755"); err != nil {
		return fmt.Errorf("mount worker: new root: %w", err)
	}
	at := func(path string) string { return filepath.Join(newRoot, path) }
	// Private /tmp, /run and /dev/shm first: a source under one of them (a view
	// under /dev/shm) is bound into it, not covered by it.
	for _, dir := range []struct{ path, mode string }{{"/tmp", "1777"}, {"/run", "0755"}, {"/dev/shm", "1777"}} {
		if err := os.MkdirAll(at(dir.path), 0755); err != nil {
			return err
		}
		if err := unix.Mount("build-snapshotter-private", at(dir.path), "tmpfs", unix.MS_NOSUID|unix.MS_NODEV, "mode="+dir.mode); err != nil {
			return fmt.Errorf("mount worker: private %s: %w", dir.path, err)
		}
	}
	uppers := 0
	for _, src := range sources {
		target := at(src.Dir)
		if err := os.MkdirAll(filepath.Dir(target), 0755); err != nil {
			return err
		}
		if src.link != "" {
			if err := os.Symlink(src.link, target); err != nil {
				return fmt.Errorf("mount worker: link %s: %w", src.Dir, err)
			}
			continue
		}
		if src.isFile {
			if err := os.WriteFile(target, nil, 0666); err != nil {
				return err
			}
		} else if err := os.MkdirAll(target, 0755); err != nil {
			return err
		}
		if src.Private {
			err := privateOverlay(src.fd, target, at(privateUppers), &uppers)
			if err == nil {
				continue
			}
			if !errors.Is(err, unix.EINVAL) {
				return fmt.Errorf("mount worker: private overlay of %s: %w", src.Dir, err)
			}
			// A mount below the cache directory that came from the host is
			// locked in this namespace, and overlayfs refuses a lower with
			// locked mounts below it (EINVAL, measured with a FUSE mount
			// under a cache: exec_commit_cache_mounts). The cache is then
			// bound read-only with those mounts covered, never shared
			// writable: the build's writes to it fail.
			fmt.Fprintf(os.Stderr, "mount worker: cache volume %s has a mount below it, so it cannot have a private upper; bound read-only\n", src.Dir)
			src.Writable = false
		}
		// A declared mount is bound alone (no MS_REC): a mount placed inside
		// it later is not carried into the build.
		flags := uintptr(unix.MS_BIND | unix.MS_REC)
		if src.Mount || src.Single {
			flags = unix.MS_BIND
		}
		err := unix.Mount(fmt.Sprintf("/proc/self/fd/%d", src.fd), target, "", flags, "")
		if errors.Is(err, unix.EINVAL) && src.Single {
			// Mounts under it are locked (they came from the host): the
			// kernel refuses to bind it alone. Bind it with them and cover
			// each with an empty read-only tmpfs, which the build cannot
			// remove (it is locked in the build's own namespace).
			if err = unix.Mount(fmt.Sprintf("/proc/self/fd/%d", src.fd), target, "", unix.MS_BIND|unix.MS_REC, ""); err == nil {
				err = coverSubmounts(target)
			}
		}
		if err != nil {
			return fmt.Errorf("mount worker: bind %s into the build's root: %w", src.Dir, err)
		}
		if !src.Writable {
			var st unix.Statfs_t
			if err := unix.Statfs(target, &st); err != nil {
				return err
			}
			if err := unix.Mount("", target, "", unix.MS_BIND|unix.MS_REMOUNT|unix.MS_RDONLY|uintptr(st.Flags)&lockedFlags, ""); err != nil {
				return fmt.Errorf("mount worker: remount %s read-only: %w", src.Dir, err)
			}
		}
	}
	if uppers > 0 {
		// The overlays hold their uppers; the build never sees the tmpfs.
		if err := unix.Unmount(at(privateUppers), unix.MNT_DETACH); err != nil {
			return fmt.Errorf("mount worker: detach the cache uppers: %w", err)
		}
	}
	if forkBinary >= 0 {
		layers = layers[:len(layers)-1]
		if err := os.MkdirAll(at(filepath.Dir(forkBinaryPath)), 0755); err != nil {
			return err
		}
		if err := os.WriteFile(at(forkBinaryPath), nil, 0555); err != nil {
			return err
		}
		if err := unix.Mount(fmt.Sprintf("/proc/self/fd/%d", forkBinary), at(forkBinaryPath), "", unix.MS_BIND, ""); err != nil {
			return fmt.Errorf("mount worker: bind the fork %s: %w", iso.ForkBinary, err)
		}
		defer unix.Close(forkBinary)
	}
	for i, fd := range layers {
		target := at(fmt.Sprintf("%s/%d", forkLayerDir, i))
		if err := os.MkdirAll(target, 0700); err != nil {
			return err
		}
		if err := unix.Mount(fmt.Sprintf("/proc/self/fd/%d", fd), target, "", unix.MS_BIND, ""); err != nil {
			return fmt.Errorf("mount worker: bind the layer %s for the verification folder: %w", iso.ForkLayers[i], err)
		}
	}
	// A /dev/pts of its own and the usual links.
	if err := os.MkdirAll(at("/dev/pts"), 0755); err != nil {
		return err
	}
	if err := unix.Mount("devpts", at("/dev/pts"), "devpts", unix.MS_NOSUID|unix.MS_NOEXEC, "newinstance,ptmxmode=0666,mode=0620"); err == nil {
		_ = os.Symlink("pts/ptmx", at("/dev/ptmx"))
	}
	for link, target := range map[string]string{"/dev/fd": "/proc/self/fd", "/dev/stdin": "/proc/self/fd/0", "/dev/stdout": "/proc/self/fd/1", "/dev/stderr": "/proc/self/fd/2"} {
		_ = os.Symlink(target, at(link))
	}
	if err := os.MkdirAll(at("/proc"), 0555); err != nil {
		return err
	}
	if err := unix.Mount("proc", at("/proc"), "proc", unix.MS_NOSUID|unix.MS_NODEV|unix.MS_NOEXEC, ""); err != nil {
		return fmt.Errorf("mount worker: mount the build's /proc: %w", err)
	}
	// The worker's own binary, bound read-only into the new root: after the
	// build starts, the worker re-executes it from there (mount-worker-wait)
	// so that nothing it runs is a file of the detached host tree, which a
	// running executable or an open file would keep alive with every host
	// mount below it (leaveOldNamespace).
	if err := os.MkdirAll(at(filepath.Dir(workerBinary)), 0755); err != nil {
		return err
	}
	if err := os.WriteFile(at(workerBinary), nil, 0555); err != nil {
		return err
	}
	if err := unix.Mount("/proc/self/exe", at(workerBinary), "", unix.MS_BIND, ""); err != nil {
		return fmt.Errorf("mount worker: bind its binary into the build's root: %w", err)
	}
	if err := unix.Mount("", at(workerBinary), "", unix.MS_BIND|unix.MS_REMOUNT|unix.MS_RDONLY|unix.MS_NOSUID|unix.MS_NODEV, ""); err != nil {
		return fmt.Errorf("mount worker: remount its binary read-only: %w", err)
	}
	// Into the new root; the old one is detached.
	if err := os.MkdirAll(at("/.oldroot"), 0700); err != nil {
		return err
	}
	if err := unix.PivotRoot(newRoot, at("/.oldroot")); err != nil {
		return fmt.Errorf("mount worker: pivot_root: %w", err)
	}
	if err := unix.Chdir("/"); err != nil {
		return err
	}
	if err := unix.Unmount("/.oldroot", unix.MNT_DETACH); err != nil {
		return fmt.Errorf("mount worker: detach the old root: %w", err)
	}
	_ = os.Remove("/.oldroot")
	// The root itself is read-only: mount points created for the binds
	// (/var/lib/<service>/projects/...) must not become writable look-alikes of
	// host paths.
	if err := unix.Mount("", "/", "", unix.MS_REMOUNT|unix.MS_RDONLY|unix.MS_NOSUID|unix.MS_NODEV, ""); err != nil {
		return fmt.Errorf("mount worker: make the build's root read-only: %w", err)
	}
	return nil
}

// openNoSymlinks opens a directory (O_PATH) refusing a symbolic link in any
// component of its path.
func openNoSymlinks(dir string) (int, error) {
	fd, err := unix.Openat2(unix.AT_FDCWD, dir, &unix.OpenHow{Flags: unix.O_PATH | unix.O_DIRECTORY | unix.O_CLOEXEC, Resolve: unix.RESOLVE_NO_SYMLINKS})
	if errors.Is(err, unix.ELOOP) {
		return -1, fmt.Errorf("%s runs through a symlink; symlinks are refused in declared paths: %w", dir, err)
	}
	return fd, err
}

type fileID struct{ dev, ino uint64 }

// chain returns the identities of the directory open as fd and of all its
// ancestors up to the root.
func chain(fd int) ([]fileID, error) {
	var ids []fileID
	cur, err := unix.Dup(fd)
	if err != nil {
		return nil, err
	}
	for {
		var st unix.Stat_t
		if err := unix.Fstat(cur, &st); err != nil {
			unix.Close(cur)
			return nil, err
		}
		id := fileID{st.Dev, st.Ino}
		if len(ids) > 0 && ids[len(ids)-1] == id {
			unix.Close(cur)
			return ids, nil
		}
		ids = append(ids, id)
		parent, err := unix.Openat(cur, "..", unix.O_PATH|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
		unix.Close(cur)
		if err != nil {
			return nil, err
		}
		cur = parent
	}
}

// checkMountIdentity refuses a declared mount (open as fd) that is, lies
// inside or contains any forbidden directory, comparing device and inode
// numbers along both ancestor chains: a bind mount or a renamed path cannot
// disguise it.
func checkMountIdentity(fd int, dir string, forbidden []string) error {
	mine, err := chain(fd)
	if err != nil {
		return fmt.Errorf("landing.mounts %s: %w", dir, err)
	}
	// /dev may not be mounted or contained (device nodes); directories under
	// it (/dev/shm) are as allowed as allowed_mounts says.
	for _, f := range append(slices.Clone(forbidden), "/dev") {
		ffd, err := unix.Open(f, unix.O_PATH|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
		if err != nil {
			continue // absent: nothing to protect
		}
		theirs, err := chain(ffd)
		unix.Close(ffd)
		if err != nil {
			return fmt.Errorf("landing.mounts %s: %w", dir, err)
		}
		if f == "/dev" && mine[0] == theirs[0] || f != "/dev" && slices.Contains(mine, theirs[0]) {
			return fmt.Errorf("landing.mounts %s is or lies inside %s, which no build may see", dir, f)
		}
		if slices.Contains(theirs, mine[0]) {
			return fmt.Errorf("landing.mounts %s contains %s, which no build may see", dir, f)
		}
	}
	return nil
}

// rootOnly refuses a directory unless it and every ancestor is a real
// directory (no symlink) owned by root and writable by no one else: then only
// the operator can place, rename or replace anything there, and nothing the
// pipeline must hide can be moved inside it later.
//
// It must run outside a request's user namespace (in the daemon): inside,
// root and every other unmapped owner appear as the same overflow uid.
func rootOnly(dir string) error {
	if !absolute(dir) && dir != "/" {
		return fmt.Errorf("%s is not an absolute canonical path", dir)
	}
	path := "/"
	parts := strings.Split(strings.TrimPrefix(dir, "/"), "/")
	if dir == "/" {
		parts = nil
	}
	for i := 0; ; i++ {
		var st unix.Stat_t
		if err := unix.Lstat(path, &st); err != nil {
			return fmt.Errorf("%s: %w", path, err)
		}
		switch {
		case st.Mode&unix.S_IFMT != unix.S_IFDIR:
			return fmt.Errorf("%s is not a directory (a symlink?); only root may place material there", path)
		case st.Uid != 0:
			return fmt.Errorf("%s belongs to uid %d; only root may place material there", path, st.Uid)
		case st.Mode&0o022 != 0:
			return fmt.Errorf("%s is writable by group or others (mode %o); only root may place material there", path, st.Mode&0o7777)
		}
		if i == len(parts) {
			return nil
		}
		path = filepath.Join(path, parts[i])
	}
}

// privateOverlay mounts at TARGET an overlay whose lower is the directory
// open as FD and whose upper and workdir are new directories on the build's
// private tmpfs at privateUppers (mounted at the first call; *N counts).
// The tmpfs is charged to the build's own memory cgroup and goes with the
// build's mount namespace. A mount below the lower directory is not part of
// the overlay (an overlay layer does not cross mounts), as a bind without
// MS_REC.
func privateOverlay(fd int, target, root string, n *int) error {
	if *n == 0 {
		if err := os.MkdirAll(root, 0700); err != nil {
			return err
		}
		if err := unix.Mount("build-snapshotter-cache-uppers", root, "tmpfs", unix.MS_NOSUID|unix.MS_NODEV, "mode=0700"); err != nil {
			return err
		}
	}
	up, work := filepath.Join(root, strconv.Itoa(*n), "up"), filepath.Join(root, strconv.Itoa(*n), "work")
	*n++
	for _, dir := range []string{up, work} {
		if err := os.MkdirAll(dir, 0700); err != nil {
			return err
		}
	}
	// The overlay's root shows the upper's mode: the shared directory's.
	var st unix.Stat_t
	if err := unix.Fstat(fd, &st); err != nil {
		return err
	}
	if err := os.Chmod(up, os.FileMode(st.Mode&0o7777)); err != nil {
		return err
	}
	if err := os.MkdirAll(target, 0755); err != nil {
		return err
	}
	opts := fmt.Sprintf("lowerdir=/proc/self/fd/%d,upperdir=%s,workdir=%s,userxattr", fd, up, work)
	return unix.Mount("build-snapshotter-cache", target, "overlay", unix.MS_NOSUID|unix.MS_NODEV, opts)
}

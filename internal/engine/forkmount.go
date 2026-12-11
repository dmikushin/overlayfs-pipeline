package engine

// Verification folders (design/one-folder.md section 3, slice S4; A8).
//
// Every layered view the engine mounts for a build (verify, exec, a seed on a
// parent), for a checkpoint copy and for an archive is mounted by the fork of
// fuse-overlayfs, the program that mounts the agents' folders: one folder
// type. A verification folder is that mount with the service as its owner:
// lowers are the generation's snapshot chain, the upper is the containerd
// active snapshot the candidate's tree and the verify outputs are written to,
// so its verdict commits (or its rejection removes) exactly what today's
// kernel overlay did. The mount worker starts the fork inside the build's
// user, mount and PID namespaces (root mapped to the service uid): the daemon
// dies with the namespace's init, so a killed verification leaves no daemon
// and no mount; the active snapshot goes by the build's own removal or, if
// the build was killed outright, by the next sweep once its lease is free
// (the same path as before).
//
// No upper cap (max_upper_bytes): the per-job cgroup limit is the
// enforcement (C8). No squash, allow_other or lockfile: the only user is the
// build in the same namespace, and the upper is the active snapshot's,
// private to this build.
//
// Layer format, measured on this host (kernel 7.2, scratch exp1): the fork
// in a user namespace writes whiteouts as 0/0 character devices and opaque
// directories as user.overlay.opaque, which a kernel overlay with userxattr
// reads correctly; layers written before (by the kernel) read correctly
// through the fork (reviewer A).

import (
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strings"
	"syscall"

	"github.com/containerd/containerd/v2/core/mount"
	"golang.org/x/sys/unix"
)

// forkMountType marks a mount the mount worker makes by running the fork:
// Source is the fork's binary, Options its -o options.
const forkMountType = "fuse-overlayfs-fork"

// forkMounts turns the snapshotter's kernel overlay mounts into mounts of the
// fork; bind mounts (a snapshot without a parent) stay as they are.
func (c *Config) forkMounts(mounts []mount.Mount) ([]mount.Mount, error) {
	out := make([]mount.Mount, 0, len(mounts))
	for _, m := range mounts {
		if m.Type != "overlay" {
			out = append(out, m)
			continue
		}
		fov, err := c.fuseBinary()
		if err != nil {
			return nil, err
		}
		var opts []string
		for _, opt := range m.Options {
			for _, key := range []string{"lowerdir=", "upperdir=", "workdir="} {
				if strings.HasPrefix(opt, key) {
					opts = append(opts, opt)
				}
			}
		}
		if !slices.ContainsFunc(opts, func(o string) bool { return strings.HasPrefix(o, "lowerdir=") }) {
			return nil, fmt.Errorf("verification folder: an overlay mount without lowerdir (%v)", m.Options)
		}
		// verify_cost: the fork's profile for a build's view (timeout=60,
		// writeback=0, no passthrough; fork commit 6fcb11d, measured in
		// slices/fork-cost). Agent folders keep the fork's defaults.
		opts = append(opts, "verify_cost")
		out = append(out, mount.Mount{Type: forkMountType, Source: fov, Options: opts})
	}
	return out, nil
}

// mountFork runs the fork, which mounts at TARGET and daemonizes once the
// mount is usable; its exit status is the mount's.
func mountFork(m mount.Mount, target string) error {
	cmd := sessionCommand(m.Source, "-o", strings.Join(m.Options, ","), target)
	cmd.Stdout, cmd.Stderr = os.Stderr, os.Stderr
	cmd.Dir = "/"
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("mount worker: the fork %s did not mount the verification folder at %s: %w", m.Source, target, err)
	}
	return nil
}

// forkFiles is what a project build's verification folder needs once the
// mount worker has pivoted into the build's minimal root, opened before the
// host tree goes: /dev/fuse, the fork's binary and the layer directories are
// bound into the minimal root for the helper (isolation.ForkDevice,
// ForkBinary, ForkLayers) and detached once it has mounted.
//
// Why after the pivot, from a new namespace: the fork's daemon lives as long
// as the build. Started in the worker's first mount namespace, it kept that
// namespace, and with it the detached host tree (its mounts are locked), alive
// until the build ended, so a host FUSE mount unmounted meanwhile kept its
// daemon (integration scenario build_releases_host_unmounts failed: measured
// with the fork mounted before the pivot). The helper's namespace is a copy
// of the minimal root only, made after the old root was detached.
//
// Why /dev/fuse and the layers are bound by the pivot and not passed as
// descriptors: a bind from /proc/self/fd/N of a file of the detached tree
// fails with EINVAL in the helper's namespace (measured: "fork-mount-helper:
// bind /dev/fuse: invalid argument"), and the fork resolves every layer with
// realpath(3), which turns /proc/self/fd/N into an unreachable path
// (measured: "failed to load upper layer /proc/self/fd/5: No such file or
// directory").
type forkFiles struct {
	bin     string
	layers  []string // bound at forkLayerDir/<index> by the pivot
	options []string // the fork's options, naming forkLayerDir/<index>
}

func openForkFiles(m mount.Mount) (*forkFiles, error) {
	f := &forkFiles{bin: m.Source}
	// The upper and the workdir are bound as their common parent (the
	// active snapshot's directory): the fork renames between them, which
	// across two bind mounts fails with EXDEV (measured: "cannot open
	// '.git/FETCH_HEAD': Invalid cross-device link").
	bound := map[string]int{}
	bind := func(dir string) int {
		if i, ok := bound[dir]; ok {
			return i
		}
		bound[dir] = len(f.layers)
		f.layers = append(f.layers, dir)
		return bound[dir]
	}
	for _, opt := range m.Options {
		key, value, _ := strings.Cut(opt, "=")
		if key != "lowerdir" && key != "upperdir" && key != "workdir" {
			f.options = append(f.options, opt) // a flag (verify_cost): no path to bind
			continue
		}
		var paths []string
		for _, dir := range strings.Split(value, ":") {
			if key == "lowerdir" {
				paths = append(paths, fmt.Sprintf("%s/%d", forkLayerDir, bind(dir)))
			} else {
				paths = append(paths, fmt.Sprintf("%s/%d/%s", forkLayerDir, bind(filepath.Dir(dir)), filepath.Base(dir)))
			}
		}
		f.options = append(f.options, key+"="+strings.Join(paths, ":"))
	}
	return f, nil
}

// mount runs in the worker's namespace after the pivot: TARGET (the build's
// view, bound into the minimal root) becomes a shared mount, so the fork's
// mount made in the helper's namespace (a peer) appears here too. Then
// /dev/fuse and the layers leave the minimal root again: the build's
// namespace, copied later, never has them.
func (f *forkFiles) mount(target string) error {
	if err := unix.Mount("", target, "", unix.MS_SHARED, ""); err != nil {
		return fmt.Errorf("mount worker: make %s shared for the verification folder: %w", target, err)
	}
	cmd := exec.Command(workerBinary, "fork-mount-helper", target, strings.Join(f.options, ","))
	cmd.SysProcAttr = &syscall.SysProcAttr{Cloneflags: syscall.CLONE_NEWNS, Setsid: true}
	cmd.Stdout, cmd.Stderr, cmd.Dir = os.Stderr, os.Stderr, "/"
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("mount worker: the fork did not mount the verification folder at %s: %w", target, err)
	}
	// The mount worker (the PID namespace's init) killed with the daemon
	// serving: the namespace and the daemon go with it.
	killPoint("vfolder-mounted")
	// Back to private: nothing the build mounts there propagates further.
	if err := unix.Mount("", target, "", unix.MS_PRIVATE, ""); err != nil {
		return fmt.Errorf("mount worker: make %s private again: %w", target, err)
	}
	detach := []string{"/dev/fuse", forkBinaryPath}
	for i := range f.layers {
		detach = append(detach, fmt.Sprintf("%s/%d", forkLayerDir, i))
	}
	for _, dir := range detach {
		if err := unix.Unmount(dir, unix.MNT_DETACH); err != nil {
			return fmt.Errorf("mount worker: detach %s from the build's root: %w", dir, err)
		}
	}
	var st unix.Statfs_t
	if err := unix.Statfs(target, &st); err != nil || st.Type != unix.FUSE_SUPER_MAGIC {
		return fmt.Errorf("mount worker: %s is not the fork's mount after the helper (statfs type %#x, %v)", target, st.Type, err)
	}
	return nil
}

// forkMountHelper is `fork-mount-helper TARGET OPTIONS`, in a mount namespace
// of its own copied from the build's minimal root: it executes the fork
// (bound at forkBinaryPath), which mounts at TARGET (shared with the worker) and daemonizes.
func forkMountHelper(args []string) error {
	if len(args) != 2 {
		return usageError{errors.New("fork-mount-helper TARGET OPTIONS")}
	}
	argv := []string{"fuse-overlayfs", "-o", args[1], args[0]}
	return fmt.Errorf("fork-mount-helper: exec the fork: %w", unix.Exec(forkBinaryPath, argv, os.Environ()))
}

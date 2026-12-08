package main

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
	"fmt"
	"os"
	"os/exec"
	"slices"
	"strings"

	"github.com/containerd/containerd/v2/core/mount"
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
		out = append(out, mount.Mount{Type: forkMountType, Source: fov, Options: opts})
	}
	return out, nil
}

// mountFork runs the fork, which mounts at TARGET and daemonizes once the
// mount is usable; its exit status is the mount's.
func mountFork(m mount.Mount, target string) error {
	cmd := exec.Command(m.Source, "-o", strings.Join(m.Options, ","), target)
	cmd.Stdout, cmd.Stderr = os.Stderr, os.Stderr
	cmd.Dir = "/"
	if err := cmd.Run(); err != nil {
		return fmt.Errorf("mount worker: the fork %s did not mount the verification folder at %s: %w", m.Source, target, err)
	}
	return nil
}

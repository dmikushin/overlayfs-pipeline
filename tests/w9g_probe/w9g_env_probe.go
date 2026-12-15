//go:build testhooks

package engine

// W9G probe: the host paths of the sampler and of setupJobCgroups read a tree
// root when W9G_ROOT names one, so Go's own startSpaceLoop can run on a
// fixture host. Every call site in spaceloop.go and jobcgroup.go is the
// engine's own line with this one call in place of the path literal:
//
//	probePath("/proc/self/cgroup")            -> <root>/proc/self/cgroup
//	probePath("/sys/fs/cgroup/x/cgroup.controllers")
//	                                          -> <root>/sys/fs/cgroup/x/cgroup.controllers
//	probePath("/etc/fuse.conf")               -> <root>/etc/fuse.conf
//
// The literal is joined as written: a path the engine already carries
// (/sys/fs/cgroup/... from selfCgroup) is rootless, and the run mounts that
// tree under the root itself, so the same file is read either way.

import (
	"os"
	"path/filepath"
	"strings"
)

var probeRoot = strings.TrimSuffix(os.Getenv("W9G_ROOT"), "/")

func probePath(path string) string {
	if probeRoot == "" {
		return path
	}
	return filepath.Join(probeRoot, path)
}

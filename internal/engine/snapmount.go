package engine

import (
	"fmt"
	"slices"
	"strings"

	"golang.org/x/sys/unix"
)

// mountAll performs the mounts a snapshot returns. The engine mounts one at
// a time (main.go mounted); bind and overlay are the only types the store
// produces. A read-only bind is a remount: the kernel ignores MS_RDONLY on
// the first bind.
func mountAll(mounts []Mount, target string) error {
	for _, m := range mounts {
		if err := mountOne(m, target); err != nil {
			return err
		}
	}
	return nil
}

func mountOne(m Mount, target string) error {
	switch m.Type {
	case "bind":
		flags := uintptr(unix.MS_BIND)
		if slices.Contains(m.Options, "rbind") {
			flags |= unix.MS_REC
		}
		// The first bind ignores MS_RDONLY. A later remount applies it, and
		// inside the build's user namespace that remount is refused (EPERM)
		// unless it repeats the parent mount's locked flags. Measured:
		// archive of a one-layer view, "mount bind ... read-only ... operation
		// not permitted".
		if err := unix.Mount(m.Source, target, "bind", flags, ""); err != nil {
			return fmt.Errorf("mount bind %s at %s: %w", m.Source, target, err)
		}
		if slices.Contains(m.Options, "ro") {
			extra := 0
			if inUserNS() {
				var err error
				extra, err = unprivMountFlags(target)
				if err != nil {
					return err
				}
			}
			if err := unix.Mount("", target, "", flags|unix.MS_RDONLY|unix.MS_REMOUNT|uintptr(extra), ""); err != nil {
				return fmt.Errorf("mount bind %s read-only at %s: %w", m.Source, target, err)
			}
		}
		return nil
	case "overlay":
		if err := unix.Mount(m.Source, target, "overlay", 0, strings.Join(m.Options, ",")); err != nil {
			return fmt.Errorf("mount overlay at %s: %w", target, err)
		}
		return nil
	default:
		return fmt.Errorf("mount: type %q is not a snapshot mount", m.Type)
	}
}

// unprivMountFlags is the subset of flags the kernel locks on a mount made
// from a user namespace. A read-only remount must repeat them or it fails
// with EPERM.
func unprivMountFlags(path string) (int, error) {
	var st unix.Statfs_t
	if err := unix.Statfs(path, &st); err != nil {
		return 0, fmt.Errorf("mount: statfs %s: %w", path, err)
	}
	locked := []int{
		unix.MS_RDONLY,
		unix.MS_NODEV,
		unix.MS_NOEXEC,
		unix.MS_NOSUID,
		unix.MS_NOATIME,
		unix.MS_RELATIME,
		unix.MS_NODIRATIME,
	}
	var flags int
	for _, flag := range locked {
		if int(st.Flags)&flag == flag {
			flags |= flag
		}
	}
	return flags, nil
}

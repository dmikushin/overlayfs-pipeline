package main

import (
	"context"
	"errors"
	"fmt"
	"os"
	"slices"
	"strconv"
	"strings"
	"unsafe"

	"github.com/containerd/containerd/v2/core/snapshots"
	"github.com/containerd/errdefs"
	"golang.org/x/sys/unix"
)

// headroom is one observation of the space available to the backend.
type headroom struct {
	FsAvail      uint64 // statfs f_bavail * f_bsize on the backend filesystem
	QuotaChecked bool
	QuotaLimit   uint64 // bytes; 0 = no limit
	QuotaUsed    uint64
	BackendBytes uint64 // sum of snapshot usage; only when max_backend_bytes > 0
	BackendKnown bool
}

// available is the smaller of filesystem space and remaining user quota.
func (h headroom) available() uint64 {
	avail := h.FsAvail
	if h.QuotaChecked && h.QuotaLimit != 0 {
		left := uint64(0)
		if h.QuotaLimit > h.QuotaUsed {
			left = h.QuotaLimit - h.QuotaUsed
		}
		avail = min(avail, left)
	}
	return avail
}

// shortfall returns why the observation does not satisfy the config, naming
// the failing check, or "" when it does. extra is space needed on top of
// min_free_bytes (e.g. a checkpoint copy).
func (h headroom) shortfall(cfg *Config, extra uint64) string {
	need := cfg.MinFreeBytes + extra
	var reasons []string
	if h.FsAvail < need {
		reasons = append(reasons, fmt.Sprintf("filesystem of %s has %d bytes available, need %d", cfg.Root, h.FsAvail, need))
	}
	if h.QuotaChecked && h.QuotaLimit != 0 && h.available() < need {
		reasons = append(reasons, fmt.Sprintf("user quota has %d of %d bytes left, need %d", h.available(), h.QuotaLimit, need))
	}
	if cfg.MaxBackendBytes != 0 && h.BackendKnown && h.BackendBytes+extra > cfg.MaxBackendBytes {
		reasons = append(reasons, fmt.Sprintf("backend holds %d bytes (+%d needed), cap max_backend_bytes=%d", h.BackendBytes, extra, cfg.MaxBackendBytes))
	}
	return strings.Join(reasons, "; ")
}

// measure observes the backend's space. Any check that is configured but
// cannot be read fails closed with an error naming the check.
func measure(ctx context.Context, cfg *Config, sn snapshots.Snapshotter) (headroom, error) {
	var h headroom
	fs, err := boundedStatfs(cfg, cfg.Root)
	if err != nil {
		return h, fmt.Errorf("space check: statfs %s: %w", cfg.Root, err)
	}
	h.FsAvail = fs.Bavail * uint64(fs.Bsize)
	check := cfg.UserQuota == "required"
	if cfg.UserQuota == "auto" {
		enabled, err := boundedFS("read mount options of "+cfg.Root, cfg.fsTimeout(), func() (bool, error) { return mountHasQuota(cfg.Root) })
		if err != nil {
			return h, fmt.Errorf("space check: inspect mount options of %s: %w", cfg.Root, err)
		}
		check = enabled
	}
	if check {
		q, err := boundedFS("read user quota on "+cfg.Root, cfg.fsTimeout(), func() ([2]uint64, error) {
			limit, used, err := userQuota(cfg.Root)
			return [2]uint64{limit, used}, err
		})
		limit, used := q[0], q[1]
		if err != nil {
			return h, fmt.Errorf("space check: read user quota of uid %d on %s (user_quota=%s): %w", os.Getuid(), cfg.Root, cfg.UserQuota, err)
		}
		if os.Getenv("BUILD_SNAPSHOTTER_TEST_QUOTA_LIMIT_ZERO") != "" {
			limit = 0 // test hook: the quota as a reboot leaves it on tmpfs
		}
		if limit == 0 && cfg.QuotaBytes > 0 {
			// B9: the configured quota is gone (a tmpfs quota does not
			// survive a reboot); "no limit" is not read as unlimited.
			return h, refusal{fmt.Errorf("space check: the user quota of uid %d on %s reads no limit, but quota_bytes=%d is configured "+
				"(a tmpfs quota is lost at reboot): restart the unit, which re-applies it with setquota", os.Getuid(), cfg.Root, cfg.QuotaBytes)}
		}
		h.QuotaChecked, h.QuotaLimit, h.QuotaUsed = true, limit, used
	}
	if cfg.MaxBackendBytes != 0 && sn != nil {
		total, err := backendUsage(ctx, sn)
		if err != nil {
			return h, fmt.Errorf("space check: backend usage: %w", err)
		}
		h.BackendBytes, h.BackendKnown = total, true
	}
	return h, nil
}

// backendUsage sums the snapshotter's own accounting: stored at commit time
// for committed layers, scanned for active ones.
func backendUsage(ctx context.Context, sn snapshots.Snapshotter) (uint64, error) {
	var names []string
	if err := sn.Walk(ctx, func(_ context.Context, info snapshots.Info) error {
		if info.Kind != snapshots.KindView {
			names = append(names, info.Name)
		}
		return nil
	}); err != nil {
		return 0, err
	}
	var total uint64
	for _, name := range names {
		usage, err := sn.Usage(ctx, name)
		if err != nil {
			if errdefs.IsNotFound(err) {
				continue // removed concurrently
			}
			return 0, fmt.Errorf("usage of %q: %w", name, err)
		}
		total += uint64(max(usage.Size, 0))
	}
	return total, nil
}

// mountHasQuota reports whether the filesystem holding path was mounted with
// a user quota option, read from /proc/self/mountinfo by mount id.
func mountHasQuota(path string) (bool, error) {
	var stx unix.Statx_t
	if err := unix.Statx(unix.AT_FDCWD, path, 0, unix.STATX_MNT_ID, &stx); err != nil {
		return false, err
	}
	data, err := os.ReadFile("/proc/self/mountinfo")
	if err != nil {
		return false, err
	}
	return quotaInMountinfo(string(data), strconv.FormatUint(stx.Mnt_id, 10))
}

// quotaInMountinfo looks for a user quota option in both the per-mount
// options (field 6) and the super options (third field after "-") of the
// mountinfo line whose mount id is id; see proc_pid_mountinfo(5).
func quotaInMountinfo(data, id string) (bool, error) {
	for _, line := range strings.Split(data, "\n") {
		fields := strings.Fields(line)
		if len(fields) < 10 || fields[0] != id {
			continue
		}
		sep := slices.Index(fields[6:], "-")
		if sep < 0 || 6+sep+3 >= len(fields) {
			return false, fmt.Errorf("malformed mountinfo line for mount id %s: %q", id, line)
		}
		for _, opt := range strings.Split(fields[5]+","+fields[6+sep+3], ",") {
			if opt == "usrquota" || opt == "quota" || strings.HasPrefix(opt, "usrjquota=") {
				return true, nil
			}
		}
		return false, nil
	}
	return false, fmt.Errorf("mount id %s not found in /proc/self/mountinfo", id)
}

// ifDqblk mirrors struct if_dqblk from <linux/quota.h>.
type ifDqblk struct {
	BHardLimit uint64 // 1 KiB blocks
	BSoftLimit uint64
	CurSpace   uint64 // bytes
	IHardLimit uint64
	ISoftLimit uint64
	CurInodes  uint64
	BTime      uint64
	ITime      uint64
	Valid      uint32
	_          uint32
}

const (
	qGetQuotaUser = 0x800007 << 8 // QCMD(Q_GETQUOTA, USRQUOTA)
	qifBLimits    = 1
	qifSpace      = 2
)

// userQuota reads the caller's user quota through quotactl_fd(2), which works
// for tmpfs (no block device). Returns the effective limit and usage in bytes.
func userQuota(path string) (limit, used uint64, err error) {
	dir, err := os.Open(path)
	if err != nil {
		return 0, 0, err
	}
	defer dir.Close()
	var q ifDqblk
	_, _, errno := unix.Syscall6(unix.SYS_QUOTACTL_FD, dir.Fd(), qGetQuotaUser, uintptr(os.Getuid()), uintptr(unsafe.Pointer(&q)), 0, 0)
	if errno != 0 {
		if errors.Is(errno, unix.ESRCH) {
			return 0, 0, fmt.Errorf("quotactl_fd: quota not enabled (ESRCH)")
		}
		return 0, 0, fmt.Errorf("quotactl_fd: %w", errno)
	}
	return interpretQuota(q)
}

// interpretQuota turns a dqblk into (limit, used). The effective limit is the
// smaller non-zero of the soft and hard block limits, because the soft limit
// starts its grace period and then fails writes with EDQUOT. A reply without
// valid block limits and space, or with no limit and no accounted space at
// all, carries no information: some filesystems without quota support
// (bcachefs measured) answer success with a zeroed dqblk. Such a reply is an
// error, so a required check fails closed instead of reading "unlimited".
func interpretQuota(q ifDqblk) (limit, used uint64, err error) {
	if q.Valid&(qifBLimits|qifSpace) != qifBLimits|qifSpace {
		return 0, 0, fmt.Errorf("quotactl_fd: reply lacks block limits or space (valid=%#x)", q.Valid)
	}
	if q.BHardLimit == 0 && q.BSoftLimit == 0 && q.CurSpace == 0 {
		return 0, 0, errors.New("quotactl_fd: reply has no limits and no accounted space; quota accounting is not active on this filesystem")
	}
	limit = q.BHardLimit
	if q.BSoftLimit != 0 && (limit == 0 || q.BSoftLimit < limit) {
		limit = q.BSoftLimit
	}
	return limit * 1024, q.CurSpace, nil
}

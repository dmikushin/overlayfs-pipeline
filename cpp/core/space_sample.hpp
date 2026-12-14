// SPDX-License-Identifier: GPL-2.0-or-later
//
// The sampler (port of the sampling functions of internal/engine/spaceloop.go:
// enginePaths, deviceOf, sampleSpace, fuseConfPath, fuseMounts, selfCgroup,
// cgroupMemory, meminfo, psiSomeAvg10). It fills the landed SpaceSample
// (core/space_ledger.hpp) the way sampleSpace fills Go's spaceSample, so the
// same rounding, parsing and missing-file handling decide what the ledger
// sees. Nothing here decides; the ledger's pure functions do.
//
// What a sample holds: one FsView per filesystem the engine writes, its bytes
// and inodes from statfs, and every engine path that lands on it in Paths
// order (a filesystem of several paths is one FsView); memory headroom from
// MemAvailable (MemSource "" when it is unreadable or zero), MemTotal for
// memory thresholds; the daemon's own leaf cgroup's memory.max/memory.current;
// PSI memory and CPU some avg10; swap in use; open fds (Go's
// len(os.ReadDir("/proc/self/fd")), the directory's own descriptor included and
// "." and ".." not); the cgroup's pids.current; FUSE mounts and
// /etc/fuse.conf's mount_max. At is Go's
// time.RFC3339 of the sample clock, seconds, no fraction (store_loss's
// utc_rfc3339, NOT audit.cpp's now_rfc3339).
//
// The /proc and /sys locations are a parameter (EnginePaths), whose defaults
// are the paths Go's literals name; the engine's own paths and the service
// cgroup are arguments of take_space_sample, as they are of Go's enginePaths
// and the loop's serviceCgroup variable.
//
// The store's filesystem carries measure's user-quota branch (core/quota.hpp):
// for path == root, measure_quota decides FsView::quota/error and, when it
// checks the quota, sets PATH's FsView free to Go's `v.Free = h.available()`
// over this filesystem's FsAvail = f_bavail (quota.hpp go_headroom), which is
// min(f_bavail, limit-used) for a nonzero limit and f_bavail itself for an
// accounting-only quota (limit 0).
// When the quota is NOT checked, Go takes a separate branch and leaves v.Free
// as statfs's f_bavail; the sampler does the same. Measured on this host
// 2026-12-16 for user_quota=auto on a tmpfs without usrquota: Go Free =
// f_bavail = 86867546112, and the sampler reported the same number.
// Go's sampleSpace calls measure with cfg, so the sample takes the store's
// quota settings and the quota reads as arguments; root is Go's cfg.Root.
//
// Not this slice: the loop that uses the sample.

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/quota.hpp"
#include "core/space_ledger.hpp"

namespace ws {

/// Whether PATH holds a NUL: a name no Go program can hand to the kernel
/// (os.ReadFile returns EINVAL and the syscalls below are never issued), so a
/// path read from a file cannot open something else than the file named.
bool io_error_is_go_invalid(std::string_view path);

/// The engine paths of enginePaths, in Go's order: the store (Root), State,
/// Projects when it is set, and the loaded project files' paths (Go's
/// loadProjectsForPass; the caller passes them in order).
std::vector<std::string> engine_paths(const std::string &root, const std::string &state,
                                      const std::string &projects,
                                      const std::vector<std::string> &project_file_paths);

/// Where the sampler reads. Defaults are the paths Go's functions name.
struct EnginePaths {
    std::string proc_meminfo = "/proc/meminfo";
    std::string proc_pressure_dir = "/proc/pressure";
    std::string cgroup_root = "/sys/fs/cgroup";
    std::string proc_self_cgroup = "/proc/self/cgroup";
    std::string proc_self_fd = "/proc/self/fd";
    std::string proc_self_mountinfo = "/proc/self/mountinfo";
    std::string fuse_conf = std::string(kFuseConfPath);
};

/// The shell's answers take_space_sample asks for: what the host says about a
/// path, and the clock. on_this_host() is Go's behaviour (stat, statfs, no
/// user quota, time.Now); a test replaces them.
struct Sampler {
    EnginePaths paths;
    /// deviceOf: Go's unix.Stat (follows a symlink); no device when it fails.
    std::function<std::optional<uint64_t>(std::string_view path)> stat_device;
    /// sampleSpace's unix.Statfs for the filesystem of one path: the stats,
    /// or the FsView's Err text when it fails (the cards are left zero).
    std::function<FsView(std::string_view path)> statfs;
    /// The client-fixed clock, Unix seconds, formatted with utc_rfc3339.
    std::function<int64_t()> clock;
    /// measure's quota branch for ROOT (core/quota.hpp); on_this_host() is
    /// Go's reads on this host.
    QuotaReads quota;

    /// stat/statfs of the path, the real clock: Go's calls on this host.
    static Sampler on_this_host();
};

/// meminfo(KEY): the kB value of /proc/meminfo's "<KEY>:" line, shifted to
/// bytes; 0 when the file or the line is missing or the value does not parse.
uint64_t meminfo(std::string_view key, const EnginePaths &paths);

/// psiSomeAvg10: the "some avg10=" value of <cg>/<resource>.pressure, or of
/// the host's pressure file when the cgroup has none (or is ""); 0 when
/// neither reads or the line has no value.
double psi_some_avg10(std::string_view cg, std::string_view resource, const EnginePaths &paths);

/// cgroupMemory: memory.max (0 for "max" or unreadable) and memory.current of
/// CG (both 0 for an empty CG).
std::pair<uint64_t, uint64_t> cgroup_memory(std::string_view cg, const EnginePaths &paths);

/// selfCgroup: the daemon's cgroup v2 directory, "" when unknown.
std::string self_cgroup(const EnginePaths &paths);

/// fuseMounts: the FUSE mounts of the mount table, and mount_max (1000 when
/// unset or unreadable).
std::pair<int64_t, int64_t> fuse_mounts(const EnginePaths &paths);

/// take_space_sample: sampleSpace. PATHS is enginePaths' result in its order;
/// ROOT is Go's cfg.Root (the one path that is measured for a user quota; not
/// in PATHS, no filesystem is measured); QUOTA is cfg's user_quota and
/// quota_bytes; SERVICE_CGROUP is Go's package variable, which the loop sets
/// to the daemon's delegated cgroup before the first sample (empty:
/// selfCgroup, as in Go).
SpaceSample take_space_sample(const std::vector<std::string> &paths, const std::string &root,
                              const QuotaSettings &quota, const std::string &service_cgroup,
                              const Sampler &sampler);

} // namespace ws

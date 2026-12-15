// SPDX-License-Identifier: GPL-2.0-or-later
//
// The user-quota measure (port of measure's quota branch and of the quota
// readers of internal/engine/space.go, and of quotaState of
// internal/engine/durable.go). Two callers use it:
//
//   - the space sampler (space_sample.cpp): for the store's filesystem
//     (Go's sampleSpace calls measure(ctx, cfg, nil) when path == cfg.Root)
//     it decides Quota/QuotaLimit/QuotaUsed and the remaining available
//     bytes, or the FsView's error text when a configured check cannot be
//     read (B9: a required check fails closed);
//   - status's `quota` field (Go's fsRead group "quota"): quotaState's
//     one-line account of the store's user quota.
//
// The decisions and their sentences are Go's, verbatim. The reads are a
// parameter (QuotaReads), so a test drives every decision through an injected
// reader; on_this_host() is Go's behaviour on this host, and its quotactl_fd
// call is sysx::quotactl_fd_q_getquota.
//
// Not here: the backend-usage step of measure (max_backend_bytes) and its
// boundedFS wrapper. Go runs each of these reads in a helper process with a
// deadline (fsguard.go, fsread.go); the C++ port has neither, and this
// module does the reads inline.

#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace ws {

/// The two fields of measure's Config the quota branch reads, with the names
/// their JSON keys have (config.go user_quota, quota_bytes).
struct QuotaSettings {
    std::string user_quota; // "auto", "required" or "off"
    uint64_t quota_bytes = 0;
};

/// measure's quota branch (space.go:66-90): whether the quota is checked,
/// the limit and the usage in bytes, and the remaining available bytes
/// (headroom_available).
///
/// ERROR is the Go text of a configured check that could not be read.
///
/// CHECKED is false only when the branch did not run (user_quota is neither
/// "required" nor an "auto" whose mount carries a quota option); the fields
/// of a checked observation are then Go's zero values.
struct QuotaObservation {
    bool checked = false;
    uint64_t limit = 0;
    uint64_t used = 0;
    /// go_headroom()'s free bytes for the checked quota over ROOT's
    /// filesystem (see headroom_available); 0 when unchecked.
    uint64_t available = 0;
    /// Go's refusal for a configured quota that reads no limit, or the text
    /// of a failed read; empty when the observation is whole.
    std::string error;
    /// Go's refusal that B9 makes of the no-limit case (exit 75).
    bool refusal = false;
};

/// The shell's answers measure's quota branch asks for. on_this_host() is
/// Go's behaviour on this host (statx and /proc/self/mountinfo, quotactl_fd,
/// getuid); a test replaces every one of them.
struct QuotaReads {
    /// mountHasQuota(path): whether a user quota option is set on the
    /// filesystem holding PATH.
    std::function<std::expected<bool, std::string>(std::string_view path)> mount_has_quota;
    /// userQuota(path): the effective limit and the usage in bytes;
    /// interpretQuota's error text when the reply carries no information.
    std::function<std::expected<std::pair<uint64_t, uint64_t>, std::string>(std::string_view path)> user_quota;
    /// os.Getuid, which the sentences name.
    std::function<uint32_t()> uid;

    static QuotaReads on_this_host();
};

/// measure_quota: measure's quota branch for the store at ROOT, whose
/// user_quota and quota_bytes are CFG. F_BAVAIL is the free space statfs
/// reports for ROOT's filesystem (Go's FsAvail = f_bavail * f_bsize), which
/// the checked observation's available is computed against; it is ignored
/// when the branch does not check the quota.
QuotaObservation measure_quota(const QuotaSettings &cfg, const std::string &root, uint64_t f_bavail,
                               const QuotaReads &reads);

/// go_headroom: Go's headroom{...}.available() (space.go:27-38), which is
/// what sampleSpace assigns to FsView.Free. The smaller of F_BAVAIL and the
/// remaining user quota, but only when the quota was checked AND its limit is
/// nonzero:
///   - checked, limit > 0 and limit - used > f_bavail: min(f_bavail, limit-used) = f_bavail;
///   - checked, limit > 0 and limit - used < f_bavail: min(f_bavail, limit-used) = limit-used;
///   - checked, limit == 0 (unlimited, an accounting-only quota): f_bavail;
///   - unchecked: f_bavail.
/// A used above the limit leaves 0 (Go computes the difference only when
/// limit > used), so the result is then 0 too.
uint64_t go_headroom(bool checked, uint64_t f_bavail, uint64_t limit, uint64_t used);

/// headroom.available's quota part: LIMIT - USED, and 0 when the usage has
/// reached the limit (Go computes the difference only when limit > used).
uint64_t quota_available(uint64_t limit, uint64_t used);

/// mountHasQuota: statx of PATH for its mount id, then the user quota option
/// of that id's line in /proc/self/mountinfo (MOUNTINFO).
std::expected<bool, std::string> mount_has_quota(std::string_view path, std::string_view mountinfo,
                                                 const QuotaReads &reads);

/// quotaInMountinfo: a user quota option in the per-mount options (field 6)
/// or the super options (third field after "-") of the line whose mount id is
/// ID; see proc_pid_mountinfo(5).
std::expected<bool, std::string> quota_in_mountinfo(std::string_view data, std::string_view id);

/// if_dqblk of <linux/quota.h> as the kernel writes it for Q_GETQUOTA.
struct IfDqblk {
    uint64_t b_hard_limit = 0; // 1 KiB blocks
    uint64_t b_soft_limit = 0;
    uint64_t cur_space = 0; // bytes
    uint64_t i_hard_limit = 0;
    uint64_t i_soft_limit = 0;
    uint64_t cur_inodes = 0;
    uint64_t b_time = 0;
    uint64_t i_time = 0;
    uint32_t valid = 0;
    uint32_t pad = 0;
};
static_assert(sizeof(IfDqblk) == 72, "struct if_dqblk");

/// QCMD(Q_GETQUOTA, USRQUOTA) and the QIF_ masks of <linux/quota.h>.
inline constexpr uint32_t kQGetQuotaUser = 0x800007u << 8;
inline constexpr uint32_t kQifBLimits = 1;
inline constexpr uint32_t kQifSpace = 2;

/// interpretQuota: the effective limit (the smaller non-zero of the soft and
/// hard block limits, in bytes) and the usage, or the error text of a reply
/// that carries no information. The text is the whole of Go's
/// fmt.Errorf("quotactl_fd: ..."), because Go's userQuota returns it as is.
std::expected<std::pair<uint64_t, uint64_t>, std::string> interpret_quota(const IfDqblk &q);

/// quotaState: status's one-line account of the store's user quota, Go's
/// words, without Go's trailing newline (print adds it).
std::string quota_state(std::string_view root, const QuotaReads &reads);

/// check-quota-mount's operator command. It reads the same /proc/self/mountinfo
/// path as mount_has_quota, writes Go-compatible stdout/stderr, and returns its
/// process exit code (0 enabled, 1 disabled or read failure, 2 bad arguments).
/// It never performs a quota write.
int check_quota_mount_main(const std::vector<std::string> &args);

/// An errno as a wrapped read's error text: Go's io::Error Display,
/// "<strerror> (os error N)", which the quotactl_fd sentence and an open
/// failure both carry after their own message.
std::string go_error_text(std::string_view what, int errno_value);

} // namespace ws

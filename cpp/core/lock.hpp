// SPDX-License-Identifier: GPL-2.0-or-later
//
// flock with a bounded wait, and flock with an inode re-check after acquiring
// (port of internal/engine/ops.go flockWithin 202-217 and lockVerified 312-339;
// CPPD-CRASH section 0.3).

#pragma once

#include <chrono>
#include <cstddef>
#include <expected>
#include <functional>
#include <string>
#include <string_view>

#include "core/atomic_write.hpp"
#include "sys/mod.hpp"

namespace ws {

enum class LockMode { Shared, Exclusive };

// Tuning, the Go values: flockWithin polls every 20 ms; lockVerified makes 6
// attempts with a 10 ms backoff, doubled between attempts (10, 20, 40, 80).
inline constexpr std::chrono::milliseconds kPollInterval{20};
inline constexpr std::size_t kLeaseAttempts = 6;
inline constexpr std::chrono::milliseconds kLeaseBackoff{10};

/// Process holders of a lock file, named in a timeout refusal.
struct Holders {
    std::string pids; ///< comma separated pids; empty when none is visible
    std::string why;  ///< non-empty when the pids could not be read: "unknown"
};

/// The processes holding a flock on FD's inode, from /proc/locks (Go
/// lockHolders, ops.go:219-240). A function pointer, not std::function: it is
/// called only on a timeout, so it allocates nothing on the hot path.
Holders lock_holders(int fd);

using HoldersFn = Holders (*)(int fd);

/// lock_within takes FLOCK on FD, polling with LOCK_NB every kPollInterval and
/// returning ETIMEDOUT at the deadline; the lock is refused, not waited for
/// longer. At the timeout HOLDERS (lock_holders when null) names the holder.
/// The refusal is Go's sentence (ops.go flockWithin), on IoError::text and, when
/// REFUSAL is given, in that string too:
/// "lock <what> (<path>) not acquired within <duration>; held by pids <holders>".
/// <duration> is time.Duration's text (100ms, 1s, 2m0s). <holders> is
/// "unknown", "none-visible", or comma-separated pids.
std::expected<void, IoError> lock_within(int fd, LockMode mode, std::chrono::milliseconds timeout,
                                         std::string_view what, std::string_view path,
                                         std::string *refusal = nullptr,
                                         HoldersFn holders = nullptr);

/// lock_verified locks the file at PATH (created if absent, mode 0600,
/// O_CLOEXEC) and verifies that the locked descriptor still describes the file
/// at PATH: the same inode of the same device.
///
/// Why the re-check: a sweep unlinks only a FREE lease, so a sweep that pruned
/// the file between this process's open and flock leaves the lock taken on an
/// inode nobody else can see, and every later holder opens a new file and
/// believes the lease is free. A mismatch means exactly that, and the lock is
/// taken again on the file now at PATH, with a 10 ms doubling backoff and at
/// most kLeaseAttempts attempts; the last mismatch is ESTALE.
///
/// RETRY is nullptr in production; a test passes a function that replaces the
/// file right after each flock, the only way to make the race happen
/// deterministically (the Go leaseRaceHook, ops.go:341-343).
std::expected<ovl::sys::UniqueFd, IoError>
lock_verified(std::string_view path, LockMode mode, std::chrono::milliseconds timeout,
              std::string_view what,
              std::function<void(std::string_view path)> retry = {});

} // namespace ws

// SPDX-License-Identifier: GPL-2.0-or-later
//
// The runtime state record the daemon shows to request processes (port of
// internal/engine/storeloss.go showRuntime, storeloss.go:623-638, ruling R10,
// tests/formats/runtime-state.golden). Display only, never a gate: status and
// `worktree ls` read it (git_source.go:650).
//
// The up marker is not here: journal.cpp's up_lock writes
// state/runtime/<name>.up.json when it takes the up lock (project.go:1028).

#pragma once

#include <atomic>
#include <chrono>
#include <expected>
#include <string>
#include <string_view>

#include "core/atomic_write.hpp"
#include "core/journal.hpp"

namespace ws {

/// Go's runtimeStatePath (storeloss.go:66-70).
std::string runtime_state_path(const Layout &layout, std::string_view name);

/// What showRuntime reads back before it writes: the previous record's state
/// and time. A missing file is an empty record, not an error.
struct RuntimeState {
    std::string state;
    std::string detail;
    std::string time;
    bool operator==(const RuntimeState &) const = default;
};

std::expected<RuntimeState, IoError> read_runtime_state(const Layout &layout, std::string_view name);

/// showRuntime for a project whose state begins NOW, the form Go's callers
/// use (they have no earlier state to keep).
std::expected<RuntimeState, IoError> show_runtime(const Layout &layout, std::string_view name,
                                                  std::string_view state, std::string_view detail,
                                                  std::chrono::system_clock::time_point now);

/// showRuntime with the record the caller read before it decided STATE. When
/// that record has the same state and a non-empty time, its time is kept:
/// the file says when this state was FIRST seen, not when it was last
/// written (storeloss.go:628-631). Any other record starts the series now.
std::expected<RuntimeState, IoError> show_runtime(const Layout &layout, std::string_view name,
                                                  std::string_view state, std::string_view detail,
                                                  std::chrono::system_clock::time_point now,
                                                  const std::expected<RuntimeState, IoError> &old);

/// time.RFC3339 of a UTC instant, to the second and no fraction:
/// "2006-01-02T15:04:05Z". NOT RFC3339Nano, although the goldens' header names
/// that shape: showRuntime calls time.Now().UTC().Format(time.RFC3339)
/// (storeloss.go:627), and RFC3339's layout has no fractional-second element,
/// so Go truncates the nanoseconds. nanosecond 0 means the clock read failed;
/// the instant is then the Unix epoch rather than a guess.
std::string utc_rfc3339_seconds(int64_t unix_sec, int32_t nanosecond);

/// time.Time.MarshalJSON / RFC3339Nano: the instant in OFFSET_SECONDS east of
/// UTC, fractional seconds to nanoseconds with trailing zeros dropped (the
/// fraction and its '.' vanish when it is zero), offset "Z" when zero and
/// "+hh:mm"/"-hh:mm" otherwise. Go's encoding/json writes time.Time through
/// AppendFormat(RFC3339Nano) in the value's location.
std::string rfc3339_nano_at(int64_t unix_sec, int32_t nanosecond, int32_t offset_seconds);

/// slog.TextHandler's time.Time value: the instant in OFFSET_SECONDS east of
/// UTC with exactly three fractional digits (milliseconds, truncated) and the
/// same zone spelling as rfc3339_nano_at ("2006-01-02T15:04:05.000Z07:00").
std::string rfc3339_millis_at(int64_t unix_sec, int32_t nanosecond, int32_t offset_seconds);

/// Go's context.Context for the runtime gate: the request_timeout_seconds
/// deadline and the cancellation of the client's hang-up. error() is Go's
/// ctx.Err() text ("context deadline exceeded" / "context canceled"), empty
/// while active; a nil CANCELLED pointer means no hang-up source.
struct CancelContext {
    std::atomic<bool> *cancelled = nullptr;
    std::chrono::steady_clock::time_point deadline{};
    bool has_deadline = false;

    bool done() const {
        if (has_deadline && std::chrono::steady_clock::now() >= deadline) {
            return true;
        }
        return cancelled != nullptr && cancelled->load();
    }
    std::string error() const {
        if (has_deadline && std::chrono::steady_clock::now() >= deadline) {
            return "context deadline exceeded";
        }
        if (cancelled != nullptr && cancelled->load()) {
            return "context canceled";
        }
        return {};
    }
};

} // namespace ws

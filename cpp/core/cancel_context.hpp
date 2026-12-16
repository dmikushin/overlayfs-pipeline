// SPDX-License-Identifier: GPL-2.0-or-later
//
// Go's context.Context for the runtime gate: the request_timeout_seconds
// deadline and the client's hang-up cancellation. Kept in its own header so
// the git runner and missingRuntime can include it without the journal
// dependencies runtime_state.hpp carries.

#pragma once

#include <atomic>
#include <chrono>
#include <string>

namespace ws {

/// error() is Go's ctx.Err() text ("context deadline exceeded" /
/// "context canceled"), empty while active; a nil CANCELLED pointer means no
/// hang-up source.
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

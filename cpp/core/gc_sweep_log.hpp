// SPDX-License-Identifier: GPL-2.0-or-later
//
// Typed structured records that the GC planner and sweep pass to control_sweep.

#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ws {

/// Typed sweep attribute, retained until control_sweep writes the audit record.
struct GcSweepAttr {
    enum class Kind { String, Int, Bool };

    std::string key;
    Kind kind = Kind::String;
    std::string text;
    int64_t i = 0;
    bool b = false;

    static GcSweepAttr str(std::string key, std::string value) {
        return {std::move(key), Kind::String, std::move(value)};
    }
    static GcSweepAttr integer(std::string key, int64_t value) {
        GcSweepAttr attr{std::move(key), Kind::Int, ""};
        attr.i = value;
        return attr;
    }
    static GcSweepAttr boolean(std::string key, bool value) {
        GcSweepAttr attr{std::move(key), Kind::Bool, ""};
        attr.b = value;
        return attr;
    }
};

/// One log record an operation makes as it runs, in Go's emission order.
struct GcSweepLog {
    std::string level; ///< "INFO", "WARN" or "ERROR"
    std::string msg;
    std::vector<GcSweepAttr> attrs; ///< slog's own order and Go attribute kinds
};

} // namespace ws

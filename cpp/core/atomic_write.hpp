// SPDX-License-Identifier: GPL-2.0-or-later
//
// atomic_write: every single-file record of the engine is replaced by a synced
// temporary, a rename and a directory fsync (port of internal/engine/ops.go
// writeAtomic, 379-404; CPPD-CRASH section 0.3).

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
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

/// One log record an operation makes as it runs, in order: gc.go's sweep's
/// (gc_sweep.hpp) "sweep planned" (gc.go:266), "sweep keeps a snapshot that
/// gained a child since the plan" (Info, gc.go:308), "sweep removal failed;
/// ancestors skipped" (Error, gc.go:313), "snapshot removed" (gc.go:323),
/// "free checkpoint locks removed" (gc.go:333), "sweep stopped at its bound"
/// (Warn, gc.go:300) and "sweep finished" (gc.go:347). The sweep records each
/// one where Go logs it and the caller writes it there; nothing is written by
/// the operation itself.
struct GcSweepLog {
    std::string level; ///< "INFO", "WARN" or "ERROR"
    std::string msg;
    std::vector<GcSweepAttr> attrs; ///< slog's own order and Go attribute kinds
};

/// A filesystem failure of this core: the errno of the call that failed.
struct IoError {
    enum class Classification { Default, Usage };

    int errno_value = 0;
    /// An explicit main.go error class when errno cannot represent Go's wrapper.
    /// Default leaves the command dispatcher to classify the underlying errno.
    Classification classification = Classification::Default;
    /// Go's error text for the failure: a refusal sentence, or for a syscall
    /// failure the os.PathError form "<op> <path>: <errno text>" that Go's
    /// writeAtomic returns.
    std::string text;
    /// The log records the failing operation had already made when it gave up,
    /// in the order it made them (the sweep's; gc_sweep.hpp: Go's sweep logs
    /// from inside and only then returns its error). Empty for every failure
    /// that is not such an operation's.
    std::vector<GcSweepLog> logs;

    explicit IoError(int errno_value, std::string text = {})
        : errno_value(errno_value), text(std::move(text)) {}

    /// TEXT when set, otherwise "<strerror text> (os error N)", the ovl::FsError
    /// Display text, so a log line reads the same as the engine's.
    std::string to_string() const;
};

/// atomic_write replaces PATH with BYTES:
///  1. a temporary in PATH's own directory, named "." + basename + "-" +
///     random decimal digits (the Go os.CreateTemp("."+base+"-") shape; the
///     lifecycle table's B6 row `state/.*-[0-9]*` matches it, an mkstemp
///     "XXXXXX" suffix would not), mode 0600;
///  2. write every byte, fsync the temporary;
///  3. kill point "atomic-temp", then "atomic-temp:" + basename;
///  4. rename the temporary over PATH;
///  5. fsync the directory.
/// A kill at step 3 leaves the old file and a `.<base>-<digits>` temporary
/// (the sweep removes it once old); a kill after step 4 leaves the new file,
/// identical on the next open after the rename reached the disk. The temporary
/// is unlinked on every failure path.
std::expected<void, IoError> atomic_write(std::string_view path, std::string_view bytes,
                                          uint32_t mode = 0600);

/// The decimal-digit suffix of a temporary as atomic_write names it: NUM_DIGITS
/// digits, each 0-9. Go's os.CreateTemp suffix is a variable-length decimal
/// (measured 9-15 digits), not a fixed 8. Eight fixed digits stay: the shape
/// `^\.<base>-[0-9]+$` and the B6 row `state/.*-[0-9]*` match both engines.
inline constexpr std::size_t kTempDigits = 8;

} // namespace ws

// SPDX-License-Identifier: GPL-2.0-or-later
//
// atomic_write: every single-file record of the engine is replaced by a synced
// temporary, a rename and a directory fsync (port of internal/engine/ops.go
// writeAtomic, 379-404; CPPD-CRASH section 0.3).

#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>

namespace ws {

/// A filesystem failure of this core: the errno of the call that failed.
struct IoError {
    int errno_value = 0;
    /// Non-empty when the failure is a refusal sentence (Go's error text), not a
    /// bare errno. Empty for a syscall failure.
    std::string text;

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

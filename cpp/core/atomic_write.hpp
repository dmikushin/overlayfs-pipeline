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

namespace ws {

/// A filesystem failure of this core: the errno of the call that failed.
struct IoError {
    int errno_value;

    /// "<strerror text> (os error N)", the ovl::FsError Display text, so a log
    /// line reads the same as the engine's.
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
/// digits, each 0-9. The Go os.CreateTemp uses 8 digits (prefix + 8-digit
/// uint32), kept here so the names have the same length and one
/// `.<base>-<digits>` regex matches both engines' files during a handover.
inline constexpr std::size_t kTempDigits = 8;

} // namespace ws

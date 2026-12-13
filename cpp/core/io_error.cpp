// SPDX-License-Identifier: GPL-2.0-or-later
//
// IoError's text: the fork's ovl::FsError Display ("<strerror text> (os error
// N)") through the fork's io_error_display, so a refusal of this service reads
// the same as the Rust-origin code's in the same process.

#include "core/atomic_write.hpp"

#include "util.hpp"

namespace ws {

std::string IoError::to_string() const {
    if (!text.empty()) {
        return text;
    }
    return ovl::io_error_display(errno_value);
}

} // namespace ws

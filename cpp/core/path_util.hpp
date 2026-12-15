// SPDX-License-Identifier: GPL-2.0-or-later
//
// The small path and text helpers several core writers share: Go's
// filepath.Join, os.MkdirAll(dir, 0700) and strings.TrimSpace, plus a stderr
// note. They were private to store_loss.cpp; countAdmission joins the lock
// directory, creates it 0700 and trims the counter, so they are declared here
// instead of copied.

#pragma once

#include <expected>
#include <string>
#include <string_view>

#include "core/atomic_write.hpp"

namespace ws {

/// filepath.Join(DIR, NAME) for one name: DIR with a single '/' between it and
/// NAME, none of both when DIR is empty.
std::string join_path(std::string_view dir, std::string_view name);

/// os.MkdirAll(PATH, 0700): every missing component with mode 0700 before the
/// umask, an existing directory at PATH is success. Not
/// ovl::sys::create_dir_all, whose mode is 0777.
std::expected<void, IoError> mkdir_all_0700(const std::string &path);

/// strings.TrimSpace: leading and trailing Unicode spaces cut from TEXT.
std::string trim_space(std::string_view text);

/// filepath.Clean, lexically (path/filepath/path.go Clean; Go's
/// filepathlite.Clean): empty segments and "." dropped, a ".." cancelling the
/// segment before it (kept at the front of a relative path), the result "/"
/// or "." when nothing is left. DeviceOf cleans the path it stats with it.
std::string clean_path(const std::string &path);

/// The file at PATH trimmed, "" when it is missing or unreadable.
std::string read_trim(std::string_view path);

/// One engine log line on stderr. LEVEL is the slog level word (WARN, INFO);
/// MSG is the message (Go logs the key-value pairs after it; a caller that
/// has one appends it to MSG as NAME=value, journal.cpp's warn_line shape).
void note(const char *level, std::string_view msg);

/// The same line with COMPONENT as Go's program name (slog's "component"
/// attribute, ops.go newLogger: workspaced in the daemon, workspace in a
/// project's build).
void note_from(std::string_view component, const char *level, std::string_view msg);

} // namespace ws

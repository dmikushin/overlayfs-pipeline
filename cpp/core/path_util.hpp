// SPDX-License-Identifier: GPL-2.0-or-later
//
// The small path and text helpers several core writers share: Go's
// filepath.Join, os.MkdirAll(dir, 0700) and strings.TrimSpace, plus a stderr
// note. They were private to store_loss.cpp; countAdmission joins the lock
// directory, creates it 0700 and trims the counter, so they are declared here
// instead of copied.

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/atomic_write.hpp"

namespace ws {

/// filepath.Join(DIR, NAME) for one name: DIR with a single '/' between it and
/// NAME, none of both when DIR is empty.
std::string join_path(std::string_view dir, std::string_view name);

/// os.MkdirAll(PATH, 0700): every missing component with mode 0700 before the
/// umask, an existing directory at PATH is success. Not
/// ovl::sys::create_dir_all, whose mode is 0777.
std::expected<void, IoError> mkdir_all_0700(const std::string &path);

/// Go's lowercase errno text, as fmt prints syscall errors.
std::string go_errno_text(int error);

/// Go's fs.PathError text: OP PATH: lowercase strerror(ERR).
std::string go_path_error(std::string_view operation, std::string_view path, int error);

/// Go's time.Duration.String for NANOSECONDS: the exact port every Go-visible
/// duration text uses ("0s", "1500ms" is "1.5s", 150s is "2m30s",
/// 3600s is "1h0m0s"; sub-second units ns, µs, ms; a negative keeps '-').
std::string go_duration_text(int64_t nanoseconds);

/// utf8.DecodeRuneInString: malformed input is U+FFFD, one byte wide.
std::pair<char32_t, std::size_t> decode_go_rune(std::string_view text, std::size_t at);

/// strings.TrimSpace: leading and trailing Unicode spaces cut from TEXT.
std::string trim_space(std::string_view text);

/// filepath.Clean, lexically (path/filepath/path.go Clean; Go's
/// filepathlite.Clean): empty segments and "." dropped, a ".." cancelling the
/// segment before it (kept at the front of a relative path), the result "/"
/// or "." when nothing is left. DeviceOf cleans the path it stats with it.
std::string clean_path(const std::string &path);

/// The file at PATH trimmed, "" when it is missing or unreadable.
std::string read_trim(std::string_view path);

/// syscall.Errno.Error's exact Linux text for ERR. Go uses its generated
/// zerrors_linux.go table and formats missing entries as "errno N".
std::string go_errno_text(int err);

/// One engine log line on stderr. LEVEL is the slog level word (WARN, INFO);
/// MSG is the message (Go logs the key-value pairs after it; a caller that
/// has one appends it to MSG as NAME=value, journal.cpp's warn_line shape).
void note(const char *level, std::string_view msg);

/// The same line with COMPONENT as Go's program name (slog's "component"
/// attribute, ops.go newLogger: workspaced in the daemon, workspace in a
/// project's build).
void note_from(std::string_view component, const char *level, std::string_view msg);

/// A structured engine log record. ATTRS follow the daemon identity when
/// set_daemon_log_identity installed it for the serving process.
void note_from(std::string_view component, const char *level, std::string_view msg,
               const std::vector<std::pair<std::string, std::string>> &attrs);

/// Give startup helpers the fields setupLogging attaches to each Go daemon
/// record. The server sets this before cgroup and store recovery run.
void set_daemon_log_identity(std::string_view invocation, int pid);
void clear_daemon_log_identity();
std::string daemon_log_invocation();

/// Go slog's TextHandler representation for one string value: needsQuoting and
/// strconv.Quote, including Go's Unicode tables and malformed UTF-8 handling.
std::string slog_text_value(std::string_view value);

/// strconv.IsPrint, using Go's generated Unicode print tables.
bool go_printable(char32_t rune);

/// strconv.Quote: quoted Go string literal with Go's Unicode print tables and
/// malformed UTF-8 handling. Ported callers can use this shared implementation.
std::string go_quote(std::string_view text);

/// Go slog's TextHandler timestamp with the process's local wall-clock zone.
std::string slog_text_time();

/// Go slog's TextHandler line: local wall time with milliseconds and numeric
/// offset, followed by level, message, and attributes in supplied order.
std::string slog_text_line(std::string_view message, const std::vector<std::pair<std::string, std::string>> &attrs,
                           std::string_view level = "ERROR");

} // namespace ws

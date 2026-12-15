// SPDX-License-Identifier: GPL-2.0-or-later
//
// Moved verbatim from store_loss.cpp's anonymous namespace (commit 02254d4),
// which is where they were written; the bodies did not change when they left
// it.

#include "core/path_util.hpp"
#include "core/sysx.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <string>

#include "sys/stdfs.hpp"

namespace ws {

std::string join_path(std::string_view dir, std::string_view name) {
    if (dir.empty()) {
        return std::string(name);
    }
    std::string out(dir);
    if (out.back() != '/') {
        out.push_back('/');
    }
    out.append(name);
    return out;
}

// Go's os.MkdirAll(dir, 0700). create_dir_all uses 0777, which is not this mode.
std::expected<void, IoError> mkdir_all_0700(const std::string &path) {
    if (path.empty() || path == ".") {
        return {};
    }
    for (std::size_t i = 1; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != '/') {
            continue;
        }
        if (i == 1 && path[0] == '/') {
            continue;
        }
        const std::string prefix = path.substr(0, i);
        if (prefix.empty()) {
            continue;
        }
        if (::mkdir(prefix.c_str(), 0700) == 0) {
            continue;
        }
        if (errno != EEXIST) {
            return std::unexpected(IoError{errno});
        }
        auto st = ovl::sys::stdfs::metadata(prefix);
        if (!st) {
            return std::unexpected(IoError{st.error()});
        }
        if (!S_ISDIR(st->st_mode)) {
            return std::unexpected(IoError{ENOTDIR});
        }
    }
    return {};
}

std::string trim_space(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() &&
           (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\n' || text[begin] == '\r' ||
            text[begin] == '\v' || text[begin] == '\f')) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\n' ||
                           text[end - 1] == '\r' || text[end - 1] == '\v' || text[end - 1] == '\f')) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

// readTrim: a missing file, or a file that is not UTF-8, is "".
std::string read_trim(std::string_view path) {
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (!data) {
        return {};
    }
    return trim_space(*data);
}

namespace {

bool valid_utf8(std::string_view value) {
    for (std::size_t i = 0; i < value.size();) {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        if (c < 0x80) {
            ++i;
            continue;
        }
        std::size_t width = 0;
        if (c >= 0xc2 && c <= 0xdf) {
            width = 2;
        } else if (c >= 0xe0 && c <= 0xef) {
            width = 3;
        } else if (c >= 0xf0 && c <= 0xf4) {
            width = 4;
        }
        if (width == 0 || i + width > value.size()) {
            return false;
        }
        for (std::size_t j = 1; j < width; ++j) {
            if ((static_cast<unsigned char>(value[i + j]) & 0xc0) != 0x80) {
                return false;
            }
        }
        i += width;
    }
    return true;
}

std::string slog_value(std::string_view value) {
    const auto printable = [](unsigned char c) { return c >= 0x20 && c != 0x7f; };
    bool quote = value.empty() || !valid_utf8(value);
    for (const char ch : value) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c == '"' || c == '=' || c == ' ' || !printable(c)) {
            quote = true;
            break;
        }
    }
    if (!quote) {
        return std::string(value);
    }
    std::string out{"\""};
    for (std::size_t i = 0; i < value.size();) {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20 || c == 0x7f || c >= 0x80) {
            char text[8];
            std::snprintf(text, sizeof(text), "\\x%02x", c);
            out += text;
        } else {
            out.push_back(static_cast<char>(c));
        }
        ++i;
    }
    out.push_back('"');
    return out;
}

std::string slog_time() {
    const sysx::Realtime now = sysx::realtime_clock();
    const sysx::LocalTime local = sysx::local_time(now.sec);
    if (!local.ok) {
        return "1970-01-01T00:00:00.000+00:00";
    }
    const int offset = local.offset_seconds;
    const char sign = offset < 0 ? '-' : '+';
    const int absolute = offset < 0 ? -offset : offset;
    char text[64];
    std::snprintf(text, sizeof(text), "%04d-%02d-%02dT%02d:%02d:%02d.%03d%c%02d:%02d", local.year, local.month,
                  local.day, local.hour, local.minute, local.second, now.nsec / 1000000, sign, absolute / 3600,
                  (absolute / 60) % 60);
    return text;
}

} // namespace

std::string slog_text_line(std::string_view message, const std::vector<std::pair<std::string, std::string>> &attrs,
                           std::string_view level) {
    std::string line = "time=" + slog_time() + " level=" + std::string(level) + " msg=" + slog_value(message);
    for (const auto &[key, value] : attrs) {
        line += " " + key + "=" + slog_value(value);
    }
    line.push_back('\n');
    return line;
}

void note(const char *level, std::string_view msg) { note_from("wscore", level, msg); }

void note_from(std::string_view component, const char *level, std::string_view msg) {
    // One write(2) of the whole line on stderr, where Go's daemon puts its own
    // logger lines (ops.go: the handler's writer is os.Stderr). There is no
    // other destination: Go has none.
    std::string line = "component=";
    line.append(component.data(), component.size());
    line += " level=";
    line += level;
    line += " msg=";
    line.append(msg.data(), msg.size());
    line.push_back('\n');
    std::size_t at = 0;
    while (at < line.size()) {
        const ssize_t n = ::write(STDERR_FILENO, line.data() + at, line.size() - at);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        at += static_cast<std::size_t>(n);
    }
}

} // namespace ws

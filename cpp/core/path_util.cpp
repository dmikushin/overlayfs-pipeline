// SPDX-License-Identifier: GPL-2.0-or-later
//
// Moved verbatim from store_loss.cpp's anonymous namespace (commit 02254d4),
// which is where they were written; the bodies did not change when they left
// it.

#include "core/path_util.hpp"
#include "core/sysx.hpp"
#include "core/go_tables.inc"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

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

std::string go_errno_text(int error) {
    std::string text = std::strerror(error);
    if (!text.empty()) {
        text[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(text[0])));
    }
    return text;
}

std::string go_path_error(std::string_view operation, std::string_view path, int error) {
    return std::string(operation) + " " + std::string(path) + ": " + go_errno_text(error);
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

namespace {

// utf8.DecodeRuneInString: invalid encoding consumes exactly one byte.
std::pair<char32_t, std::size_t> decode_go_rune_impl(std::string_view s, std::size_t i) {
    const unsigned char b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80) {
        return {b0, 1};
    }
    const auto continuation = [&](std::size_t at) {
        return at < s.size() && (static_cast<unsigned char>(s[at]) & 0xc0) == 0x80;
    };
    if (b0 >= 0xc2 && b0 <= 0xdf && continuation(i + 1)) {
        return {static_cast<char32_t>(((b0 & 0x1f) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3f)), 2};
    }
    if (b0 >= 0xe0 && b0 <= 0xef && continuation(i + 1) && continuation(i + 2)) {
        const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
        if (!((b0 == 0xe0 && b1 < 0xa0) || (b0 == 0xed && b1 >= 0xa0))) {
            return {static_cast<char32_t>(((b0 & 0x0f) << 12) | ((b1 & 0x3f) << 6) |
                                          (static_cast<unsigned char>(s[i + 2]) & 0x3f)),
                    3};
        }
    }
    if (b0 >= 0xf0 && b0 <= 0xf4 && continuation(i + 1) && continuation(i + 2) && continuation(i + 3)) {
        const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
        if (!((b0 == 0xf0 && b1 < 0x90) || (b0 == 0xf4 && b1 >= 0x90))) {
            return {static_cast<char32_t>(((b0 & 0x07) << 18) | ((b1 & 0x3f) << 12) |
                                          ((static_cast<unsigned char>(s[i + 2]) & 0x3f) << 6) |
                                          (static_cast<unsigned char>(s[i + 3]) & 0x3f)),
                    4};
        }
    }
    return {0xfffd, 1};
}

bool range_contains(const char32_t *ranges, std::size_t count, char32_t r) {
    for (std::size_t i = 0; i < count; i += 2) {
        if (r >= ranges[i] && r <= ranges[i + 1]) {
            return true;
        }
    }
    return false;
}

bool point_contains(const char32_t *points, std::size_t count, char32_t r) {
    for (std::size_t i = 0; i < count; ++i) {
        if (points[i] == r) {
            return true;
        }
    }
    return false;
}

bool printable_impl(char32_t r) {
    if (r < 0x10000) {
        return range_contains(kGoPrint16, std::size(kGoPrint16), r) &&
               !point_contains(kGoNotPrint16, std::size(kGoNotPrint16), r);
    }
    return r <= 0x10ffff && range_contains(kGoPrint32, std::size(kGoPrint32), r) &&
           !point_contains(kGoNotPrint32, std::size(kGoNotPrint32), r - 0x10000);
}

bool go_is_space(char32_t r) {
    for (const RuneRange range : kGoSpace) {
        if (r >= range.lo && r <= range.hi) {
            return true;
        }
    }
    return false;
}

std::string trim_space_impl(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size()) {
        const auto [rune, width] = decode_go_rune_impl(text, begin);
        if (!go_is_space(rune)) {
            break;
        }
        begin += width;
    }
    std::size_t end = text.size();
    while (end > begin) {
        std::size_t start = end - 1;
        std::size_t back = 0;
        while (start > begin && back < 3 && (static_cast<unsigned char>(text[start]) & 0xc0) == 0x80) {
            --start;
            ++back;
        }
        const auto [rune, width] = decode_go_rune_impl(text, start);
        if (start + width != end || !go_is_space(rune)) {
            break;
        }
        end = start;
    }
    return std::string(text.substr(begin, end - begin));
}

void append_hex(std::string &out, char32_t r, int digits) {
    static constexpr char kHex[] = "0123456789abcdef";
    for (int shift = (digits - 1) * 4; shift >= 0; shift -= 4) {
        out.push_back(kHex[(r >> shift) & 0x0f]);
    }
}

std::string slog_value(std::string_view value) {
    bool quote = value.empty();
    for (std::size_t i = 0; i < value.size();) {
        const unsigned char b = static_cast<unsigned char>(value[i]);
        if (b < 0x80) {
            // json_handler.go safeSet has every ASCII byte except controls, quote and backslash.
            if (b != '\\' && (b == ' ' || b == '=' || b < 0x20 || b == '"')) {
                quote = true;
                break;
            }
            ++i;
            continue;
        }
        const auto [r, width] = decode_go_rune_impl(value, i);
        if (width == 1 || go_is_space(r) || !printable_impl(r)) {
            quote = true;
            break;
        }
        i += width;
    }
    if (!quote) {
        return std::string(value);
    }
    std::string out{"\""};
    for (std::size_t i = 0; i < value.size();) {
        const auto [r, width] = decode_go_rune_impl(value, i);
        if (width == 1 && r == 0xfffd && static_cast<unsigned char>(value[i]) >= 0x80) {
            out += "\\x";
            append_hex(out, static_cast<unsigned char>(value[i]), 2);
        } else if (r == '"' || r == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(r));
        } else if (printable_impl(r)) {
            out.append(value.substr(i, width));
        } else if (r == '\a') {
            out += "\\a";
        } else if (r == '\b') {
            out += "\\b";
        } else if (r == '\f') {
            out += "\\f";
        } else if (r == '\n') {
            out += "\\n";
        } else if (r == '\r') {
            out += "\\r";
        } else if (r == '\t') {
            out += "\\t";
        } else if (r == '\v') {
            out += "\\v";
        } else if (r < 0x20 || r == 0x7f) {
            out += "\\x";
            append_hex(out, r, 2);
        } else if (r < 0x10000) {
            out += "\\u";
            append_hex(out, r, 4);
        } else {
            out += "\\U";
            append_hex(out, r, 8);
        }
        i += width;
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

std::pair<char32_t, std::size_t> decode_go_rune(std::string_view text, std::size_t at) {
    return decode_go_rune_impl(text, at);
}

std::string trim_space(std::string_view text) { return trim_space_impl(text); }

// readTrim: a missing file, or a file that is not UTF-8, is "".
std::string read_trim(std::string_view path) {
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (!data) {
        return {};
    }
    return trim_space(*data);
}

std::string slog_text_value(std::string_view value) { return slog_value(value); }

bool go_printable(char32_t rune) { return printable_impl(rune); }

std::string go_quote(std::string_view text) {
    std::string out = "\"";
    for (std::size_t at = 0; at < text.size();) {
        const auto lead = static_cast<unsigned char>(text[at]);
        auto escape = [&](const char *form, unsigned value) {
            char buf[16];
            std::snprintf(buf, sizeof buf, form, value);
            out += buf;
        };
        if (lead < 0x80) {
            if (lead == '"' || lead == '\\') {
                out.push_back('\\');
                out.push_back(static_cast<char>(lead));
            } else if (lead == '\a') {
                out += "\\a";
            } else if (lead == '\b') {
                out += "\\b";
            } else if (lead == '\f') {
                out += "\\f";
            } else if (lead == '\n') {
                out += "\\n";
            } else if (lead == '\r') {
                out += "\\r";
            } else if (lead == '\t') {
                out += "\\t";
            } else if (lead == '\v') {
                out += "\\v";
            } else if (lead >= 0x20 && go_printable(lead)) {
                out.push_back(static_cast<char>(lead));
            } else {
                escape("\\x%02x", lead);
            }
            ++at;
            continue;
        }
        const auto [rune, width] = decode_go_rune(text, at);
        if (width == 1 && rune == 0xfffd) {
            escape("\\x%02x", static_cast<unsigned char>(text[at]));
        } else if (go_printable(rune)) {
            out.append(text.substr(at, width));
        } else if (rune < 0x10000) {
            escape("\\u%04x", static_cast<unsigned>(rune));
        } else {
            escape("\\U%08x", static_cast<unsigned>(rune));
        }
        at += width;
    }
    out.push_back('"');
    return out;
}

std::string slog_text_time() { return slog_time(); }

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

std::string clean_path(const std::string &path) {
    if (path.empty()) {
        return ".";
    }
    const bool rooted = path.front() == '/';
    std::vector<std::string> parts;
    std::size_t at = 0;
    while (at <= path.size()) {
        const std::size_t end = std::min(path.find('/', at), path.size());
        const std::string part = path.substr(at, end - at);
        if (part.empty() || part == ".") {
            // dropped
        } else if (part == "..") {
            if (!parts.empty() && parts.back() != "..") {
                parts.pop_back();
            } else if (!rooted) {
                parts.push_back(part);
            }
        } else {
            parts.push_back(part);
        }
        at = end + 1;
    }
    std::string out;
    for (const std::string &part : parts) {
        out += '/';
        out += part;
    }
    if (rooted) {
        return out.empty() ? "/" : out;
    }
    return out.empty() ? "." : out.substr(1);
}

} // namespace ws

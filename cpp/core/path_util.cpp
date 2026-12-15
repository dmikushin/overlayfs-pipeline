// SPDX-License-Identifier: GPL-2.0-or-later
//
// Moved verbatim from store_loss.cpp's anonymous namespace (commit 02254d4),
// which is where they were written; the bodies did not change when they left
// it.

#include "core/path_util.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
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

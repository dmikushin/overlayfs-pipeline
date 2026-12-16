// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine/identity.go: writeDaemonRecord, the format_version
// record and journalFormat. The line shapes are the bytes tests/formats
// records (daemon-record.golden, format-version.golden,
// format-migrations.golden).

#include "core/identity.hpp"

#include <fcntl.h>
#include <sys/stat.h>

#include <cerrno>
#include <charconv>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/control_protocol.hpp"
#include "core/json_go.hpp"
#include "core/store_loss.hpp"
#include "core/sysx.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/stdfs.hpp"

namespace ws {
std::string go_quote(std::string_view text);
namespace {

struct Fail {
    int errno_value = 0;
    std::string text;
    template <typename T>
    operator std::expected<T, IoError>() const {
        return std::unexpected(IoError{errno_value, text});
    }
};

Fail fail(int errno_value, std::string text = {}) { return Fail{errno_value, std::move(text)}; }

std::string errno_text(int err) {
    const char *raw = std::strerror(err);
    std::string text = raw == nullptr ? "unknown error" : raw;
    if (!text.empty() && text[0] >= 'A' && text[0] <= 'Z') {
        text[0] = static_cast<char>(text[0] - 'A' + 'a');
    }
    return text;
}

Fail wrap(const IoError &err, std::string prefix) {
    std::string text = std::move(prefix);
    text.append(err.to_string());
    return fail(err.errno_value, std::move(text));
}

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

/// unsupportedFormat (identity.go:74-78): the refusal a state format this
/// release does not read is answered with, FOUND already as the sentence
/// quotes it. Its class is refusal, which exitCode gives 75.
IoError unsupported_format(const std::string &found) {
    return IoError{ETIMEDOUT, "state format " + found + " is not supported by this release (" + release_id(WS_RELEASE_COMMIT) +
                                 " reads format " + std::to_string(kStateFormatVersion) +
                                 " and migrates older ones at the daemon's start): activate a release that "
                                 "supports format " +
                                 found};
}

} // namespace

namespace {

std::expected<int, IoError> read_state_format_for_check(const Layout &layout) {
    const std::string path = format_version_path(layout);
    auto bytes = ovl::sys::stdfs::read(path);
    if (!bytes) {
        if (bytes.error() == ENOENT) {
            return 1;
        }
        return std::unexpected(
            IoError{bytes.error(), "state format: read " + path + ": " + IoError{bytes.error()}.to_string()});
    }
    std::string text(bytes->begin(), bytes->end());
    const auto first = text.find_first_not_of(" \t\n\v\f\r");
    const auto last = text.find_last_not_of(" \t\n\v\f\r");
    text = first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
    long value = 0;
    char *end = nullptr;
    const bool number = !text.empty() && ((errno = 0), value = std::strtol(text.c_str(), &end, 10),
                                          end != text.c_str() && *end == '\0' && errno != ERANGE && value <= INT_MAX);
    if (!number || value < 1) {
        return std::unexpected(unsupported_format(::ws::go_quote(text)));
    }
    return static_cast<int>(value);
}

} // namespace

std::expected<int, IoError> check_state_format(const Layout &layout) {
    auto found = read_state_format_for_check(layout);
    if (!found) {
        return std::unexpected(found.error());
    }
    if (*found != kStateFormatVersion) {
        return std::unexpected(unsupported_format(std::to_string(*found)));
    }
    return found;
}

std::string daemon_record_path(const Layout &layout) { return join_path(layout.state, "daemon.json"); }
std::string format_version_path(const Layout &layout) { return join_path(layout.state, "format_version"); }
std::string format_journal_path(const Layout &layout) {
    return join_path(layout.state, "format_migrations.log");
}

std::string release_id(std::string_view commit, bool dirty) {
    std::string out(commit.substr(0, 12));
    if (out.empty()) {
        return "unknown";
    }
    if (dirty) {
        out.append("+dirty");
    }
    return out;
}

std::string rfc3339_nano(int64_t sec, int32_t nsec) {
    std::string out = utc_rfc3339(sec);
    // utc_rfc3339 ends in "Z"; the fraction belongs before it.
    out.pop_back();
    if (nsec != 0) {
        char digits[16];
        std::snprintf(digits, sizeof digits, ".%09d", static_cast<int>(nsec));
        std::string frac(digits);
        while (frac.back() == '0') {
            frac.pop_back();
        }
        out.append(frac);
    }
    out.push_back('Z');
    return out;
}

std::string daemon_record_body(const DaemonRecord &record) {
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("pid", json::Value::integer(record.pid));
    fields.emplace_back("started", json::Value::string(record.started));
    fields.emplace_back("release", json::Value::string(record.release));
    return json::Value::object(std::move(fields)).dump();
}

std::expected<void, IoError> write_daemon_record(const Layout &layout, const DaemonRecord &record) {
    const std::string bytes = daemon_record_body(record) + "\n";
    if (auto wrote = atomic_write(daemon_record_path(layout), bytes); !wrote) {
        return std::unexpected(wrote.error());
    }
    return {};
}

std::expected<void, IoError> write_format_version(const Layout &layout, int version) {
    const std::string bytes = std::to_string(version) + "\n";
    if (auto wrote = atomic_write(format_version_path(layout), bytes); !wrote) {
        return wrap(wrote.error(), "state format migration: record format " + std::to_string(version) + ": ");
    }
    return {};
}

std::expected<int, std::string> read_state_format(const Layout &layout) {
    const std::string path = format_version_path(layout);
    auto file = ovl::sys::stdfs::open(path, O_RDONLY, 0);
    if (!file) {
        if (file.error() == ENOENT) {
            return 1;
        }
        return std::unexpected("state format: read " + path + ": " + ovl::sys::stdfs::io_error_text(file.error()));
    }
    std::string data;
    char block[256];
    for (;;) {
        const ssize_t got = ::read(file->as_raw_fd(), block, sizeof block);
        if (got > 0) {
            data.append(block, static_cast<std::size_t>(got));
            continue;
        }
        if (got == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        return std::unexpected("state format: read " + path + ": " + errno_text(errno));
    }
    const auto first = data.find_first_not_of(" \t\n\v\f\r");
    const auto last = data.find_last_not_of(" \t\n\v\f\r");
    const std::string text = first == std::string::npos ? std::string{} : data.substr(first, last - first + 1);
    int value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || value < 1) {
        return std::unexpected("state format \"" + text + "\" is not supported by this release (" +
                               release_id(WS_RELEASE_COMMIT) + " reads format " + std::to_string(kStateFormatVersion) +
                               " and migrates older ones at the daemon's start): activate a release that supports format \"" +
                               text + "\"");
    }
    return value;
}

std::expected<void, std::string> migrate_state(const Layout &layout) {
    auto version = read_state_format(layout);
    if (!version) {
        return std::unexpected(version.error());
    }
    if (*version > kStateFormatVersion) {
        return std::unexpected("state format " + std::to_string(*version) + " is not supported by this release (" +
                               release_id(WS_RELEASE_COMMIT) + " reads format " + std::to_string(kStateFormatVersion) +
                               " and migrates older ones at the daemon's start): activate a release that supports format " +
                               std::to_string(*version));
    }
    if (*version < kStateFormatVersion) {
        return std::unexpected("state format " + std::to_string(*version) + " is not supported by this release (" +
                               release_id(WS_RELEASE_COMMIT) + " reads format " + std::to_string(kStateFormatVersion) +
                               " and migrates older ones at the daemon's start): activate a release that supports format " +
                               std::to_string(*version));
    }
    if (auto wrote = write_format_version(layout, *version); !wrote) {
        return std::unexpected(wrote.error().to_string());
    }
    return {};
}

std::expected<void, IoError> journal_format(const Layout &layout, int from, std::string_view what,
                                            std::string_view release, int64_t max_bytes) {
    const std::string path = format_journal_path(layout);
    auto info = ovl::sys::stdfs::metadata(path);
    if (info && static_cast<int64_t>(info->st_size) >= max_bytes) {
        // The rename is the rotation: the append below recreates the journal.
        // A kill between the two leaves .1 holding the old lines, which the
        // next rotation replaces again: one generation is kept, never more.
        auto rotated = ovl::sys::stdfs::rename(path, path + ".1");
        if (!rotated && rotated.error() != ENOENT) {
            return fail(rotated.error(), "state format journal: rotate " + path + ": " +
                                            ovl::sys::stdfs::io_error_text(rotated.error()));
        }
    }
    auto file = ovl::sys::stdfs::open(path, O_CREAT | O_APPEND | O_WRONLY, 0600);
    if (!file) {
        return fail(file.error(),
                    "state format journal: " + ovl::sys::stdfs::io_error_text(file.error()));
    }
    std::string line = utc_rfc3339(sysx::realtime_clock().sec);
    line.append(" release=");
    line.append(release);
    line.append(" from=");
    line.append(std::to_string(from));
    line.append(" to=");
    line.append(std::to_string(from + 1));
    line.push_back(' ');
    line.append(what);
    line.push_back('\n');
    std::string text;
    int errno_value = 0;
    if (auto wrote = ovl::sys::stdfs::write_all(file->as_raw_fd(), line); !wrote) {
        errno_value = wrote.error();
        text = "state format journal: " + ovl::sys::stdfs::io_error_text(wrote.error());
    }
    if (auto synced = ovl::sys::fsync(file->as_raw_fd()); !synced) {
        if (text.empty()) {
            errno_value = synced.error().err;
            text = "state format journal: " + synced.error().to_string();
        }
    }
    file->reset();
    if (!text.empty()) {
        return fail(errno_value, std::move(text));
    }
    return {};
}

} // namespace ws

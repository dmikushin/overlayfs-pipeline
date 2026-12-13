// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine/publication.go countAdmission (127-153) and
// publishHead (502-523). Neither contains a killPoint or storeKillPoint call in
// Go; the atomic writes both do go through writeAtomic, whose atomic-temp hooks
// are already exported from atomic_write.cpp.

#include "core/publication.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <string>

#include "core/lock.hpp"
#include "core/path_util.hpp"
#include "core/sysx.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

// Go's strconv.Atoi of a trimmed decimal: optional sign, then digits, and the
// int64 range. atoiFile (ops.go:365-376) also wants the value non-negative;
// ok=false is its valid=false, an err=true return is a filesystem error.
std::expected<std::int64_t, IoError> atoi_file(std::string_view path, bool &ok) {
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (!data) {
        if (data.error() == ENOENT) {
            ok = true;
            return std::int64_t{0};
        }
        return std::unexpected(IoError{data.error()});
    }
    const std::string text = trim_space(*data);
    ok = false;
    std::size_t i = 0;
    bool negative = false;
    if (i < text.size() && (text[i] == '+' || text[i] == '-')) {
        negative = text[i] == '-';
        ++i;
    }
    if (i == text.size()) {
        return std::int64_t{0};
    }
    std::int64_t value = 0;
    for (; i < text.size(); ++i) {
        const char c = text[i];
        if (c < '0' || c > '9') {
            return std::int64_t{0};
        }
        const int digit = c - '0';
        if (value > (INT64_MAX - digit) / 10) {
            return std::int64_t{0}; // out of range: Atoi's error, so invalid
        }
        value = value * 10 + digit;
    }
    // atoiFile reads "-0" as 0 and any other negative as invalid.
    ok = !negative || value == 0;
    return value;
}

// go_quote is Go's %q for a string (strconv quoteWith, graphicOnly=false) for
// the bytes that reach it here.
//
// The port covers the case this sentence is reached with in practice, an ASCII
// name, and the argv-log golden's "" (printed as `""`). For a value with no
// printable ASCII run it prints Go's %#U form "U+XXXX 'c'" for a rune outside
// ASCII rather than Go's mixed "…\u00e9" text: a cosmetic difference in a log
// line, recorded here because this port does not reproduce it.
std::string go_quote(std::string_view value) {
    bool printable = true;
    for (char ch : value) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c >= 0x7f || c == '"' || c == '\\') {
            printable = false;
            break;
        }
    }
    if (!printable) {
        if (value.empty()) {
            return "\"\"";
        }
        std::string out;
        for (std::size_t i = 0; i < value.size();) {
            const auto c = static_cast<unsigned char>(value[i]);
            std::size_t need = 1;
            char32_t cp = c;
            if ((c & 0xe0) == 0xc0) {
                need = 2;
                cp = c & 0x1f;
            } else if ((c & 0xf0) == 0xe0) {
                need = 3;
                cp = c & 0x0f;
            } else if ((c & 0xf8) == 0xf0) {
                need = 4;
                cp = c & 0x07;
            }
            if (need > 1 && i + need <= value.size()) {
                for (std::size_t k = 1; k < need; ++k) {
                    cp = (cp << 6) | (static_cast<unsigned char>(value[i + k]) & 0x3f);
                }
            } else {
                need = 1;
                cp = 0xFFFD;
            }
            char buf[32];
            if (cp >= 0x20 && cp <= 0x7e) {
                std::snprintf(buf, sizeof buf, "U+%04X '%c'", static_cast<unsigned>(cp),
                              static_cast<char>(cp));
            } else {
                std::snprintf(buf, sizeof buf, "U+%04X", static_cast<unsigned>(cp));
            }
            out.append(buf);
            i += need;
        }
        return out;
    }
    std::string out;
    out.push_back('"');
    out.append(value);
    out.push_back('"');
    return out;
}

} // namespace

std::string locks_dir(std::string_view state) { return join_path(state, "locks"); }
std::string admissions_path(std::string_view state) { return join_path(state, "admissions"); }
std::string head_path(std::string_view state) { return join_path(state, "head"); }
std::string publish_lock_path(std::string_view state) { return join_path(state, "publish.lock"); }

std::expected<std::string, IoError> read_head(std::string_view state) {
    const std::string path = head_path(state);
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (!data) {
        if (data.error() == ENOENT) {
            return std::string();
        }
        return std::unexpected(
            IoError{data.error(), "read generation head: " + ovl::sys::stdfs::io_error_text(data.error())});
    }
    const std::string head = trim_space(*data);
    if (head.empty()) {
        return std::unexpected(
            IoError{0, "generation head file " + path +
                           " is empty; restore it with `restore -head` or remove it to reseed"});
    }
    return head;
}

std::expected<bool, IoError> count_admission(std::string_view state, int maintenance_every,
                                             std::chrono::milliseconds lock_timeout) {
    if (maintenance_every < 1) {
        return std::unexpected(IoError{0, "maintenance_every must be at least 1"});
    }
    const std::string dir = locks_dir(state);
    if (auto made = mkdir_all_0700(dir); !made) {
        return std::unexpected(made.error());
    }
    const std::string lock_path = join_path(dir, "admission.lock");
    auto opened = ovl::sys::stdfs::open(lock_path, O_CREAT | O_RDWR, 0600);
    if (!opened) {
        return std::unexpected(IoError{opened.error(),
                                       "admission: open counter lock: " +
                                           ovl::sys::stdfs::io_error_text(opened.error())});
    }
    const int fd = opened->as_raw_fd();
    if (auto locked = lock_within(fd, LockMode::Exclusive, lock_timeout, "admission counter", lock_path);
        !locked) {
        return std::unexpected(locked.error());
    }
    const std::string path = admissions_path(state);
    bool valid = false;
    auto read = atoi_file(path, valid);
    if (!read) {
        return std::unexpected(
            IoError{read.error().errno_value, "admission: read counter: " + read.error().to_string()});
    }
    std::int64_t count = *read;
    if (!valid) {
        note("WARN", "invalid admission counter; resetting and scheduling maintenance path=" + path);
        count = 0;
    }
    const bool due = count % maintenance_every == 0;
    const std::string line = std::to_string((count + 1) % maintenance_every) + "\n";
    if (auto wrote = atomic_write(path, line); !wrote) {
        return std::unexpected(
            IoError{wrote.error().errno_value, "admission: write counter: " + wrote.error().to_string()});
    }
    return due;
}

std::expected<void, IoError> publish_head(std::string_view state, std::string_view expected,
                                          std::string_view next) {
    const std::string lock_path = publish_lock_path(state);
    auto opened = ovl::sys::stdfs::open(lock_path, O_CREAT | O_RDWR, 0600);
    if (!opened) {
        return std::unexpected(IoError{opened.error()});
    }
    // Go: unix.Flock(int(lock.Fd()), LOCK_EX), waited for without a bound. A
    // timeout here would turn a slow holder into a refusal Go never produces;
    // EINTR is the only retry, because the loop running again is that retry.
    const int fd = opened->as_raw_fd();
    while (::flock(fd, LOCK_EX) != 0) {
        const int lock_errno = errno;
        if (lock_errno == EINTR) {
            continue;
        }
        return std::unexpected(
            IoError{lock_errno, "lock publication: " + ovl::sys::stdfs::io_error_text(lock_errno)});
    }
    auto current = read_head(state);
    if (!current) {
        return std::unexpected(current.error());
    }
    if (*current != expected) {
        return std::unexpected(IoError{0, std::string(kStaleHead) + ": built on " + go_quote(expected) +
                                              ", head is " + go_quote(*current) + "; " + go_quote(next) +
                                              " was not published"});
    }
    std::string bytes(next);
    bytes.push_back('\n');
    if (auto wrote = atomic_write(head_path(state), bytes); !wrote) {
        return std::unexpected(IoError{wrote.error().errno_value,
                                       "publish " + go_quote(next) + ": " + wrote.error().to_string()});
    }
    return {};
}

} // namespace ws

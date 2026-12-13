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
#include <cstdint>
#include <cstdio>
#include <string>

#include "core/killpoint.hpp"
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

// quoting is Go's %q for the two generation names of the stale refusal.
//
// A name Go admits is printable ASCII without '"' or '\\' (checkName allows only
// [A-Za-z0-9._-]), so %q prints it as a JSON-quoted string and nothing else can
// be said about a name the engine produces. The empty expectation is Go's
// `""`. This port used to carry a non-ASCII escaping branch said to differ from
// Go's %#U form; that claim was wrong (Go's %q prints "café" as "café"), and a
// name outside the allowed set cannot reach this sentence, so the branch is
// gone rather than corrected.
std::string quoting(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 2);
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
    // Go's (count + 1) % int64(every): int64 addition wraps, so at MaxInt64
    // the count becomes MinInt64 and the remainder is negative. A signed +1
    // here would be undefined behavior, so the increment is unsigned (modulo
    // 2^64) and the result is cast back the way Go's two's complement reads
    // it. count is non-negative and EVERY >= 1, so the unsigned remainder is
    // below EVERY and the cast cannot overflow.
    const std::int64_t next = static_cast<std::int64_t>(
        (static_cast<std::uint64_t>(count) + 1) % static_cast<std::uint64_t>(maintenance_every));
    // fmt.Sprintln((count+1)%EVERY), which writeAtomic is given: with one
    // operand that is "N\n" (Sprintln's space is only BETWEEN operands), the
    // same bytes as fmt.Sprint plus a newline.
    const std::string line = std::to_string(next) + "\n";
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
    // Testhook: widens the window between this read and the write below, so
    // that ConcurrentPublishKeepsOneWinner sees the lost update the flock
    // prevents. Inside the lock on purpose: a delay outside it would also be
    // observed without a lock. It is empty in the release.
    testhook::publish_delay();
    if (*current != expected) {
        return std::unexpected(IoError{0, std::string(kStaleHead) + ": built on " + quoting(expected) +
                                              ", head is " + quoting(*current) + "; " + quoting(next) +
                                              " was not published"});
    }
    std::string bytes(next);
    bytes.push_back('\n');
    if (auto wrote = atomic_write(head_path(state), bytes); !wrote) {
        return std::unexpected(IoError{wrote.error().errno_value,
                                       "publish " + quoting(next) + ": " + wrote.error().to_string()});
    }
    return {};
}

} // namespace ws

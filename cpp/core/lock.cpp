// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine/ops.go flockWithin (202-217) and lockVerified
// (312-339). The poll interval, the timeout as a refusal, the "held by pids"
// sentence and the attempt/backoff shape are the Go engine's.

#include "core/lock.hpp"
#include "core/path_util.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "sys/stdfs.hpp"

namespace ws {

namespace {

int mode_flag(LockMode mode) { return mode == LockMode::Shared ? LOCK_SH : LOCK_EX; }

// time.Duration.String for a whole number of milliseconds (Go 1.22 format,
// measured: 0 -> "0s", 100 -> "100ms", 1000 -> "1s", 1500 -> "1.5s",
// 120000 -> "2m0s", 3600000 -> "1h0m0s"). flockWithin prints the timeout with
// %s, which calls that String.
std::string go_duration(std::chrono::milliseconds timeout) {
    const auto count = timeout.count();
    if (count <= 0) {
        return "0s";
    }
    const unsigned long long ns = static_cast<unsigned long long>(count) * 1000000ULL;
    if (ns < 1000000000ULL) {
        return std::to_string(count) + "ms";
    }
    unsigned long long frac = ns % 1000000000ULL;
    std::string fraction;
    if (frac != 0) {
        char digits[9];
        for (int i = 8; i >= 0; --i) {
            digits[i] = static_cast<char>('0' + (frac % 10));
            frac /= 10;
        }
        int end = 9;
        while (end > 0 && digits[end - 1] == '0') {
            --end;
        }
        fraction.push_back('.');
        fraction.append(digits, digits + end);
    }
    const unsigned long long sec = ns / 1000000000ULL;
    const unsigned long long minutes_total = sec / 60;
    const unsigned long long seconds = sec % 60;
    if (minutes_total == 0) {
        return std::to_string(seconds) + fraction + "s";
    }
    const unsigned long long hours = minutes_total / 60;
    const unsigned long long minutes = minutes_total % 60;
    std::string out;
    if (hours > 0) {
        out += std::to_string(hours);
        out += 'h';
    }
    out += std::to_string(minutes);
    out += 'm';
    out += std::to_string(seconds);
    out += fraction;
    out += 's';
    return out;
}

std::string timeout_text(std::string_view what, std::string_view path,
                         std::chrono::milliseconds timeout, int fd, HoldersFn fn) {
    const Holders held = (fn != nullptr ? fn : lock_holders)(fd);
    // Go: "lock %s (%s) not acquired within %s; held by pids %s"
    // lockHolders returns "unknown", "none-visible", or the joined pids.
    const std::string holders = !held.why.empty() ? held.why : (held.pids.empty() ? "none-visible" : held.pids);
    std::string text = "lock ";
    text.append(what);
    text += " (";
    text.append(path);
    text += ") not acquired within ";
    text += go_duration(timeout);
    text += "; held by pids ";
    text += holders;
    return text;
}

} // namespace

Holders lock_holders(int fd) {
    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        return {{}, "unknown"};
    }
    std::ifstream locks("/proc/locks");
    if (!locks) {
        return {{}, "unknown"};
    }
    // A line is "1: FLOCK ADVISORY WRITE 1234 08:01:5678 0 EOF": fields[4] is
    // the pid, fields[5] "<major>:<minor>:<inode>". The inode is compared
    // numerically, not as the Go code's ":<ino>" suffix of the field, which
    // would also match a longer inode ending in the same digits.
    std::vector<std::string> pids;
    std::string line;
    while (std::getline(locks, line)) {
        std::vector<std::string> fields;
        std::size_t start = 0;
        while (start < line.size()) {
            const std::size_t end = line.find(' ', start);
            const std::size_t stop = end == std::string::npos ? line.size() : end;
            if (stop > start) {
                fields.push_back(line.substr(start, stop - start));
            }
            start = stop + 1;
        }
        if (fields.size() < 6 || fields[1] != "FLOCK") {
            continue;
        }
        const std::string &inode_field = fields[5];
        const std::size_t colon = inode_field.rfind(':');
        if (colon == std::string::npos) {
            continue;
        }
        const std::string inode_text = inode_field.substr(colon + 1);
        if (inode_text.empty() || inode_text.find_first_not_of("0123456789") != std::string::npos) {
            continue;
        }
        if (std::stoull(inode_text) != static_cast<unsigned long long>(st.st_ino) ||
            fields[4] == "-1") {
            continue;
        }
        pids.push_back(fields[4]);
    }
    std::string joined;
    for (const std::string &pid : pids) {
        if (!joined.empty()) {
            joined.push_back(',');
        }
        joined += pid;
    }
    return {joined, {}};
}

std::expected<void, IoError> lock_within(int fd, LockMode mode, std::chrono::milliseconds timeout,
                                         std::string_view what, std::string_view path,
                                         std::string *refusal, HoldersFn holders) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    const int how = mode_flag(mode);
    for (;;) {
        if (::flock(fd, how | LOCK_NB) == 0) {
            return {};
        }
        const int lock_errno = errno;
        if (lock_errno == EINTR) {
            if (std::chrono::steady_clock::now() < deadline) {
                continue;
            }
        } else if (lock_errno != EWOULDBLOCK) {
            return std::unexpected(IoError{lock_errno});
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            // ETIMEDOUT, not EWOULDBLOCK: "somebody holds it now" and "I
            // waited as long as I agreed to" are different answers to the
            // caller, and only the second one has a refusal text. The sentence
            // is the error, as in Go; REFUSAL is the same text for a caller
            // that already has an out-parameter.
            IoError err{ETIMEDOUT, timeout_text(what, path, timeout, fd, holders)};
            if (refusal != nullptr) {
                *refusal = err.text;
            }
            return std::unexpected(std::move(err));
        }
        const auto now = std::chrono::steady_clock::now();
        std::this_thread::sleep_until(
            now + std::min<std::chrono::steady_clock::duration>(kPollInterval, deadline - now));
    }
}

std::expected<ovl::sys::UniqueFd, IoError>
lock_verified(std::string_view path, LockMode mode, std::chrono::milliseconds timeout,
              std::string_view what, std::function<void(std::string_view path)> retry) {
    std::chrono::milliseconds backoff = kLeaseBackoff;
    const std::string path_copy(path);
    for (std::size_t attempt = 1;; ++attempt) {
        auto opened = ovl::sys::stdfs::open(path, O_CREAT | O_RDWR, 0600);
        if (!opened) {
            return std::unexpected(IoError{opened.error(),
                                           "open " + std::string(what) + " " + path_copy + ": " +
                                               go_path_error("open", path_copy, opened.error())});
        }
        {
            ovl::sys::UniqueFd file = std::move(*opened);
            // Pass the refusal through: a timeout's IoError.text is Go's
            // sentence, and dropping the pointer here used to discard it.
            std::string refusal;
            if (auto locked = lock_within(file.as_raw_fd(), mode, timeout, what, path, &refusal);
                !locked) {
                IoError err = locked.error();
                if (err.text.empty()) {
                    err.text = std::move(refusal);
                }
                return std::unexpected(std::move(err));
            }
            if (retry) {
                retry(path);
            }
            struct stat held {};
            struct stat current {};
            if (::fstat(file.as_raw_fd(), &held) == 0 && ::stat(path_copy.c_str(), &current) == 0 &&
                held.st_ino == current.st_ino && held.st_dev == current.st_dev) {
                return file;
            }
            // Lock released by FILE's destruction at the end of this block,
            // before the backoff sleep: a lock this attempt knows is on the
            // wrong inode must not keep a waiter out.
        }
        if (attempt == kLeaseAttempts) {
            return std::unexpected(IoError{ESTALE});
        }
        std::this_thread::sleep_for(backoff);
        backoff *= 2;
    }
}

} // namespace ws

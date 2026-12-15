// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine/ops.go writeAtomic (379-404). The order write, fsync,
// kill points, rename, directory fsync is the Go engine's, and it is what makes
// a kill leave either the old file or the new one.

#include "core/atomic_write.hpp"

#include <fcntl.h>

#include <cerrno>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <limits>
#include <random>
#include <string>

#include "core/killpoint.hpp"
#include "sys/io.hpp"
#include "sys/mod.hpp"
#include "sys/stdfs.hpp"

namespace ws {

namespace {

std::expected<void, IoError> fail(int errno_value, std::string text = {}) {
    return std::unexpected(IoError{errno_value, std::move(text)});
}

std::string path_error(std::string_view operation, const std::string &path, int error) {
    std::string text = std::strerror(error);
    if (!text.empty()) {
        text[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(text[0])));
    }
    return std::string(operation) + " " + path + ": " + text;
}

// The temporary's suffix: kTempDigits random decimal digits.
//
// Not mkstemp's "XXXXXX" template: the template has a fixed form of exactly
// six 'X', so a template written as ".<base>-NNNNNNNN" (the digits this name
// needs) is rejected with EINVAL -- measured on glibc 2.44, where mkstemp of
// "./.y-12345678" fails with EINVAL and only the "X" form succeeds, and where
// its replacement alphabet is alphanumeric, so a six-"X" suffix would not match
// the B6 row `state/.*-[0-9]*` either (3999 of 4000 suffixes held a letter).
// mkstemps' template is ".XXXXXX<suffix>", the wrong order for the Go shape.
// The digits are generated here and the file created with O_CREAT|O_EXCL,
// which creates it if and only if the name is new.
std::expected<ovl::sys::UniqueFd, IoError> create_temp(std::string &name) {
    static std::random_device entropy;
    static std::mt19937_64 rng(entropy());
    std::uniform_int_distribution<uint64_t> digit(0, 9);
    const std::size_t stem = name.size();

    constexpr int kAttempts = 64;
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        for (std::size_t i = 0; i < kTempDigits; ++i) {
            name.push_back(static_cast<char>('0' + digit(rng)));
        }
        auto fd = ovl::sys::stdfs::open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd) {
            return std::move(*fd);
        }
        if (fd.error() != EEXIST) {
            return std::unexpected(IoError{fd.error(), path_error("open", name, fd.error())});
        }
        name.resize(stem);
    }
    // Every candidate was taken: a directory full of a concurrent writer's
    // temporaries. A refusal of this attempt, not of the operation.
    return std::unexpected(IoError{EEXIST});
}

std::string directory_of(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    if (slash == std::string_view::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return std::string(path.substr(0, slash));
}

std::string_view basename_of(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

} // namespace

std::expected<void, IoError> atomic_write(std::string_view path, std::string_view bytes,
                                          uint32_t mode) {
    if (path.empty()) {
        return fail(ENOENT);
    }
    if (bytes.size() > static_cast<std::size_t>(std::numeric_limits<ssize_t>::max())) {
        return fail(EINVAL);
    }
    const std::string dir = directory_of(path);
    const std::string_view base = basename_of(path);

    std::string temp_name = dir;
    if (temp_name.back() != '/') {
        temp_name.push_back('/');
    }
    temp_name.push_back('.');
    temp_name.append(base);
    temp_name.push_back('-');

    auto created = create_temp(temp_name);
    if (!created) {
        return std::unexpected(created.error());
    }
    ovl::sys::UniqueFd fd = std::move(*created);
    const std::string name = temp_name;
    // Every failure below removes the temporary: a leftover would be
    // indistinguishable from a kill's leftover, which the sweep keeps for a
    // minute before removing it.
    auto abandon = [&name, &fd](std::string_view operation, int errno_value) -> std::expected<void, IoError> {
        fd.reset();
        (void)ovl::sys::stdfs::remove_file(name);
        return fail(errno_value, path_error(operation, name, errno_value));
    };

    // Mode: the temp file is created 0600, as os.CreateTemp does; a wider mode
    // is only for a file two processes of the same project read (the copy under
    // the lock).
    if (::fchmod(fd.as_raw_fd(), static_cast<mode_t>(mode)) != 0) {
        return abandon("write", errno);
    }
    if (auto w = ovl::sys::stdfs::write_all(fd.as_raw_fd(), bytes); !w) {
        return abandon("write", w.error());
    }
    if (auto s = ovl::sys::fsync(fd.as_raw_fd()); !s) {
        return abandon("sync", s.error().err);
    }
    // Closed before the rename, as Go's file.Close(): a temporary still open
    // across the rename would be one nobody writes.
    const int raw = fd.into_raw();
    if (::close(raw) != 0) {
        const int close_errno = errno;
        (void)ovl::sys::stdfs::remove_file(name);
        return fail(close_errno, path_error("close", name, close_errno));
    }

    WS_KILL_POINT("atomic-temp");
    // The dynamic half of the pair the engine exports as one name
    // "atomic-temp:<base>" (CPPD-CRASH section 1.3): a literal concatenation,
    // which the source scanner must be taught.
    std::string per_base = "atomic-temp:";
    per_base.append(base);
    ::ws::testhook::die(per_base);

    if (auto r = ovl::sys::stdfs::rename(name, path); !r) {
        fd.reset();
        (void)ovl::sys::stdfs::remove_file(name);
        return fail(r.error(), path_error("rename", name, r.error()));
    }
    // The rename is published. A failed directory fsync is still reported: a
    // crash now may lose the name, although the file itself is the new one.
    if (auto d = ovl::sys::sync_dir(dir); !d) {
        const int error = d.error().err;
        return std::unexpected(IoError{error, path_error("sync", dir, error)});
    }
    return {};
}

} // namespace ws

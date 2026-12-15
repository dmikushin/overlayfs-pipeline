// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/workspace_cache.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>

#include "core/control_client.hpp"
#include "core/json_go.hpp"
#include "core/sysx.hpp"
#include "core/workspace_record.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

bool workspace_name(std::string_view name) {
    if (name.empty() || name.size() > 48 || name.front() < 'a' || name.front() > 'z') {
        return false;
    }
    for (const char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
    }
    return true;
}

std::string quoted(std::string_view value) { return '"' + std::string(value) + '"'; }

std::string go_errno_text(int value) {
    std::string text = std::strerror(value);
    if (!text.empty()) {
        text.front() = static_cast<char>(std::tolower(static_cast<unsigned char>(text.front())));
    }
    return text;
}

std::expected<void, IoError> mkdir_all_0700(const std::string &path) {
    for (std::size_t i = 1; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != '/') {
            continue;
        }
        if (i == 1 && path[0] == '/') {
            continue;
        }
        const std::string prefix = path.substr(0, i);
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

std::expected<std::string, IoError> resolved_socket(std::string_view socket) {
    char *resolved = ::realpath(std::string(socket).c_str(), nullptr);
    if (resolved == nullptr) {
        return std::unexpected(IoError{errno});
    }
    std::string value(resolved);
    std::free(resolved);
    return value;
}

std::expected<struct stat, IoError> stat_socket(std::string_view socket) {
    struct stat st {};
    if (::stat(std::string(socket).c_str(), &st) != 0) {
        return std::unexpected(IoError{errno, "workspace: cache create: socket " + std::string(socket) +
                                                 " is unavailable: " + go_errno_text(errno)});
    }
    if (!S_ISSOCK(st.st_mode)) {
        return std::unexpected(IoError{0, "workspace: cache create: " + std::string(socket) + " is not a Unix socket"});
    }
    auto real = resolved_socket(socket);
    const std::string configured_control = sysx::get_env("BUILD_SNAPSHOTTER_CONTROL");
    for (const std::string_view control : {std::string_view(configured_control), control::kLiveSocket}) {
        if (control.empty()) {
            continue;
        }
        auto resolved_control = resolved_socket(control);
        bool same = real && resolved_control && *real == *resolved_control;
        struct stat control_st {};
        if (!same && ::stat(std::string(control).c_str(), &control_st) == 0) {
            same = control_st.st_dev == st.st_dev && control_st.st_ino == st.st_ino;
        }
        if (same) {
            return std::unexpected(IoError{0, "workspace: cache create: " + std::string(socket) +
                                                  " is the storage service's control socket " + std::string(control) +
                                                  "; a cache must be a separate service's socket"});
        }
    }
    return st;
}

} // namespace

std::expected<std::string, IoError> workspace_cache_path(std::string_view name) {
    auto base = workspace_state_home();
    if (!base) {
        return std::unexpected(base.error());
    }
    const std::string dir = *base + "/overlayfs-pipeline/caches";
    if (auto made = mkdir_all_0700(dir); !made) {
        return std::unexpected(made.error());
    }
    return dir + "/" + std::string(name) + ".json";
}

std::expected<std::string, IoError> workspace_cache_create(std::string_view name, std::string_view socket) {
    static constexpr std::string_view rule = "^[a-z0-9][a-z0-9-]{0,47}$";
    if (!workspace_name(name)) {
        return std::unexpected(IoError{0, "workspace: cache name " + quoted(name) + " must match " + std::string(rule)});
    }
    auto path = workspace_cache_path(name);
    if (!path) {
        return std::unexpected(path.error());
    }
    auto st = stat_socket(socket);
    if (!st) {
        return std::unexpected(st.error());
    }
    auto resolved = resolved_socket(socket);
    if (!resolved) {
        return std::unexpected(resolved.error());
    }
    const int fd = ::open(path->c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno == EEXIST) {
            return std::unexpected(IoError{errno, "workspace: cache " + std::string(name) + " already exists (" + *path + ")"});
        }
        return std::unexpected(IoError{errno});
    }
    std::vector<json::Value> inode;
    inode.push_back(json::Value::number(std::to_string(static_cast<uint64_t>(st->st_dev))));
    inode.push_back(json::Value::number(std::to_string(static_cast<uint64_t>(st->st_ino))));
    const std::string data = json::Value::object({{"name", json::Value::string(std::string(name))},
                                                  {"socket", json::Value::string(*resolved)},
                                                  {"inode", json::Value::array(std::move(inode))}})
                                 .dump() +
                             "\n";
    const ssize_t written = ::write(fd, data.data(), data.size());
    const int write_errno = written == static_cast<ssize_t>(data.size()) ? 0 : (written < 0 ? errno : EIO);
    const int close_errno = ::close(fd) == 0 ? 0 : errno;
    if (write_errno != 0) {
        return std::unexpected(IoError{write_errno});
    }
    if (close_errno != 0) {
        return std::unexpected(IoError{close_errno});
    }
    return "cache " + std::string(name) + " -> " + *resolved + "\n";
}

std::expected<std::string, IoError> workspace_cache_rm(std::string_view name) {
    auto path = workspace_cache_path(name);
    if (!path) {
        return std::unexpected(path.error());
    }
    if (::unlink(path->c_str()) != 0) {
        if (errno == ENOENT) {
            return std::unexpected(IoError{errno, "workspace: cache " + std::string(name) + " does not exist"});
        }
        return std::unexpected(IoError{errno});
    }
    return "cache " + std::string(name) + " removed\n";
}

} // namespace ws

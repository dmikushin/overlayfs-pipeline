// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/workspace_cache.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "core/control_client.hpp"
#include "core/control_protocol.hpp"
#include "core/json_go.hpp"
#include "core/path_util.hpp"
#include "core/sysx.hpp"
#include "core/workspace_record.hpp"

namespace ws {
namespace {

std::string errno_text(int error) {
    std::string text = std::strerror(error);
    if (!text.empty()) text.front() = static_cast<char>(std::tolower(static_cast<unsigned char>(text.front())));
    return text;
}

std::string path_error(std::string_view op, std::string_view path, int error) {
    return std::string(op) + " " + std::string(path) + ": " + errno_text(error);
}

bool cache_name_ok(std::string_view name) {
    if (name.empty() || name.size() > 48 || !((name.front() >= 'a' && name.front() <= 'z') || (name.front() >= '0' && name.front() <= '9'))) return false;
    for (char c : name) if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) return false;
    return true;
}

std::expected<std::string, IoError> eval_symlinks(std::string_view path) {
    char *value = ::realpath(std::string(path).c_str(), nullptr);
    if (value == nullptr) return std::unexpected(IoError{errno, path_error("eval symlinks", path, errno)});
    std::string resolved(value);
    std::free(value);
    // filepath.EvalSymlinks preserves a relative input's relativity, after
    // resolving links and cleaning its components.
    if (!path.empty() && path.front() != '/') {
        std::error_code ec;
        const auto relative = std::filesystem::relative(resolved, std::filesystem::current_path(ec), ec);
        if (!ec) return relative.string();
    }
    return resolved;
}

std::expected<struct stat, IoError> cache_socket_stat(std::string_view socket) {
    struct stat st {};
    if (::stat(std::string(socket).c_str(), &st) != 0) {
        return std::unexpected(IoError{errno, "workspace: cache create: socket " + std::string(socket) +
                                                 " is unavailable: " + errno_text(errno)});
    }
    if (!S_ISSOCK(st.st_mode)) return std::unexpected(IoError{0, "workspace: cache create: " + std::string(socket) + " is not a Unix socket"});
    auto real = eval_symlinks(socket);
    const std::string configured = sysx::get_env("BUILD_SNAPSHOTTER_CONTROL");
    for (std::string_view control : {std::string_view(configured), control::kLiveSocket}) {
        if (control.empty()) continue;
        auto other = eval_symlinks(control);
        bool same = real && other && *real == *other;
        struct stat control_st {};
        if (!same && ::stat(std::string(control).c_str(), &control_st) == 0) same = st.st_dev == control_st.st_dev && st.st_ino == control_st.st_ino;
        if (same) return std::unexpected(IoError{0, "workspace: cache create: " + std::string(socket) +
            " is the storage service's control socket " + std::string(control) + "; a cache must be a separate service's socket"});
    }
    return st;
}

} // namespace

std::expected<std::string, IoError> workspace_cache_path(std::string_view name) {
    auto home = workspace_state_home();
    if (!home) return std::unexpected(home.error());
    const std::string pipeline = join_path(*home, "overlayfs-pipeline");
    if (auto made = mkdir_all_0700(pipeline); !made) {
        return std::unexpected(IoError{made.error().errno_value, path_error("mkdir", pipeline, made.error().errno_value)});
    }
    const std::string dir = join_path(pipeline, "caches");
    if (auto made = mkdir_all_0700(dir); !made) {
        return std::unexpected(IoError{made.error().errno_value, path_error("mkdir", dir, made.error().errno_value)});
    }
    return join_path(dir, std::string(name) + ".json");
}

std::expected<std::string, IoError> workspace_cache_create(std::string_view name, std::string_view socket) {
    if (!cache_name_ok(name)) return std::unexpected(IoError{0, "workspace: cache name " + control::go_quote(name) + " must match ^[a-z0-9][a-z0-9-]{0,47}$"});
    auto path = workspace_cache_path(name);
    if (!path) return std::unexpected(path.error());
    auto st = cache_socket_stat(socket);
    if (!st) return std::unexpected(st.error());
    auto resolved = eval_symlinks(socket);
    if (!resolved) return std::unexpected(resolved.error());
    const int fd = ::open(path->c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno == EEXIST) return std::unexpected(IoError{errno, "workspace: cache " + std::string(name) + " already exists (" + *path + ")"});
        return std::unexpected(IoError{errno, path_error("open", *path, errno)});
    }
    const auto data = json::Value::object({{"name", json::Value::string(std::string(name))}, {"socket", json::Value::string(*resolved)},
        {"inode", json::Value::array({json::Value::number(std::to_string(static_cast<uint64_t>(st->st_dev))), json::Value::number(std::to_string(static_cast<uint64_t>(st->st_ino)))})}}).dump() + "\n";
    const ssize_t wrote = ::write(fd, data.data(), data.size());
    const int saved = wrote == static_cast<ssize_t>(data.size()) ? 0 : (wrote < 0 ? errno : EIO);
    (void)::close(fd);
    if (saved) return std::unexpected(IoError{saved, path_error("write", *path, saved)});
    return "cache " + std::string(name) + " -> " + *resolved + "\n";
}

std::expected<std::string, IoError> workspace_cache_rm(std::string_view name) {
    auto path = workspace_cache_path(name);
    if (!path) return std::unexpected(path.error());
    if (::remove(path->c_str()) != 0) {
        if (errno == ENOENT) return std::unexpected(IoError{errno, "workspace: cache " + std::string(name) + " does not exist"});
        return std::unexpected(IoError{errno, path_error("remove", *path, errno)});
    }
    return "cache " + std::string(name) + " removed\n";
}

} // namespace ws

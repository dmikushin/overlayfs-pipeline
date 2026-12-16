// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/workspace_cache.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "core/control_client.hpp"
#include "core/control_config.hpp"
#include "core/control_protocol.hpp"
#include "core/folder_lifecycle.hpp"
#include "core/json_go.hpp"
#include "core/path_util.hpp"
#include "core/sysx.hpp"
#include "core/workspace_record.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

std::expected<std::string, IoError> eval_symlinks(std::string_view path) {
    char *value = ::realpath(std::string(path).c_str(), nullptr);
    if (value == nullptr) return std::unexpected(IoError{errno, go_path_error("eval symlinks", path, errno)});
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

// workspaceStatSocket (workspace.go:254-280): SOCK is a Unix socket and none
// of the control sockets, compared by resolved path or device+inode. WHERE is
// the caller's context in Go's sentences ("cache create", "<file>: cache NAME").
std::expected<struct stat, IoError> cache_socket_stat(std::string_view socket, std::string_view where) {
    struct stat st {};
    if (::stat(std::string(socket).c_str(), &st) != 0) {
        return std::unexpected(IoError{errno, "workspace: " + std::string(where) + ": socket " + std::string(socket) +
                                                 " is unavailable: " + go_errno_text(errno)});
    }
    if (!S_ISSOCK(st.st_mode)) {
        return std::unexpected(IoError{0, "workspace: " + std::string(where) + ": " + std::string(socket) + " is not a Unix socket"});
    }
    auto real = eval_symlinks(socket);
    if (!real) {
        std::string absolute(socket);
        if (absolute.empty() || absolute.front() != '/') {
            std::error_code ec;
            const auto base = std::filesystem::current_path(ec);
            if (!ec) absolute = (base / absolute).lexically_normal().string();
        }
        real = absolute;
    }
    const std::string configured = sysx::get_env("BUILD_SNAPSHOTTER_CONTROL");
    for (std::string_view control : {std::string_view(configured), control::kLiveSocket}) {
        if (control.empty()) continue;
        auto other = eval_symlinks(control);
        bool same = other && *real == *other;
        struct stat control_st {};
        if (!same && ::stat(std::string(control).c_str(), &control_st) == 0) same = st.st_dev == control_st.st_dev && st.st_ino == control_st.st_ino;
        if (same) return std::unexpected(IoError{0, "workspace: " + std::string(where) + ": " + std::string(socket) +
            " is the storage service's control socket " + std::string(control) + "; a cache must be a separate service's socket"});
    }
    return st;
}

std::expected<struct stat, IoError> cache_socket_stat_create(std::string_view socket) {
    return cache_socket_stat(socket, "cache create");
}

// The uint64 text strconv.ParseUint(text, 10, 64) reads: digits only.
bool uint64_takes(std::string_view text) {
    if (text.empty()) return false;
    unsigned __int128 magnitude = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') return false;
        magnitude = magnitude * 10 + static_cast<unsigned>(ch - '0');
        if (magnitude > static_cast<unsigned __int128>(UINT64_MAX)) return false;
    }
    return true;
}

uint64_t uint64_value(std::string_view text) {
    uint64_t magnitude = 0;
    for (const char ch : text) magnitude = magnitude * 10 + static_cast<uint64_t>(ch - '0');
    return magnitude;
}

// A cache registry record: workspaceCacheRecord (workspace.go:90-94). The
// decode follows Go's encoding/json: unknown keys are ignored, keys match the
// struct's JSON names exactly or case-insensitively, null leaves a field, and
// the first wrong-typed value fails with encoding/json's sentence.
struct CacheRecord {
    std::string name;
    std::string socket;
    uint64_t inode[2] = {0, 0};
};

bool cache_key_is(std::string_view key, std::string_view name) {
    if (key == name) return true;
    if (key.size() != name.size()) return false;
    for (std::size_t i = 0; i < key.size(); ++i) {
        char a = key[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + ('a' - 'A'));
        if (a != name[i]) return false;
    }
    return true;
}

bool decode_cache_record(std::string_view data, CacheRecord &rec, std::string &error) {
    std::vector<std::pair<std::string, JsonMember>> members;
    if (!go_json_members(data, "engine.workspaceCacheRecord", members, error)) {
        return false;
    }
    for (const auto &[key, member] : members) {
        if (cache_key_is(key, "name") || cache_key_is(key, "socket")) {
            if (member.kind == "null") continue;
            if (member.kind != "string") {
                const std::string field = cache_key_is(key, "name") ? "name" : "socket";
                error = "json: cannot unmarshal " + member.kind + " into Go struct field workspaceCacheRecord." +
                        field + " of type string";
                return false;
            }
            (cache_key_is(key, "name") ? rec.name : rec.socket) = member.text;
        } else if (cache_key_is(key, "inode")) {
            if (member.kind == "null") continue;
            if (member.kind != "array") {
                error = "json: cannot unmarshal " + member.kind +
                        " into Go struct field workspaceCacheRecord.inode of type [2]uint64";
                return false;
            }
            for (std::size_t i = 0; i < member.items.size() && i < 2; ++i) {
                const JsonMember &item = member.items[i];
                if (item.kind == "null") continue;
                if (item.kind != "number" || !uint64_takes(item.text)) {
                    const std::string what = item.kind == "number" ? "number " + item.text : item.kind;
                    error = "json: cannot unmarshal " + what + " into workspaceCacheRecord.inode." +
                            std::to_string(i) + " of type uint64";
                    return false;
                }
                rec.inode[i] = uint64_value(item.text);
            }
        }
    }
    return true;
}

} // namespace

std::expected<std::string, IoError> workspace_cache_path(std::string_view name) {
    auto home = workspace_state_home();
    if (!home) return std::unexpected(home.error());
    const std::string pipeline = join_path(*home, "overlayfs-pipeline");
    if (auto made = mkdir_all_0700(pipeline); !made) {
        return std::unexpected(IoError{made.error().errno_value, go_path_error("mkdir", pipeline, made.error().errno_value)});
    }
    const std::string dir = join_path(pipeline, "caches");
    if (auto made = mkdir_all_0700(dir); !made) {
        return std::unexpected(IoError{made.error().errno_value, go_path_error("mkdir", dir, made.error().errno_value)});
    }
    return join_path(dir, std::string(name) + ".json");
}

std::expected<std::string, IoError> workspace_cache_create(std::string_view name, std::string_view socket) {
    if (!folder_id_ok(name)) return std::unexpected(IoError{0, "workspace: cache name " + go_quote(name) + " must match " + std::string(kFolderIdPattern)});
    auto path = workspace_cache_path(name);
    if (!path) return std::unexpected(path.error());
    auto st = cache_socket_stat_create(socket);
    if (!st) return std::unexpected(st.error());
    auto resolved = eval_symlinks(socket);
    if (!resolved) return std::unexpected(resolved.error());
    const int fd = ::open(path->c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno == EEXIST) return std::unexpected(IoError{errno, "workspace: cache " + std::string(name) + " already exists (" + *path + ")"});
        return std::unexpected(IoError{errno, go_path_error("open", *path, errno)});
    }
    const auto data = json::Value::object({{"name", json::Value::string(std::string(name))}, {"socket", json::Value::string(*resolved)},
        {"inode", json::Value::array({json::Value::number(std::to_string(static_cast<uint64_t>(st->st_dev))), json::Value::number(std::to_string(static_cast<uint64_t>(st->st_ino)))})}}).dump() + "\n";
    const ssize_t wrote = ::write(fd, data.data(), data.size());
    const int saved = wrote == static_cast<ssize_t>(data.size()) ? 0 : (wrote < 0 ? errno : EIO);
    (void)::close(fd);
    if (saved) return std::unexpected(IoError{saved, go_path_error("write", *path, saved)});
    return "cache " + std::string(name) + " -> " + *resolved + "\n";
}

std::expected<std::string, IoError> workspace_cache_rm(std::string_view name) {
    auto path = workspace_cache_path(name);
    if (!path) return std::unexpected(path.error());
    if (::remove(path->c_str()) != 0) {
        if (errno == ENOENT) return std::unexpected(IoError{errno, "workspace: cache " + std::string(name) + " does not exist"});
        return std::unexpected(IoError{errno, go_path_error("remove", *path, errno)});
    }
    return "cache " + std::string(name) + " removed\n";
}

std::expected<std::string, IoError> workspace_cache_socket(std::string_view name, std::string_view where) {
    auto path = workspace_cache_path(name);
    if (!path) return std::unexpected(path.error());
    auto bytes = ovl::sys::stdfs::read(*path);
    if (!bytes) {
        const int err = bytes.error();
        if (err == ENOENT) {
            return std::unexpected(IoError{err, "workspace: " + std::string(where) + ": cache " + std::string(name) +
                                                    " does not exist (workspace cache create)"});
        }
        return std::unexpected(IoError{err, go_path_error(err == EISDIR ? "read" : "open", *path, err)});
    }
    const std::string data(reinterpret_cast<const char *>(bytes->data()), bytes->size());
    CacheRecord rec;
    std::string decode_error;
    if (!decode_cache_record(data, rec, decode_error)) {
        return std::unexpected(IoError{0, "workspace: " + std::string(where) + ": cache " + std::string(name) +
                                              ": parse " + *path + ": " + decode_error});
    }
    const std::string socket_where = std::string(where) + ": cache " + std::string(name);
    auto st = cache_socket_stat(rec.socket, socket_where);
    if (!st) return std::unexpected(st.error());
    auto resolved = eval_symlinks(rec.socket);
    const std::string resolved_path = resolved ? *resolved : rec.socket;
    if (resolved_path != rec.socket || static_cast<uint64_t>(st->st_dev) != rec.inode[0] ||
        static_cast<uint64_t>(st->st_ino) != rec.inode[1]) {
        return std::unexpected(IoError{0, "workspace: " + std::string(where) + ": cache " + std::string(name) + ": " +
                                              rec.socket +
                                              " is no longer the socket recorded by cache create; create the cache again"});
    }
    return rec.socket;
}

} // namespace ws

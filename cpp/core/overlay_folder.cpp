// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/overlay_folder.hpp"

#include "core/folder_fuse.hpp"
#include "core/path_util.hpp"
#include "core/reaper.hpp"
#include "core/sysx.hpp"

#include <sys/stat.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "sys/process.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

IoError fail(int err, std::string text) { return IoError(err, std::move(text)); }

std::expected<void, IoError> mkdir_0700(const std::string &path) {
    if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) {
        return std::unexpected(fail(errno, "overlay_folder: mkdir " + path + " failed (" + std::strerror(errno) + ")"));
    }
    if (::chmod(path.c_str(), 0700) != 0) {
        return std::unexpected(fail(errno, "overlay_folder: chmod " + path + " failed (" + std::strerror(errno) + ")"));
    }
    return {};
}

std::expected<void, IoError> mkdir_0755(const std::string &path) {
    if (path.empty()) {
        return {};
    }
    if (::mkdir(path.c_str(), 0755) != 0 && errno != EEXIST) {
        return std::unexpected(fail(errno, "overlay_folder: mkdir " + path + " failed (" + std::strerror(errno) + ")"));
    }
    return {};
}

std::expected<void, IoError> setfacl_session(const std::string &path, int uid) {
    const std::string spec = "u:" + std::to_string(uid) + ":x";
    auto child = sysx::spawn_piped_session("/usr/bin/setfacl", {"-m", spec, path}, {}, "/");
    if (!child) {
        return std::unexpected(fail(child.error(), "folder: setfacl on " + path + ": spawn failed"));
    }
    child->stdin_write.reset();
    auto err_bytes = ovl::sys::stdfs::read_to_end(child->stderr_read.as_raw_fd());
    (void)ovl::sys::stdfs::read_to_end(child->stdout_read.as_raw_fd());
    auto status = ovl::sys::wait(child->pid);
    if (!status) {
        return std::unexpected(fail(status.error(), "folder: setfacl on " + path + ": wait failed"));
    }
    if (*status != 0) {
        std::string err;
        if (err_bytes) {
            err.assign(reinterpret_cast<const char *>(err_bytes->data()), err_bytes->size());
        }
        return std::unexpected(fail(EPERM, "folder: setfacl on " + path + ": exit " + std::to_string(*status) + ": " + err));
    }
    return {};
}

} // namespace

bool overlay_kind(const FolderRecord &record) { return record.kind == kOverlayKind; }

bool overlay_agent_git() { return false; }

std::string overlay_classifier_options(const FolderRecord &record) {
    const std::string repo = record.git ? record.git->repo : std::string();
    return folder_classifier_options(record.store, repo, record.id);
}

std::int64_t overlay_stamp(const FolderRecord &record) { return folder_stamp(record); }

OverlayPass overlay_tick(const FolderRecord &record) { return OverlayPass{record.id, std::string(kOverlayKind)}; }

OverlayRestore overlay_restore_lost(const FolderRecord &record, std::string_view why) {
    OverlayRestore out;
    out.id = record.id;
    out.kind = std::string(kOverlayKind);
    out.restore = "deferred: an overlay folder has no shadow to rebuild it from yet (O4); its store went with " +
                  std::string(why);
    return out;
}

std::expected<std::string, IoError> overlay_prepare(const FolderRecord &record) {
    for (const char *name : {"upper", "work", "trash"}) {
        if (auto made = mkdir_0700(join_path(record.store, name)); !made) {
            return std::unexpected(made.error());
        }
    }
    if (!record.parent.empty()) {
        const std::string root = std::filesystem::path(record.parent).parent_path().string();
        struct stat st {};
        if (::stat(root.c_str(), &st) != 0) {
            return std::unexpected(fail(errno, "folder: the folders directory " + root +
                                                   " is missing (the service's unit creates it at start): " +
                                                   std::strerror(errno)));
        }
        if (auto made = mkdir_0700(record.parent); !made) {
            return std::unexpected(made.error());
        }
        if (auto acl = setfacl_session(record.parent, static_cast<int>(record.owner_uid)); !acl) {
            return std::unexpected(acl.error());
        }
        if (auto made = mkdir_0755(record.mount); !made) {
            return std::unexpected(made.error());
        }
    }
    return std::string("{\"mode\":\"prepare\",\"written\":[]}\n");
}

std::expected<void, IoError> overlay_agent_git_request(const FolderRecord &record, std::string_view op) {
    const auto refuse = [&](const std::string &why) {
        return fail(EPERM, "agent channel of folder " + record.id + " (proxy in daemon pid " +
                               std::to_string(sysx::get_pid()) + "): " + why);
    };
    if (record.kind != "" && record.kind != "git" && record.kind != kOverlayKind) {
        return std::unexpected(refuse("folder " + record.id + ": its record names kind \"" + record.kind +
                                      "\", and this release knows only \"git\" and \"overlay\""));
    }
    const bool agent_git = record.kind.empty() || record.kind == "git";
    if (!agent_git && (op == "explain" || op == "sync")) {
        return std::unexpected(refuse("\"" + std::string(op) +
                                      "\" needs a repository, and this folder is a " + record.kind +
                                      " folder: its base is not one (status, ls and undelete do not)"));
    }
    return {};
}

} // namespace ws

// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/archive_snapshot.hpp"

#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

#include <cerrno>
#include <fstream>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/archive_transient.hpp"
#include "core/handover.hpp"
#include "core/killpoint.hpp"
#include "core/mount_worker.hpp"
#include "core/path_util.hpp"
#include "core/snapshot_chain.hpp"

namespace ws {
namespace {

IoError error(int number, std::string text) { return IoError{number, std::move(text)}; }

std::expected<std::vector<SnapMount>, IoError> fork_mounts(std::vector<SnapMount> mounts) {
    for (SnapMount &mount : mounts) {
        if (mount.type != "overlay") continue;
        std::vector<std::string> options;
        bool lower = false;
        for (const std::string &option : mount.options) {
            if (option.starts_with("lowerdir=") || option.starts_with("upperdir=") || option.starts_with("workdir=")) {
                options.push_back(option);
                lower = lower || option.starts_with("lowerdir=");
            }
        }
        if (!lower) {
            return std::unexpected(error(EINVAL, "verification folder: an overlay mount without lowerdir"));
        }
        options.push_back("verify_cost");
        mount.type = "fuse-overlayfs-fork";
        mount.source = WS_FUSE_BIN;
        mount.options = std::move(options);
    }
    return mounts;
}

class ArchiveCleanup {
public:
    ArchiveCleanup(const Layout &layout, std::string id, std::string partial)
        : layout_(layout), id_(std::move(id)), partial_(std::move(partial)) {}
    ArchiveCleanup(const ArchiveCleanup &) = delete;
    ArchiveCleanup &operator=(const ArchiveCleanup &) = delete;
    ArchiveCleanup(ArchiveCleanup &&other)
        : layout_(std::move(other.layout_)), id_(std::move(other.id_)), partial_(std::move(other.partial_)) {
        other.id_.clear();
        other.partial_.clear();
    }
    ArchiveCleanup &operator=(ArchiveCleanup &&other) {
        if (this != &other) {
            cleanup();
            layout_ = std::move(other.layout_);
            id_ = std::move(other.id_);
            partial_ = std::move(other.partial_);
            other.id_.clear();
            other.partial_.clear();
        }
        return *this;
    }
    ~ArchiveCleanup() { cleanup(); }

private:
    void cleanup() {
        if (partial_.empty() || id_.empty()) {
            return;
        }
        if (::unlink(partial_.c_str()) != 0 && errno != ENOENT) {
            return;
        }
        (void)remove_archive_journal(layout_, id_);
    }

    Layout layout_;
    std::string id_;
    std::string partial_;
};
static_assert(!std::is_copy_constructible_v<ArchiveCleanup>);
static_assert(!std::is_copy_assignable_v<ArchiveCleanup>);

std::expected<std::string, IoError> digest_file(std::string_view path) {
    std::ifstream file(std::string(path), std::ios::binary);
    if (!file) {
        return std::unexpected(error(errno, "open " + std::string(path) + ": " + go_errno_text(errno)));
    }
    std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (file.bad()) {
        return std::unexpected(error(EIO, "read " + std::string(path) + ": input/output error"));
    }
    return handover::sha256_hex(bytes);
}

} // namespace

std::expected<ArchiveResult, IoError> archive_snapshot(const Layout &layout, SnapshotStore &store,
                                                       const ArchiveAdmissionConfig &admission,
                                                       const ArchiveHeadroom &headroom, std::string_view name,
                                                       std::string_view output,
                                                       std::chrono::milliseconds lock_timeout) {
    if (output.empty() || output.front() != '/') {
        return std::unexpected(error(EINVAL, "archive requires an absolute -o path"));
    }
    struct stat exists {};
    if (::lstat(std::string(output).c_str(), &exists) == 0) {
        return std::unexpected(error(EEXIST, "archive: " + std::string(output) + " exists; refusing to overwrite"));
    }
    if (errno != ENOENT) {
        return std::unexpected(error(errno, "lstat " + std::string(output) + ": " + go_errno_text(errno)));
    }
    auto transient = ArchiveTransient::create(layout, store, "arch", lock_timeout);
    if (!transient) {
        return std::unexpected(transient.error());
    }
    auto maint = lock_maintenance_shared(layout, lock_timeout);
    if (!maint) {
        return std::unexpected(maint.error());
    }
    auto source = snapshot_depth(store, name);
    if (!source) {
        return std::unexpected(error(source.error().errno_value, "archive \"" + std::string(name) + "\": " + source.error().text));
    }
    auto usage = chain_usage(store, source->source);
    if (!usage) {
        return std::unexpected(error(usage.error().errno_value, "archive \"" + std::string(name) + "\": " + usage.error().text));
    }
    const std::string output_path(output);
    const std::size_t slash = output_path.rfind('/');
    const std::string directory = slash == 0 ? "/" : output_path.substr(0, slash);
    struct stat root {}, destination {};
    if (::stat(admission.root.c_str(), &root) != 0) {
        return std::unexpected(error(errno, "stat " + admission.root + ": " + go_errno_text(errno)));
    }
    if (::stat(directory.c_str(), &destination) != 0) {
        return std::unexpected(error(errno, "inspect archive directory " + directory + ": " + go_errno_text(errno)));
    }
    uint64_t destination_available = 0;
    if (root.st_dev != destination.st_dev) {
        struct statfs fs {};
        if (::statfs(directory.c_str(), &fs) != 0) {
            return std::unexpected(error(errno, "statfs " + directory + ": " + go_errno_text(errno)));
        }
        destination_available = static_cast<uint64_t>(fs.f_bavail) * static_cast<uint64_t>(fs.f_bsize);
    }
    if (const std::string refusal = archive_space_refusal(headroom, admission, *usage, root.st_dev == destination.st_dev,
                                                           directory, destination_available);
        !refusal.empty()) {
        return std::unexpected(error(0, refusal));
    }
    auto mounts = store.view(transient->id() + "-view", source->source);
    maint->reset();
    if (!mounts) {
        return std::unexpected(error(mounts.error().errno_value,
                                     "archive \"" + std::string(name) + "\": view: " + mounts.error().text));
    }
    transient->track(transient->id() + "-view");
    auto forked = fork_mounts(std::move(*mounts));
    if (!forked) {
        return std::unexpected(forked.error());
    }
    const std::string partial = std::string(output) + ".partial-" + transient->id();
    if (auto journal = write_archive_journal(layout, transient->id(), partial); !journal) {
        return std::unexpected(error(journal.error().errno_value,
                                     "archive \"" + std::string(name) + "\": journal: " + journal.error().text));
    }
    ArchiveCleanup cleanup(layout, transient->id(), partial);
    const int status = run_mount_worker(transient->mountpoint(), *forked,
                                        {"tar", "--numeric-owner", "--xattrs", "--acls", "-cf", partial, "."},
                                        transient->lease_fd());
    if (status != 0) {
        return std::unexpected(error(status, "archive \"" + std::string(name) + "\": tar: exit status " +
                                                    std::to_string(status)));
    }
    auto digest = digest_file(partial);
    if (!digest) {
        return std::unexpected(digest.error());
    }
    WS_KILL_POINT("archive-partial");
    if (::link(partial.c_str(), std::string(output).c_str()) != 0) {
        return std::unexpected(error(errno, "archive: publish " + std::string(output) + ": " + go_errno_text(errno)));
    }
    return ArchiveResult{std::move(*digest), std::string(output), source->source};
}

} // namespace ws

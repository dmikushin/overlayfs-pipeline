// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/restore_snapshot.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include "core/archive_transient.hpp"
#include "core/lock.hpp"
#include "core/mount_worker.hpp"
#include "core/path_util.hpp"
#include "core/publication.hpp"

namespace ws {
namespace {

IoError error(int number, std::string text) { return IoError{number, std::move(text)}; }
std::string quote(std::string_view value) { return "\"" + std::string(value) + "\""; }

} // namespace

std::expected<void, IoError> restore_snapshot(const Layout &layout, SnapshotStore &store,
                                              const ArchiveAdmissionConfig &admission,
                                              const ArchiveHeadroom &headroom, std::string_view name,
                                              std::string_view input, bool set_head, std::string_view expect_head,
                                              std::chrono::milliseconds lock_timeout) {
    if (input.empty() || input.front() != '/') {
        return std::unexpected(error(EINVAL, "restore requires an absolute -i path"));
    }
    struct stat info {};
    if (::stat(std::string(input).c_str(), &info) != 0) {
        return std::unexpected(error(errno, "restore: stat " + std::string(input) + ": " + go_errno_text(errno)));
    }
    auto existing = store.stat(name);
    if (existing) {
        return std::unexpected(error(0, "restore: snapshot " + quote(name) + " already exists"));
    }
    if (!existing.error().is_not_found()) {
        return std::unexpected(error(existing.error().errno_value,
                                     "restore: inspect " + quote(name) + ": " + existing.error().text));
    }
    if (const std::string shortfall = archive_shortfall(headroom, admission, static_cast<uint64_t>(info.st_size));
        !shortfall.empty()) {
        return std::unexpected(error(0, "restore of " + std::to_string(info.st_size) +
                                            "-byte archive refused (space): " + shortfall));
    }
    auto transient = ArchiveTransient::create(layout, store, "rest", lock_timeout);
    if (!transient) {
        return std::unexpected(transient.error());
    }
    if (auto made = mkdir_all_0700(join_path(layout.state, "leases")); !made) {
        return std::unexpected(made.error());
    }
    auto pin = lock_verified(join_path(join_path(layout.state, "leases"), std::string(name) + ".lease"), LockMode::Shared,
                             lock_timeout, "lease " + std::string(name));
    if (!pin) {
        return std::unexpected(pin.error());
    }
    auto maint = lock_maintenance_shared(layout, lock_timeout);
    if (!maint) {
        return std::unexpected(maint.error());
    }
    auto mounts = store.prepare(transient->id() + "-root", "");
    maint->reset();
    if (!mounts) {
        return std::unexpected(error(mounts.error().errno_value, "restore: prepare: " + mounts.error().text));
    }
    transient->track(transient->id() + "-root");
    const int status = run_mount_worker(transient->mountpoint(), *mounts,
                                        {"tar", "--numeric-owner", "--xattrs", "--acls", "-xpf", std::string(input)},
                                        transient->lease_fd());
    if (status != 0) {
        return std::unexpected(error(status, "restore " + quote(name) + ": tar: exit status " + std::to_string(status)));
    }
    maint = lock_maintenance_shared(layout, lock_timeout);
    if (!maint) {
        return std::unexpected(maint.error());
    }
    if (auto committed = store.commit(name, transient->id() + "-root"); !committed) {
        return std::unexpected(error(committed.error().errno_value,
                                     "restore: commit " + quote(name) + ": " + committed.error().text));
    }
    transient->forget(transient->id() + "-root");
    if (set_head) {
        if (auto published = publish_head(layout.state, expect_head, name); !published) {
            return std::unexpected(error(published.error().errno_value, "restore: snapshot " + quote(name) +
                                                                        " kept but not published: " + published.error().text));
        }
    }
    return {};
}

} // namespace ws

// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/archive_transient.hpp"

#include <cerrno>
#include <unistd.h>

#include "core/folder_lifecycle.hpp"
#include "core/killpoint.hpp"
#include "core/lock.hpp"
#include "core/path_util.hpp"

namespace ws {
namespace {

std::string locks(const Layout &layout) { return join_path(layout.state, "locks"); }
std::string leases(const Layout &layout) { return join_path(layout.state, "leases"); }
std::string mount_dir(const Layout &layout) { return join_path(layout.state, "mnt"); }

} // namespace

std::expected<ovl::sys::UniqueFd, IoError> lock_maintenance_shared(const Layout &layout,
                                                                    std::chrono::milliseconds lock_timeout) {
    if (auto made = mkdir_all_0700(locks(layout)); !made) {
        return std::unexpected(made.error());
    }
    auto gate = lock_verified(join_path(locks(layout), "maintenance.gate"), LockMode::Shared, lock_timeout,
                              "maintenance gate");
    if (!gate) {
        return std::unexpected(gate.error());
    }
    return lock_verified(join_path(locks(layout), "maintenance.lock"), LockMode::Shared, lock_timeout, "maintenance");
}

ArchiveTransient::ArchiveTransient(Layout layout, SnapshotStore &store, std::string id, ovl::sys::UniqueFd lease,
                                   std::string mountpoint)
    : layout_(std::move(layout)), store_(&store), id_(std::move(id)), lease_(std::move(lease)),
      mountpoint_(std::move(mountpoint)) {}

std::expected<ArchiveTransient, IoError> ArchiveTransient::create(const Layout &layout, SnapshotStore &store,
                                                                   std::string_view prefix,
                                                                   std::chrono::milliseconds lock_timeout) {
    auto nonce = random_hex(16);
    if (!nonce) {
        return std::unexpected(nonce.error());
    }
    std::string id = std::string(prefix) + "-" + *nonce;
    if (auto made = mkdir_all_0700(leases(layout)); !made) {
        return std::unexpected(made.error());
    }
    auto lease = lock_verified(join_path(leases(layout), id + ".lease"), LockMode::Exclusive, lock_timeout,
                               "lease " + id);
    if (!lease) {
        return std::unexpected(lease.error());
    }
    const std::string point = join_path(mount_dir(layout), id);
    if (auto made = mkdir_all_0700(point); !made) {
        (void)::unlink(join_path(leases(layout), id + ".lease").c_str());
        return std::unexpected(made.error());
    }
    return ArchiveTransient{layout, store, std::move(id), std::move(*lease), point};
}

ArchiveTransient::~ArchiveTransient() { close(); }

void ArchiveTransient::track(std::string key) { keys_.push_back(std::move(key)); }

void ArchiveTransient::forget(std::string_view key) {
    for (auto it = keys_.begin(); it != keys_.end(); ++it) {
        if (*it == key) {
            keys_.erase(it);
            return;
        }
    }
}

void ArchiveTransient::close() {
    if (closed_) {
        return;
    }
    closed_ = true;
    bool clean = true;
    for (auto it = keys_.rbegin(); it != keys_.rend(); ++it) {
        auto removed = store_->remove(*it);
        if (!removed && !removed.error().is_not_found()) {
            clean = false;
        }
    }
    (void)::rmdir(mountpoint_.c_str());
    const std::string path = join_path(leases(layout_), id_ + ".lease");
    if (clean) {
        (void)::unlink(path.c_str());
    }
    WS_KILL_POINT("transient-close");
    lease_.reset();
}

} // namespace ws

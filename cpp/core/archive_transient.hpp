// SPDX-License-Identifier: GPL-2.0-or-later
//
// Temporary snapshot owner used by archive and restore. Port of publication.go
// newTransient and transient, plus the shared form of ops.go lockMaintenance.

#pragma once

#include <chrono>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "core/journal.hpp"
#include "core/snapstore.hpp"
#include "sys/mod.hpp"

namespace ws {

std::expected<ovl::sys::UniqueFd, IoError> lock_maintenance_shared(const Layout &layout,
                                                                    std::chrono::milliseconds lock_timeout);

class ArchiveTransient {
public:
    static std::expected<ArchiveTransient, IoError> create(const Layout &layout, SnapshotStore &store,
                                                            std::string_view prefix,
                                                            std::chrono::milliseconds lock_timeout);
    ArchiveTransient(ArchiveTransient &&) noexcept = default;
    ArchiveTransient &operator=(ArchiveTransient &&) noexcept = default;
    ArchiveTransient(const ArchiveTransient &) = delete;
    ArchiveTransient &operator=(const ArchiveTransient &) = delete;
    ~ArchiveTransient();

    const std::string &id() const { return id_; }
    const std::string &mountpoint() const { return mountpoint_; }
    int lease_fd() const { return lease_.as_raw_fd(); }
    void track(std::string key);
    void forget(std::string_view key);
    void close();

private:
    ArchiveTransient(Layout layout, SnapshotStore &store, std::string id, ovl::sys::UniqueFd lease,
                     std::string mountpoint);

    Layout layout_;
    SnapshotStore *store_ = nullptr;
    std::string id_;
    ovl::sys::UniqueFd lease_;
    std::string mountpoint_;
    std::vector<std::string> keys_;
    bool closed_ = false;
};

} // namespace ws

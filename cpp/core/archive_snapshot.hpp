// SPDX-License-Identifier: GPL-2.0-or-later
//
// Archive operator data path, port of archive.go archiveSnapshot.

#pragma once

#include <chrono>
#include <expected>
#include <string>
#include <string_view>

#include "core/archive_admission.hpp"
#include "core/journal.hpp"
#include "core/snapstore.hpp"

namespace ws {

struct ArchiveResult {
    std::string sha256;
    std::string output;
    std::string layer;
};

std::expected<ArchiveResult, IoError> archive_snapshot(const Layout &layout, SnapshotStore &store,
                                                       const ArchiveAdmissionConfig &admission,
                                                       const ArchiveHeadroom &headroom, std::string_view name,
                                                       std::string_view output,
                                                       std::chrono::milliseconds lock_timeout);

} // namespace ws

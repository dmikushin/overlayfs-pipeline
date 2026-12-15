// SPDX-License-Identifier: GPL-2.0-or-later
//
// Restore operator data path, port of archive.go restoreSnapshot.

#pragma once

#include <chrono>
#include <expected>
#include <string>
#include <string_view>

#include "core/archive_admission.hpp"
#include "core/journal.hpp"
#include "core/snapstore.hpp"

namespace ws {

std::expected<void, IoError> restore_snapshot(const Layout &layout, SnapshotStore &store,
                                              const ArchiveAdmissionConfig &admission,
                                              const ArchiveHeadroom &headroom, std::string_view name,
                                              std::string_view input, bool set_head, std::string_view expect_head,
                                              std::chrono::milliseconds lock_timeout);

} // namespace ws

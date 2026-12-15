// SPDX-License-Identifier: GPL-2.0-or-later
//
// Chain inspection shared by archive and restore admission. Port of
// publication.go snapshotDepth and chainUsage.

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "core/atomic_write.hpp"
#include "core/snapstore.hpp"

namespace ws {

struct SnapshotDepth {
    std::string source;
    int depth = 0;
};

std::expected<SnapshotDepth, IoError> snapshot_depth(SnapshotStore &store, std::string_view parent);
std::expected<uint64_t, IoError> chain_usage(SnapshotStore &store, std::string_view name);

} // namespace ws

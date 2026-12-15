// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/snapshot_chain.hpp"

namespace ws {
namespace {

IoError with_snapshot(std::string_view operation, std::string_view name, const SnapError &error) {
    return IoError{error.errno_value, std::string(operation) + " \"" + std::string(name) + "\": " + error.text};
}

} // namespace

std::expected<SnapshotDepth, IoError> snapshot_depth(SnapshotStore &store, std::string_view parent) {
    if (!parent.empty()) {
        const std::string flat = "flat-" + std::string(parent);
        auto checkpoint = store.stat(flat);
        if (checkpoint) {
            if (checkpoint->kind != SnapKind::Committed || !checkpoint->parent.empty()) {
                return std::unexpected(IoError{0, "invalid checkpoint \"" + flat + "\""});
            }
            return SnapshotDepth{flat, 1};
        }
        if (!checkpoint.error().is_not_found()) {
            return std::unexpected(with_snapshot("inspect checkpoint", flat, checkpoint.error()));
        }
    }
    int depth = 0;
    std::string key(parent);
    while (!key.empty()) {
        auto info = store.stat(key);
        if (!info) {
            return std::unexpected(with_snapshot("inspect parent", key, info.error()));
        }
        if (info->kind != SnapKind::Committed) {
            return std::unexpected(IoError{0, "parent \"" + key + "\" is not committed"});
        }
        key = info->parent;
        ++depth;
    }
    return SnapshotDepth{std::string(parent), depth};
}

std::expected<uint64_t, IoError> chain_usage(SnapshotStore &store, std::string_view name) {
    uint64_t total = 0;
    std::string key(name);
    while (!key.empty()) {
        auto usage = store.usage(key);
        if (!usage) {
            return std::unexpected(with_snapshot("usage of", key, usage.error()));
        }
        if (usage->size > 0) {
            total += static_cast<uint64_t>(usage->size);
        }
        auto info = store.stat(key);
        if (!info) {
            return std::unexpected(with_snapshot("inspect", key, info.error()));
        }
        key = info->parent;
    }
    return total;
}

} // namespace ws

// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/archive_admission.hpp"

#include <algorithm>

namespace ws {

uint64_t archive_available(const ArchiveHeadroom &headroom) {
    uint64_t available = headroom.fs_avail;
    if (headroom.quota_checked && headroom.quota_limit != 0) {
        const uint64_t quota_left = headroom.quota_limit > headroom.quota_used
                                        ? headroom.quota_limit - headroom.quota_used
                                        : 0;
        available = std::min(available, quota_left);
    }
    return available;
}

std::string archive_shortfall(const ArchiveHeadroom &headroom, const ArchiveAdmissionConfig &cfg, uint64_t extra) {
    const uint64_t need = cfg.min_free_bytes + extra;
    std::string out;
    auto append = [&](std::string reason) {
        if (!out.empty()) {
            out += "; ";
        }
        out += std::move(reason);
    };
    if (headroom.fs_avail < need) {
        append("filesystem of " + cfg.root + " has " + std::to_string(headroom.fs_avail) +
               " bytes available, need " + std::to_string(need));
    }
    if (headroom.quota_checked && headroom.quota_limit != 0 && archive_available(headroom) < need) {
        append("user quota has " + std::to_string(archive_available(headroom)) + " of " +
               std::to_string(headroom.quota_limit) + " bytes left, need " + std::to_string(need));
    }
    if (cfg.max_backend_bytes != 0 && headroom.backend_known && headroom.backend_bytes + extra > cfg.max_backend_bytes) {
        append("backend holds " + std::to_string(headroom.backend_bytes) + " bytes (+" + std::to_string(extra) +
               " needed), cap max_backend_bytes=" + std::to_string(cfg.max_backend_bytes));
    }
    return out;
}

std::string archive_space_refusal(const ArchiveHeadroom &headroom, const ArchiveAdmissionConfig &cfg, uint64_t need,
                                  bool same_filesystem, std::string_view destination, uint64_t destination_available) {
    if (same_filesystem) {
        const std::string shortfall = archive_shortfall(headroom, cfg, need);
        if (shortfall.empty()) {
            return {};
        }
        return "archive of up to " + std::to_string(need) + " bytes refused (space): " + shortfall;
    }
    if (destination_available >= need) {
        return {};
    }
    return "archive of up to " + std::to_string(need) + " bytes refused (space): " + std::string(destination) +
           " has " + std::to_string(destination_available) + " bytes available";
}

} // namespace ws

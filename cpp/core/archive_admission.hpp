// SPDX-License-Identifier: GPL-2.0-or-later
//
// Archive and restore space decisions, port of space.go headroom.shortfall and
// archive.go archiveSpace after filesystem inspection.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace ws {

struct ArchiveHeadroom {
    uint64_t fs_avail = 0;
    bool quota_checked = false;
    uint64_t quota_limit = 0;
    uint64_t quota_used = 0;
    uint64_t backend_bytes = 0;
    bool backend_known = false;
};

struct ArchiveAdmissionConfig {
    std::string root;
    uint64_t min_free_bytes = 0;
    uint64_t max_backend_bytes = 0;
};

uint64_t archive_available(const ArchiveHeadroom &headroom);
std::string archive_shortfall(const ArchiveHeadroom &headroom, const ArchiveAdmissionConfig &cfg, uint64_t extra);
std::string archive_space_refusal(const ArchiveHeadroom &headroom, const ArchiveAdmissionConfig &cfg, uint64_t need,
                                  bool same_filesystem, std::string_view destination, uint64_t destination_available);

} // namespace ws

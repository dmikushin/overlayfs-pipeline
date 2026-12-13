// SPDX-License-Identifier: GPL-2.0-or-later
//
// planSweep's pure core (internal/engine/gc.go:17-207). Each block names the
// Go lines it reproduces; the comments Go keeps for a decision are kept with
// it, because they are the measured reason for it.

#include "core/gc_plan.hpp"

#include <cstddef>
#include <optional>
#include <set>
#include <utility>

namespace ws {

namespace {

// The managed transient prefixes and the 32 hex digits after them that
// ops.go:282 managedName matches: ^(build|ckpt|arch|rest)-[0-9a-f]{32}
// anywhere in the name (Go's MatchString is unanchored at the end).
constexpr std::string_view kManagedPrefixes[] = {"build-", "ckpt-", "arch-", "rest-"};

bool is_lower_hex(char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }

const char *kind_label(SnapKind kind) {
    switch (kind) {
    case SnapKind::View:
        return "View";
    case SnapKind::Active:
        return "Active";
    case SnapKind::Committed:
        return "Committed";
    case SnapKind::Unknown:
        return "Unknown";
    }
    return "Unknown";
}

} // namespace

bool gc_managed_name(std::string_view name) {
    for (const std::string_view prefix : kManagedPrefixes) {
        for (std::size_t at = name.find(prefix); at != std::string_view::npos;
             at = name.find(prefix, at + 1)) {
            const std::size_t hex_at = at + prefix.size();
            if (name.size() - hex_at < 32) {
                continue;
            }
            bool all_hex = true;
            for (std::size_t i = hex_at; i < hex_at + 32 && all_hex; ++i) {
                all_hex = is_lower_hex(name[i]);
            }
            if (all_hex) {
                return true;
            }
        }
    }
    return false;
}

std::string gc_lease_key(std::string_view name) {
    for (const std::string_view prefix : kManagedPrefixes) {
        for (std::size_t at = name.find(prefix); at != std::string_view::npos;
             at = name.find(prefix, at + 1)) {
            const std::size_t hex_at = at + prefix.size();
            if (name.size() - hex_at < 32) {
                continue;
            }
            bool all_hex = true;
            for (std::size_t i = hex_at; i < hex_at + 32 && all_hex; ++i) {
                all_hex = is_lower_hex(name[i]);
            }
            if (all_hex) {
                return std::string(name.substr(at)); // Go's FindString: to the end
            }
        }
    }
    return std::string(name);
}

std::string gc_resolve_root(const std::map<std::string, SnapInfo> &records, std::string_view name) {
    const std::string flat = "flat-" + std::string(name);
    if (const auto it = records.find(flat); it != records.end() && it->second.kind == SnapKind::Committed &&
                                                      it->second.parent.empty()) {
        return flat;
    }
    return std::string(name);
}

std::expected<GcPlan, std::string> gc_plan_sweep(const GcWorld &world, std::vector<std::string> roots,
                                                 bool everything) {
    const std::map<std::string, SnapInfo> &records = world.records;
    GcPlan plan;

    // gc.go:77: the project generations are roots too, after the caller's.
    for (const std::string &gen : world.generations) {
        roots.push_back(gen);
    }
    if (roots.empty() && !everything) {
        return std::unexpected("sweep has no roots (no head, no config protect, no project generation, no "
                               "arguments); refusing to reclaim every unleased snapshot without -everything");
    }

    // gc.go:82-95: keep NAME for REASON and every ancestor of it.
    auto protect = [&](const std::string &name, const std::string &reason) -> std::optional<std::string> {
        std::string at = name;
        std::string why = reason;
        while (!at.empty()) {
            if (plan.keep.count(at) != 0) {
                return std::nullopt;
            }
            const auto info = records.find(at);
            if (info == records.end()) {
                return "protected snapshot or ancestor \"" + at + "\" is missing; refusing deletion";
            }
            plan.keep[at] = why;
            why = "ancestor of " + at;
            at = info->second.parent;
        }
        return std::nullopt;
    };

    // gc.go:96-104.
    for (const std::string &root : roots) {
        const std::string name = gc_resolve_root(records, root);
        const auto info = records.find(name);
        if (info == records.end() || info->second.kind != SnapKind::Committed) {
            return std::unexpected("protected root \"" + root + "\" is not committed or missing; refusing deletion");
        }
        if (auto err = protect(name, "root " + root)) {
            return std::unexpected(std::move(*err));
        }
    }

    // gc.go:113-124: the views folder records name are roots too, by name
    // (the comment at gc.go:105-112 says why: the record is the reference).
    for (const auto &[view, id] : world.views) {
        if (records.find(view) == records.end()) {
            continue; // the record names a view the store no longer has
        }
        if (auto err = protect(view, "folder " + id + " view")) {
            return std::unexpected(std::move(*err));
        }
    }

    std::vector<std::string> names;
    names.reserve(records.size());
    for (const auto &[name, _] : records) {
        names.push_back(name);
    } // a std::map iterates in Go's slices.Sort(names) order

    // gc.go:125-162. Go's plan.leases map is per lease key; a key probed once
    // is not probed again in this pass.
    std::map<std::string, GcLease> leases;
    auto probe_key = [&](const std::string &key) -> GcLease {
        if (const auto it = leases.find(key); it != leases.end()) {
            return it->second;
        }
        GcLease state = GcLease::Free;
        if (world.probe) {
            state = world.probe(key).state;
        }
        leases[key] = state;
        return state;
    };

    for (const std::string &name : names) {
        GcLease state = probe_key(gc_lease_key(name));
        if (name.starts_with("flat-") && state != GcLease::Held) {
            // A checkpoint is the same generation as the name it flattens:
            // a pin on that name protects it.
            if (probe_key(name.substr(std::string_view("flat-").size())) == GcLease::Held) {
                state = GcLease::Held;
            }
        }
        const SnapInfo &info = records.at(name);
        if (state == GcLease::Held) {
            if (auto err = protect(name, "lease held")) {
                return std::unexpected(std::move(*err));
            }
        } else if (info.kind != SnapKind::Committed && !gc_managed_name(name) &&
                   world.views.find(name) == world.views.end()) {
            // Abandoned transients of a dead build, checkpoint, archive or
            // restore are eligible; a folder record's view was kept above;
            // anything else is a snapshot this plan does not understand.
            // The caller logs the Warn Go logs here (gc.go:170).
            if (auto err = protect(name, std::string("unmanaged ") + kind_label(info.kind))) {
                return std::unexpected(std::move(*err));
            }
        }
    }

    // gc.go:176-190.
    std::map<std::string, int> children;
    for (const auto &[name, info] : records) {
        if (!info.parent.empty()) {
            if (records.find(info.parent) == records.end()) {
                return std::unexpected("snapshot \"" + name + "\" has missing parent \"" + info.parent + "\"");
            }
            ++children[info.parent];
        }
    }
    std::set<std::string> remaining;
    for (const std::string &name : names) {
        if (plan.keep.count(name) == 0) {
            remaining.insert(name);
        }
    }

    // gc.go:191-205: leaves first, names in order within a pass.
    while (!remaining.empty()) {
        bool progress = false;
        for (const std::string &name : names) {
            if (remaining.count(name) == 0 || children[name] != 0) {
                continue;
            }
            --children[records.at(name).parent];
            remaining.erase(name);
            plan.order.push_back(name);
            progress = true;
        }
        if (!progress) {
            return std::unexpected("cannot resolve leaf-first removal order");
        }
    }
    return plan;
}

} // namespace ws

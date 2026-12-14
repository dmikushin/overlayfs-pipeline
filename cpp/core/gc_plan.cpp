// SPDX-License-Identifier: GPL-2.0-or-later
//
// planSweep's pure core (internal/engine/gc.go:17-207). Each block names the
// Go lines it reproduces; the comments Go keeps for a decision are kept with
// it, because they are the measured reason for it.

#include "core/gc_plan.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <set>
#include <thread>
#include <utility>

#include "core/git_source.hpp"
#include "core/json_go.hpp"
#include "core/path_util.hpp"
#include "core/project.hpp"
#include "core/sysx.hpp"
#include "sys/process.hpp"
#include "sys/stdfs.hpp"
#include "util.hpp"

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

// kindOf (base_kind.go:41): the base kind a record names is the KIND ITS FILE
// declares ("git" or "overlay"); a record that names no kind is a git base.
std::expected<std::string, std::string> base_kind_of(std::string_view name, const ProjectRecord &record) {
    if (record.kind.empty() || record.kind == kGitKind) {
        return std::string("git");
    }
    if (record.kind == kOverlayKind) {
        return std::string("overlay");
    }
    return std::unexpected("project " + std::string(name) + ": its record names kind \"" + record.kind +
                           "\", and this release knows \"git\" and \"overlay\"");
}

// overlayBase.Roots (overlay_base.go:436): the current committed version plus
// every committed version a folder record of the base references.
std::expected<std::vector<std::string>, std::string>
overlay_base_roots(const OverlayConfig &cfg, std::string_view name,
                   const std::map<std::string, SnapInfo> &records) {
    OverlayProject project;
    project.name = std::string(name);
    SnapshotRecords listing;
    for (const auto &[key, info] : records) {
        listing.emplace(key, std::string(snap_kind_label(info.kind)));
    }
    auto roots = overlay_roots(cfg, project, listing);
    if (!roots) {
        return std::unexpected(roots.error().to_string());
    }
    return *roots;
}

// sessionCommandContext(ctx, "git", ARGS).Run() for a read-only query: git in
// its own session (R13, as git_source's git_run does), stdout and stderr
// drained on their own threads so a large history cannot deadlock the pipes.
struct GitQuery {
    int code = 127;
    std::string out;
    std::string err;
};

GitQuery run_git(std::vector<std::string> args) {
    GitQuery result;
    auto spawned = sysx::spawn_piped_session("git", args, {}, "");
    if (!spawned) {
        result.err = ovl::io_error_display(spawned.error());
        return result;
    }
    ovl::sys::Spawned child = std::move(*spawned);
    child.stdin_write.reset(); // a query reads no stdin
    std::thread out_reader([&] {
        if (auto got = ovl::sys::stdfs::read_to_end(child.stdout_read)) {
            result.out.assign(reinterpret_cast<const char *>(got->data()), got->size());
        }
    });
    std::thread err_reader([&] {
        if (auto got = ovl::sys::stdfs::read_to_end(child.stderr_read)) {
            result.err.assign(reinterpret_cast<const char *>(got->data()), got->size());
        }
    });
    out_reader.join();
    err_reader.join();
    auto waited = ovl::sys::wait(child.pid);
    result.code = waited ? *waited : 127;
    return result;
}

// strings.Fields.
std::vector<std::string> split_fields(std::string_view text) {
    const auto space = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
    };
    std::vector<std::string> fields;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && space(text[i])) {
            ++i;
        }
        const std::size_t begin = i;
        while (i < text.size() && !space(text[i])) {
            ++i;
        }
        if (i > begin) {
            fields.emplace_back(text.substr(begin, i - begin));
        }
    }
    return fields;
}

// gitBase.Roots through gitBase.Generation (git_base.go:21, 68): the snapshot
// of the nearest first-parent ancestor of the published line that the store
// lists, in the project's current epoch; "" is no root. The store the caller
// planned from is RECORDS, which is what generationOf's candidate lookup
// reads.
std::expected<std::vector<std::string>, std::string>
git_base_roots(std::string_view name, int64_t epoch, const std::string &repo,
               const std::map<std::string, SnapInfo> &records) {
    // A canonical repository that is not there publishes nothing.
    if (!ovl::sys::stdfs::read_to_string(join_path(repo, "HEAD"))) {
        return std::vector<std::string>{};
    }
    if (run_git({"-C", repo, "rev-parse", "--verify", "--quiet", std::string(kPublishedRef)}).code != 0) {
        return std::vector<std::string>{}; // nothing published
    }
    GitQuery history =
        run_git({"-C", repo, "rev-list", "--first-parent", "--max-count=256", std::string(kPublishedRef), "--"});
    if (history.code != 0) {
        return std::unexpected("project " + std::string(name) + ": list the history of " + std::string(kPublishedRef) +
                               ": exit status " + std::to_string(history.code) + ": " + history.err);
    }
    const std::string prefix = std::string(name) + "." + std::to_string(epoch) + ".git-";
    for (const std::string &oid : split_fields(history.out)) {
        const std::string key = prefix + oid;
        for (const std::string &candidate : {key, "flat-" + key}) {
            const auto found = records.find(candidate);
            if (found != records.end() && found->second.kind == SnapKind::Committed) {
                return std::vector<std::string>{key};
            }
        }
    }
    return std::vector<std::string>{};
}

std::expected<std::vector<std::string>, std::string>
project_generations_impl(const OverlayConfig &cfg, const std::map<std::string, SnapInfo> &records) {
    // projectNames (project.go:883): <projects>/*.json, by base name. A
    // projects directory that is not there has no projects; a name projectName
    // would refuse is not a project (loadProject refuses it, and
    // loadProjectsForPass skips only a project that is os.ErrNotExist).
    ProjectConfig projects_cfg;
    projects_cfg.layout = cfg.layout;
    projects_cfg.project_paths = cfg.project_paths;
    std::vector<std::pair<std::string, std::expected<ProjectRecord, IoError>>> projects;
    auto listing = ovl::sys::stdfs::read_dir(cfg.layout.projects);
    if (listing) {
        for (const ovl::sys::stdfs::DirEntry &entry : *listing) {
            if (!entry.name.ends_with(".json")) {
                continue;
            }
            const std::string name = entry.name.substr(0, entry.name.size() - 5);
            // Go's projectNames lists every *.json and loadProject refuses an
            // invalid name with a usage error, which loadProjectsForPass
            // counts as broken (not ErrNotExist): its snapshots stay roots.
            if (project_name_ok(name)) {
                projects.emplace_back(name, load_project(projects_cfg, name));
            } else {
                projects.emplace_back(name, std::unexpected(IoError{EINVAL}));
            }
        }
    } else if (listing.error() != ENOENT) {
        return std::unexpected("sweep roots: read the projects directory " + cfg.layout.projects + ": " +
                               IoError{listing.error()}.to_string());
    }
    std::sort(projects.begin(), projects.end(), [](const auto &a, const auto &b) { return a.first < b.first; });

    // loadProjectsForPass (project.go:434): the projects that load, by name,
    // and the names of those that do not.
    std::vector<std::string> broken;
    std::vector<std::pair<std::string, ProjectRecord>> loaded;
    for (auto &[name, record] : projects) {
        if (!record) {
            if (record.error().errno_value != ENOENT) {
                broken.push_back(name);
            }
            continue;
        }
        loaded.emplace_back(name, std::move(*record));
    }
    // A project that does not load cannot name its generation, and whether it
    // is up is unknown: every committed snapshot of it is a root.
    std::vector<std::string> generations;
    for (const std::string &name : broken) {
        for (const auto &[snapshot, info] : records) {
            std::string_view bare = snapshot;
            if (bare.starts_with("flat-")) {
                bare.remove_prefix(5);
            }
            if (info.kind == SnapKind::Committed && bare.starts_with(name + ".")) {
                generations.push_back(snapshot);
            }
        }
    }
    // project.go:919 sorts the broken projects' snapshots, and the loaded
    // projects' roots join after, in name order.
    std::sort(generations.begin(), generations.end());
    for (const auto &[name, record] : loaded) {
        if (record.down) {
            continue;
        }
        auto kind = base_kind_of(name, record);
        if (!kind) {
            return std::unexpected(kind.error());
        }
        std::expected<std::vector<std::string>, std::string> roots =
            *kind == "overlay"
                ? overlay_base_roots(cfg, name, records)
                : git_base_roots(name, record.epoch, join_path(cfg.layout.projects, name + ".git"), records);
        if (!roots) {
            return std::unexpected(roots.error());
        }
        generations.insert(generations.end(), roots->begin(), roots->end());
    }
    return generations;
}

} // namespace

std::expected<std::vector<std::string>, std::string>
project_root_generations(const OverlayConfig &cfg, const std::map<std::string, SnapInfo> &records) {
    return project_generations_impl(cfg, records);
}

namespace {

// ops.go managedName = ^(build|ckpt|arch|rest)-[0-9a-f]{32}: anchored at the
// start of the name. The length of that match, or 0 when the name has none.
std::size_t managed_match(std::string_view name) {
    for (const std::string_view prefix : kManagedPrefixes) {
        if (!name.starts_with(prefix) || name.size() < prefix.size() + 32) {
            continue;
        }
        bool all_hex = true;
        for (std::size_t i = prefix.size(); i < prefix.size() + 32 && all_hex; ++i) {
            all_hex = is_lower_hex(name[i]);
        }
        if (all_hex) {
            return prefix.size() + 32;
        }
    }
    return 0;
}

} // namespace

bool gc_managed_name(std::string_view name) { return managed_match(name) != 0; }

// ops.go leaseKey: managedName.FindString, i.e. only the matched prefix plus
// 32 hex digits, so ckpt-<id>-view and ckpt-<id>-root share ckpt-<id>'s lease.
std::string gc_lease_key(std::string_view name) {
    const std::size_t n = managed_match(name);
    return std::string(n != 0 ? name.substr(0, n) : name);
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

    // The second probe of a flat-<base> name (gc.go:147) is leasePath of BASE;
    // a caller whose probe can fail (gc_sweep's kernel probe) passes it as
    // probe_base, which receives BASE and applies leaseKey itself.
    const std::function<GcLeaseFact(std::string_view)> &probe_second =
        world.probe_base ? world.probe_base : world.probe;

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
            // gc.go:147 probes leasePath(base), i.e. leaseKey(base). The
            // second probe goes through probe_second (probe_base) so a caller
            // can see its failure; without one it is the key probe above, not
            // a second probe. Go does NOT cache this second probe's file in
            // plan.leases (gc.go:150-156 closes it), so it never protects the
            // base's own record - only this flat name.
            const std::string_view base = name.substr(std::string_view("flat-").size());
            if (probe_second) {
                if (probe_second(base).state == GcLease::Held) {
                    state = GcLease::Held;
                }
            } else if (probe_key(gc_lease_key(base)) == GcLease::Held) {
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

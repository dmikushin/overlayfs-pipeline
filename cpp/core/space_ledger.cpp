// SPDX-License-Identifier: GPL-2.0-or-later
//
// The space ledger's decisions and its published view (port of
// internal/engine/spaceloop.go; see space_ledger.hpp for the slice).

#include "core/space_ledger.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <utility>
#include <vector>

#include "core/audit.hpp"
#include "core/gc_sweep.hpp"
#include "core/path_util.hpp"
#include "core/snapclient.hpp"
#include "core/snapstore.hpp"

namespace ws {
namespace {

std::string join_paths(const std::vector<std::string> &paths) {
    std::string out;
    for (const std::string &p : paths) {
        if (!out.empty()) {
            out.push_back(',');
        }
        out += p;
    }
    return out;
}

std::string u64(uint64_t v) { return std::to_string(v); }

/// firstFree (spaceloop.go:686): the first filesystem's free bytes, or 0 when
/// the sample has no filesystem.
uint64_t sample_first_free(const SpaceSample &sample) {
    return sample.filesystems.empty() ? 0 : sample.filesystems.front().free;
}

/// Go's slog TextHandler float64 attribute: strconv.FormatFloat(v, 'g', -1, 64).
std::string slog_float_text(double value) {
    char buf[64];
    const auto [end, error] = std::to_chars(buf, buf + sizeof buf, value, std::chars_format::general);
    if (error == std::errc{}) {
        return std::string(buf, end);
    }
    return json_float_text(value);
}

/// Go's error text for a SnapError (err.text, else the errno's strerror).
std::string snap_error_text(const SnapError &error) {
    return error.text.empty() ? IoError(error.errno_value).to_string() : error.text;
}

/// requestSchemas[COMMAND].bools of daemon.go: the schema flags that take no
/// value in a checked request (flagPairs reads them as "true").
bool request_schema_bool(std::string_view command, std::string_view name) {
    if (command == "folder") {
        return name == "json";
    }
    if (command == "down") {
        return name == "purge";
    }
    if (command == "logs" || command == "explain") {
        return name == "full-argv";
    }
    if (command == "status") {
        return name == "json";
    }
    if (command == "list") {
        return name == "usage";
    }
    return false;
}

/// reservation of spaceloop.go:269 with the ledger's hooks.
std::pair<uint64_t, std::string> ledger_reservation(const SpaceLedgerHooks &hooks, const std::string &kind,
                                                    const std::string &project) {
    if (kind == "folder" && hooks.folder_cap) {
        return {std::max(hooks.folder_cap(project), uint64_t{1}), "folder cap"};
    }
    // The default is a floor, never undercut, and the warm tree's size is the
    // cap beside it (B3).
    const uint64_t floor = hooks.default_reserve;
    uint64_t reserve = std::max(floor, uint64_t{1});
    std::string basis = "default";
    if (hooks.warm) {
        const uint64_t warm = hooks.warm(kind, project);
        if (warm > floor) {
            reserve = warm;
            basis = "warm tree";
        }
    }
    if (hooks.ceiling) {
        const auto [cap, why] = hooks.ceiling(kind, project);
        if (cap != 0 && reserve > cap) {
            return {cap, basis + ", capped at " + why};
        }
    }
    return {reserve, basis};
}

/// Go's %0.0f of the PSI limit (a constant): 20.0 prints "20".
std::string psi_limit_text() {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.0f", kPsiMemoryShort);
    return buf;
}

} // namespace

Thresholds thresholds_for(uint64_t size, uint64_t ceiling) {
    const uint64_t low = std::min(size / 10, ceiling);
    return Thresholds{low, 2 * low, low / 2};
}

Thresholds FsView::bytes() const {
    uint64_t s = size;
    if (quota && quota_limit != 0 && quota_limit < s) {
        s = quota_limit;
    }
    return thresholds_for(s, kLowBytesCap);
}

Thresholds FsView::inodes_thresholds() const { return thresholds_for(inodes, kLowInodesCap); }

const FsView *SpaceSample::fs(uint64_t dev) const {
    for (const FsView &v : filesystems) {
        if (v.dev == dev) {
            return &v;
        }
    }
    return nullptr;
}

Thresholds SpaceSample::memory() const { return thresholds_for(mem_size, kLowBytesCap); }

bool SpaceSample::memory_short() const {
    if (psi_mem > kPsiMemoryShort) {
        return true;
    }
    return !mem_source.empty() && mem_headroom < memory().low;
}

uint64_t sat_add(uint64_t a, uint64_t b) {
    if (a > UINT64_MAX - b) {
        return UINT64_MAX;
    }
    return a + b;
}

int64_t sat_sub(uint64_t a, uint64_t b) {
    const uint64_t kMaxInt64 = static_cast<uint64_t>(INT64_MAX);
    if (a >= b) {
        return static_cast<int64_t>(std::min(a - b, kMaxInt64));
    }
    return -static_cast<int64_t>(std::min(b - a, kMaxInt64));
}

std::pair<uint64_t, std::string> SpaceLedgerState::reservation(std::string_view kind,
                                                               const uint64_t *folder_cap, uint64_t warm,
                                                               uint64_t ceiling) const {
    if (kind == "folder" && folder_cap != nullptr) {
        return {std::max(*folder_cap, uint64_t{1}), "folder cap"};
    }
    // The default is a floor, never undercut, and the warm tree's size is the
    // cap beside it (B3).
    const uint64_t floor = default_reserve;
    uint64_t r = std::max(floor, uint64_t{1});
    std::string basis = "default";
    if (warm > floor) {
        r = warm;
        basis = "warm tree";
    }
    if (ceiling != 0 && r > ceiling) {
        return {ceiling, basis + ", capped at " + std::string(kReservationCeilingReason)};
    }
    return {r, basis};
}

std::pair<uint64_t, int> SpaceLedgerState::sums(uint64_t dev, uint64_t up_to_id) const {
    uint64_t total = 0;
    int n = 0;
    for (const SpaceJob &j : live) {
        if (dev == 0 || j.dev == dev) {
            total = sat_add(total, j.booked());
            n++;
        }
    }
    for (const SpaceJob &j : queue) {
        if (dev == 0 || j.dev == dev) {
            total = sat_add(total, j.booked());
            n++;
        }
        if (up_to_id != 0 && j.id == up_to_id) {
            break;
        }
    }
    return {total, n};
}

FitDecision SpaceLedgerState::fits(const SpaceSample &s, const SpaceJob &j,
                                   std::string_view fuse_conf_path) const {
    if (j.kind == "folder" && s.fuse_mount_max > 0) {
        int creating = 0;
        for (const SpaceJob &o : live) {
            if (o.kind == "folder" && !o.created) {
                creating++;
            }
        }
        for (const SpaceJob &o : queue) {
            if (o.kind == "folder") {
                creating++;
            }
            if (o.id == j.id) {
                break;
            }
        }
        if (s.fuse_mounts + creating > s.fuse_mount_max) {
            return {false,
                    "FUSE mount limit: " + std::to_string(s.fuse_mounts) +
                        " FUSE mounts are mounted and " + std::to_string(creating) +
                        " folder creates are admitted or queued (this one included), mount_max=" +
                        std::to_string(s.fuse_mount_max) + " in " + std::string(fuse_conf_path) +
                        "; raise mount_max",
                    nullptr};
        }
    }
    for (const FsView &v : s.filesystems) {
        if (!v.error.empty()) {
            // Go's v.Paths[0] panics on an empty list; the sampler never makes
            // one, and this port reads "" there rather than reading past it.
            return {false, "filesystem of " + (v.paths.empty() ? std::string() : v.paths.front()) +
                               " cannot be measured: " + v.error,
                    nullptr};
        }
        const Thresholds ti = v.inodes_thresholds();
        if (v.free_inodes < sat_add(ti.critical + ti.low, 1)) {
            return {false,
                    std::string("inode exhaustion on the filesystem of ") + join_paths(v.paths) + ": " +
                        u64(v.free_inodes) + " of " + u64(v.inodes) + " inodes free, E=" +
                        u64(ti.critical) + ", LOW=" + u64(ti.low) + ": free inodes - E <= LOW",
                    &v};
        }
        const Thresholds tb = v.bytes();
        const auto [booked, n] = sums(v.dev, j.id);
        if (v.free < sat_add(booked, tb.critical + tb.low + 1)) {
            std::string what = "filesystem";
            const std::string paths = join_paths(v.paths);
            if (v.quota && v.quota_limit != 0) {
                what = "filesystem (user quota " + u64(v.quota_limit) + " bytes, " + u64(v.quota_used) +
                       " used)";
            }
            return {false,
                    what + " of " + paths + ": free " + u64(v.free) + " of " + u64(v.size) + " bytes, booked " +
                        u64(booked) + " over " + std::to_string(n) + " jobs (a folder's cap each), E=" +
                        u64(tb.critical) + ", LOW=" + u64(tb.low) + ": free - booked - E = " +
                        std::to_string(sat_sub(v.free, sat_add(booked, tb.critical))) + " <= LOW",
                    &v};
        }
    }
    // Memory is short exactly as bytes are: tmpfs is memory, and every job's
    // reservation is charged to its cgroup.
    if (s.psi_mem > kPsiMemoryShort) {
        char v[64];
        std::snprintf(v, sizeof v, "%.2f", s.psi_mem);
        return {false, std::string("memory short: PSI memory some avg10=") + v + " > " + psi_limit_text(),
                nullptr};
    }
    if (!s.mem_source.empty()) {
        const Thresholds tb = s.memory();
        const auto [booked, n] = sums(0, j.id);
        if (s.mem_headroom < sat_add(booked, tb.critical + tb.low + 1)) {
            return {false,
                    "memory short: headroom " + u64(s.mem_headroom) + " bytes (" + s.mem_source +
                        "), booked " + u64(booked) + " over " + std::to_string(n) + " jobs, E=" +
                        u64(tb.critical) + ", LOW=" + u64(tb.low) + ": headroom - booked - E = " +
                        std::to_string(sat_sub(s.mem_headroom, sat_add(booked, tb.critical))) + " <= LOW",
                    nullptr};
        }
    }
    return {true, "", nullptr};
}

bool SpaceLedgerState::healthy(const SpaceSample &s) const {
    for (const FsView &v : s.filesystems) {
        if (!v.error.empty()) {
            continue; // not reclaimable by freeing space
        }
        const Thresholds ti = v.inodes_thresholds();
        const Thresholds tb = v.bytes();
        const auto [booked, n] = sums(v.dev, 0);
        (void)n;
        if (v.free_inodes < sat_add(ti.critical, ti.high) ||
            v.free < sat_add(booked, sat_add(tb.critical, tb.high))) {
            return false;
        }
    }
    if (s.psi_mem > kPsiMemoryShort) {
        return false;
    }
    if (!s.mem_source.empty()) {
        const Thresholds tm = s.memory();
        const auto [booked, n] = sums(0, 0);
        (void)n;
        if (s.mem_headroom < sat_add(booked, sat_add(tm.critical, tm.high))) {
            return false;
        }
    }
    return true;
}

bool SpaceLedgerState::short_now(const SpaceSample &s) const {
    // See fits(): sums() is the only booked total here; an empty ledger books 0.
    for (const FsView &v : s.filesystems) {
        if (v.error.empty() && (v.free < v.bytes().low || v.free_inodes < v.inodes_thresholds().low)) {
            return true;
        }
    }
    return s.memory_short() || !queue.empty();
}

std::pair<uint64_t, std::string> reservation_ceiling(uint64_t mem_total) {
    return {mem_total / 4, std::string(kReservationCeilingReason)};
}

namespace {

std::string path_dirname(const std::string &path) {
    const std::string cleaned = clean_path(path);
    if (cleaned == "/") {
        return "/";
    }
    const std::size_t slash = cleaned.rfind('/');
    if (slash == std::string::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return cleaned.substr(0, slash);
}

/// mountRoot (spaceloop.go:910): climb from PATH while the device stays the
/// same.
std::string mount_root(const std::string &path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        return path;
    }
    const uint64_t dev = static_cast<uint64_t>(st.st_dev);
    std::string current = path;
    while (current != "/") {
        const std::string parent = path_dirname(current);
        struct stat parent_st {};
        if (::stat(parent.c_str(), &parent_st) != 0 ||
            static_cast<uint64_t>(parent_st.st_dev) != dev) {
            break;
        }
        current = parent;
    }
    return current;
}

/// treeUsage (spaceloop.go:926): bytes (st_blocks * 512) and inodes below
/// PATH on DEV, each inode counted once across SEEN.
void tree_usage(const std::string &path, uint64_t dev, std::set<uint64_t> &seen, uint64_t &bytes,
                uint64_t &inodes) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        return;
    }
    if (static_cast<uint64_t>(st.st_dev) != dev) {
        return; // WalkDir's SkipDir on a directory of another device
    }
    if (seen.insert(static_cast<uint64_t>(st.st_ino)).second) {
        bytes += static_cast<uint64_t>(st.st_blocks) * 512;
        inodes++;
    }
    if (!S_ISDIR(st.st_mode)) {
        return;
    }
    DIR *dir = ::opendir(path.c_str());
    if (dir == nullptr) {
        return;
    }
    std::vector<std::string> names;
    while (dirent *const entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name != "." && name != "..") {
            names.push_back(name);
        }
    }
    ::closedir(dir);
    std::sort(names.begin(), names.end());
    for (const std::string &name : names) {
        tree_usage(join_path(path, name), dev, seen, bytes, inodes);
    }
}

} // namespace

std::string largest_consumers(const FsView &view, bool by_inodes) {
    struct Cache {
        std::mutex mu;
        std::map<std::pair<uint64_t, bool>,
                 std::pair<std::chrono::steady_clock::time_point, std::string>> entries;
    };
    static Cache cache;
    // Go holds consumerCache's lock across the whole walk (spaceloop.go:959).
    std::lock_guard lock(cache.mu);
    const auto key = std::make_pair(view.dev, by_inodes);
    const auto now = std::chrono::steady_clock::now();
    if (const auto found = cache.entries.find(key);
        found != cache.entries.end() && now - found->second.first < kReclaimPeriod) {
        return found->second.second;
    }
    if (view.paths.empty()) {
        return "unknown (filesystem has no path)";
    }
    const std::string root = mount_root(view.paths.front());
    DIR *dir = ::opendir(root.c_str());
    if (dir == nullptr) {
        return "unknown (open " + root + ": " + go_errno_text(errno) + ")";
    }
    std::vector<std::string> names;
    while (dirent *const entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name != "." && name != "..") {
            names.push_back(name);
        }
    }
    ::closedir(dir);
    std::sort(names.begin(), names.end());
    struct Usage {
        std::string path;
        uint64_t bytes = 0;
        uint64_t inodes = 0;
    };
    std::vector<Usage> all;
    std::set<uint64_t> seen;
    for (const std::string &name : names) {
        const std::string path = join_path(root, name);
        uint64_t bytes = 0;
        uint64_t inodes = 0;
        tree_usage(path, view.dev, seen, bytes, inodes);
        all.push_back(Usage{path, bytes, inodes});
    }
    std::stable_sort(all.begin(), all.end(), [by_inodes](const Usage &a, const Usage &b) {
        return by_inodes ? a.inodes > b.inodes : a.bytes > b.bytes;
    });
    const std::size_t count = std::min<std::size_t>(5, all.size());
    std::string text;
    for (std::size_t i = 0; i < count; ++i) {
        if (i != 0) {
            text += ", ";
        }
        text += all[i].path;
        text.push_back(' ');
        text += std::to_string(by_inodes ? all[i].inodes : all[i].bytes);
        text += by_inodes ? " inodes" : " bytes";
    }
    cache.entries[key] = std::make_pair(now, text);
    return text;
}

namespace {

json::Value u64_value(uint64_t v) {
    // encoding/json of a uint64 prints its decimal digits; json_go's integers
    // are int64, so a value past int64 (a saturated booking) keeps its digits
    // as a raw number.
    if (v <= static_cast<uint64_t>(INT64_MAX)) {
        return json::Value::integer(static_cast<int64_t>(v));
    }
    return json::Value::number(std::to_string(v));
}

json::Value int_value(int64_t v) { return json::Value::integer(v); }

json::Value fs_value(const FsView &v, uint64_t booked) {
    const Thresholds tb = v.bytes();
    const Thresholds ti = v.inodes_thresholds();
    // Key order: sorted, as space-view.golden records it (README: "other
    // numbers are the case's sample"). The view builds each filesystem as a
    // map, which Go's encoding/json sorts, and the golden's order is that
    // sorted one; what the Go writer emits is checked by the Go corpus test,
    // not here. R10 keeps the golden's key names and this port its order.
    return json::Value::object({
        {"e", u64_value(tb.critical)},
        {"e_inodes", u64_value(ti.critical)},
        {"error", json::Value::string(v.error)},
        {"free", u64_value(v.free)},
        {"free_inodes", u64_value(v.free_inodes)},
        {"high", u64_value(tb.high)},
        {"high_inodes", u64_value(ti.high)},
        {"inodes", u64_value(v.inodes)},
        {"low", u64_value(tb.low)},
        {"low_inodes", u64_value(ti.low)},
        {"paths", json::Value::strings(v.paths)},
        {"quota", json::Value::boolean(v.quota)},
        {"quota_limit", u64_value(v.quota_limit)},
        {"quota_used", u64_value(v.quota_used)},
        {"reserved_q", u64_value(booked)},
        {"size", u64_value(v.size)},
    });
}

json::Value job_value(const SpaceJob &j, bool admitted) {
    return json::Value::object({
        {"Kind", json::Value::string(j.kind)},
        {"Project", json::Value::string(j.project)},
        {"Key", json::Value::string(j.key)},
        {"Basis", json::Value::string(j.basis)},
        {"Reserve", u64_value(j.reserve)},
        {"Upper", u64_value(j.upper)},
        {"Booked", u64_value(j.booked())},
        {"Admitted", json::Value::boolean(admitted)},
    });
}

json::Value double_value(double d) {
    // encoding/json's float64 of a finite value: jsonwire.AppendFloat, shortest
    // round-trip, fixed form when 1e-6 <= abs < 1e21, scientific otherwise
    // (audit.cpp's json_float_text, measured 2026-12-13).
    return json::Value::number(json_float_text(d));
}

} // namespace

ws::json::Value space_view(const SpaceLedgerState &state, std::string_view at, std::string_view delegation,
                           bool reclaim_running, uint64_t reclaim_episodes) {
    // view() starts jobs and fss as nil slices. encoding/json writes null for a
    // nil slice and an array only after append. An empty ledger therefore
    // publishes null, not [].
    std::vector<json::Value> jobs;
    for (const SpaceJob &j : state.live) {
        jobs.push_back(job_value(j, true));
    }
    for (const SpaceJob &j : state.queue) {
        jobs.push_back(job_value(j, false));
    }
    std::vector<json::Value> fss;
    for (const FsView &v : state.sample.filesystems) {
        fss.push_back(fs_value(v, state.sums(v.dev, 0).first));
    }
    const json::Value jobs_value =
        jobs.empty() ? json::Value::null() : json::Value::array(std::move(jobs));
    const json::Value fss_value =
        fss.empty() ? json::Value::null() : json::Value::array(std::move(fss));
    // Go marshals l.view()'s map with sorted keys; this list is that order.
    return json::Value::object({
        {"at", json::Value::string(std::string(at))},
        {"cgroup_delegation", json::Value::string(std::string(delegation))},
        {"daemon_memory_current", u64_value(state.sample.daemon_mem_current)},
        {"daemon_memory_max", u64_value(state.sample.daemon_mem_max)},
        {"fds", int_value(state.sample.fds)},
        {"filesystems", fss_value},
        {"fuse_mount_max", int_value(state.sample.fuse_mount_max)},
        {"fuse_mounts", int_value(state.sample.fuse_mounts)},
        {"jobs", jobs_value},
        {"mem_headroom", u64_value(state.sample.mem_headroom)},
        {"mem_source", json::Value::string(state.sample.mem_source)},
        {"mem_total", u64_value(state.sample.mem_size)},
        {"memory_short", json::Value::boolean(state.sample.memory_short())},
        {"procs", int_value(state.sample.procs)},
        {"psi_cpu_some_avg10", double_value(state.sample.psi_cpu)},
        {"psi_memory_some_avg10", double_value(state.sample.psi_mem)},
        {"reclaim_episodes", u64_value(reclaim_episodes)},
        {"reclaim_running", json::Value::boolean(reclaim_running)},
        {"swap_used", u64_value(state.sample.swap_used)},
    });
}

std::string space_view_bytes(const SpaceLedgerState &state, std::string_view at,
                             std::string_view delegation, bool reclaim_running,
                             uint64_t reclaim_episodes) {
    std::string out = space_view(state, at, delegation, reclaim_running, reclaim_episodes).dump();
    out.push_back('\n');
    return out;
}

namespace {

/// The end of the JSON string opening at AT; DATA.size() when it never
/// closes, which the token's own json::parse then refuses.
std::size_t string_token_end(std::string_view data, std::size_t at) {
    ++at;
    while (at < data.size()) {
        if (data[at] == '\\') {
            at += 2;
            continue;
        }
        if (data[at] == '"') {
            return at + 1;
        }
        ++at;
    }
    return data.size();
}

/// The end of the JSON number starting at AT: '-'? int frac? exp?.
std::size_t number_token_end(std::string_view data, std::size_t at) {
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    if (at < data.size() && data[at] == '-') {
        ++at;
    }
    while (at < data.size() && digit(data[at])) {
        ++at;
    }
    if (at < data.size() && data[at] == '.') {
        ++at;
        while (at < data.size() && digit(data[at])) {
            ++at;
        }
    }
    if (at < data.size() && (data[at] == 'e' || data[at] == 'E')) {
        ++at;
        if (at < data.size() && (data[at] == '+' || data[at] == '-')) {
            ++at;
        }
        while (at < data.size() && digit(data[at])) {
            ++at;
        }
    }
    return at;
}

} // namespace

std::expected<json::Value, std::string> parse_space_view(std::string_view data) {
    // Status needs encoding/json's map[string]any tree: objects and arrays may
    // contain float values too, so rebuild the entire document with numbers
    // represented by their float64 encoding before handing it to json::parse.
    std::function<std::expected<std::string, std::string>(std::string_view)> normalize_numbers;
    normalize_numbers = [&](std::string_view source) -> std::expected<std::string, std::string> {
        std::string out;
        for (std::size_t pos = 0; pos < source.size();) {
            if (source[pos] == '"') {
                const std::size_t end = string_token_end(source, pos);
                if (end == source.size()) {
                    return std::unexpected("space view: unterminated string");
                }
                out.append(source.substr(pos, end - pos));
                pos = end;
                continue;
            }
            if (source[pos] == '-' || (source[pos] >= '0' && source[pos] <= '9')) {
                const std::size_t end = number_token_end(source, pos);
                const std::string token(source.substr(pos, end - pos));
                errno = 0;
                char *number_end = nullptr;
                const double number = std::strtod(token.c_str(), &number_end);
                if (end == pos || errno != 0 || number_end == nullptr || *number_end != '\0') {
                    return std::unexpected("space view: invalid JSON number");
                }
                out += json_float_text(number);
                pos = end;
                continue;
            }
            out.push_back(source[pos++]);
        }
        return out;
    };
    auto normalized = normalize_numbers(data);
    if (!normalized) {
        return std::unexpected(normalized.error());
    }
    auto parsed = json::parse(*normalized);
    if (!parsed || !parsed->is_object()) {
        return std::unexpected(parsed ? std::string("space view: not a JSON object") : parsed.error());
    }
    return std::move(*parsed);
}

std::expected<void, IoError> publish_space_view(std::string_view state_path,
                                                const SpaceLedgerState &state, std::string_view at,
                                                std::string_view delegation, bool reclaim_running,
                                                uint64_t reclaim_episodes) {
    if (state_path.empty()) {
        return {};
    }
    return atomic_write(state_path,
                        space_view_bytes(state, at, delegation, reclaim_running, reclaim_episodes));
}

std::map<std::string, std::string> flag_pairs(const std::vector<std::string> &argv) {
    // flagPairs of spaceloop.go:245: leading "-flag value" pairs up to "--";
    // a schema bool takes no value and reads "true".
    std::map<std::string, std::string> out;
    if (argv.empty()) {
        return out;
    }
    const std::string &command = argv[0];
    const std::size_t end = argv.size();
    for (std::size_t i = 1; i < end && argv[i] != "--";) {
        std::string name = argv[i];
        while (!name.empty() && name.front() == '-') {
            name.erase(0, 1);
        }
        if (request_schema_bool(command, name)) {
            out[name] = "true";
            ++i;
            continue;
        }
        if (i + 1 >= end) {
            break;
        }
        out[name] = argv[i + 1];
        i += 2;
    }
    return out;
}

std::string admission_kind(const std::vector<std::string> &argv) {
    if (argv.empty() || argv[0] != "folder") {
        return {};
    }
    const auto flags = flag_pairs(argv);
    const auto op = flags.find("op");
    if (op != flags.end() && op->second == "create") {
        return "folder";
    }
    return {};
}

std::vector<ReclaimStep> space_steps(const SpaceReclaimConfig &cfg) {
    // spaceSteps of spaceloop.go:1006. The step is Go's closure verbatim: dial
    // the snapshotter and sweep the store keeping every root and held lease
    // (apply=true, everything=false, no extra roots, no show callback).
    return {ReclaimStep{"garbage", [cfg](const CancelContext *ctx) -> std::string {
        std::vector<std::string> errs;
        const int64_t plugin_timeout = cfg.readonly_plugin_timeout_seconds == 0
                                           ? 10
                                           : cfg.readonly_plugin_timeout_seconds;
        auto dialed = dial_snapshot_plugin(cfg.socket, plugin_timeout);
        if (!dialed) {
            errs.push_back(dialed.error());
        } else {
            // dial's second half: openStoreShared keeps the shared boot lock
            // through the sweep and closes it after.
            auto shared = SnapshotStore::open_shared(cfg.root);
            if (!shared) {
                errs.push_back("open snapshot store " + cfg.root + ": " + snap_error_text(shared.error()));
            } else {
                GcSweepConfig sweep_cfg;
                sweep_cfg.root = cfg.root;
                sweep_cfg.state = cfg.state;
                sweep_cfg.projects = cfg.projects;
                sweep_cfg.protect = cfg.protect;
                const auto stop_at =
                    std::chrono::system_clock::now() + std::chrono::seconds(cfg.sweep_timeout_seconds);
                auto swept = gc_sweep(sweep_cfg, {}, true, false, stop_at, cfg.sweep_timeout_seconds,
                                      std::chrono::milliseconds(
                                          static_cast<long long>(cfg.lock_timeout_seconds) * 1000),
                                      ctx);
                if (!swept) {
                    errs.push_back("sweep: " + swept.error().to_string());
                }
                shared->close();
            }
        }
        std::string joined;
        for (const std::string &error : errs) {
            if (!joined.empty()) {
                joined += "; ";
            }
            joined += error;
        }
        return joined;
    }}};
}

ReclaimRun run_reclaim_steps(const std::vector<ReclaimStep> &steps,
                             const std::function<SpaceSample()> &measure,
                             const std::function<bool(const SpaceSample &)> &healthy,
                             const SpaceLogSink &log, const CancelContext *ctx) {
    ReclaimRun run;
    for (const ReclaimStep &step : steps) {
        const SpaceSample sample = measure();
        run.reached = healthy(sample);
        if (run.reached || (ctx != nullptr && ctx->done())) {
            break;
        }
        const uint64_t before = sample_first_free(sample);
        const std::string error = step.run ? step.run(ctx) : std::string();
        const SpaceSample after = measure();
        ++run.steps_run;
        if (log) {
            log("INFO", "reclaim step",
                {{"step", step.name},
                 {"free_before", u64(before)},
                 {"free_after", u64(sample_first_free(after))},
                 {"error", error}});
        }
    }
    run.sample = measure();
    run.reached = run.reached || healthy(run.sample);
    return run;
}

void log_reclaim_finished(const SpaceLogSink &log, const ReclaimRun &run) {
    if (!log) {
        return;
    }
    log("INFO", "reclaim finished",
        {{"reached_high", run.reached ? "true" : "false"},
         {"steps_run", std::to_string(run.steps_run)},
         {"free", u64(sample_first_free(run.sample))},
         {"mem_headroom", u64(run.sample.mem_headroom)},
         {"psi_mem_avg10", slog_float_text(run.sample.psi_mem)}});
}

SpaceLedger::SpaceLedger(SpaceLedgerHooks hooks)
    : hooks_(std::move(hooks)), mu_(&owned_mu_), state_(&owned_state_) {
    state().default_reserve = hooks_.default_reserve;
}

SpaceLedger::SpaceLedger(SpaceLedgerHooks hooks, SpaceLedgerState *external_state, std::mutex *external_mutex)
    : hooks_(std::move(hooks)), mu_(external_mutex != nullptr ? external_mutex : &owned_mu_),
      state_(external_state != nullptr ? external_state : &owned_state_) {
    state().default_reserve = hooks_.default_reserve;
}

void SpaceLedger::dequeue_locked(uint64_t id) {
    state().queue.erase(
        std::remove_if(state().queue.begin(), state().queue.end(),
                       [id](const SpaceJob &job) { return job.id == id; }),
        state().queue.end());
}

bool SpaceLedger::rate_ok_locked(std::chrono::steady_clock::time_point now) const {
    if (!throttled_) {
        return true;
    }
    int recent = 0;
    for (const auto &at : admitted_at_) {
        if (now - at < kReclaimPeriod) {
            ++recent;
        }
    }
    return recent < kResumePerPeriod;
}

bool SpaceLedger::short_locked(const SpaceSample &sample) const { return state().short_now(sample); }

std::expected<SpaceJob, std::string> SpaceLedger::admit(const CancelContext *ctx, const std::string &kind,
                                                         const std::string &project, const std::string &key) {
    auto [reserve, basis] = ledger_reservation(hooks_, kind, project);
    const uint64_t dev = hooks_.dev_of ? hooks_.dev_of(kind, project) : 0;
    std::unique_lock lock(lock_mutex());
    const uint64_t id = ++state().next_id;
    SpaceJob job;
    job.id = id;
    job.kind = kind;
    job.project = project;
    job.key = key;
    job.reserve = reserve;
    job.basis = basis;
    job.dev = dev;
    state().queue.push_back(job);
    const uint64_t queued_after = episode_starts_;
    const auto deadline = std::chrono::steady_clock::now() + kRecoveryDeadline;
    for (;;) {
        const SpaceSample sample = hooks_.measure ? hooks_.measure() : SpaceSample{};
        state().sample = sample;
        const auto now = std::chrono::steady_clock::now();
        const FitDecision decision = state().fits(sample, job);
        if (decision.ok && !state().queue.empty() && state().queue.front().id == job.id &&
            rate_ok_locked(now)) {
            dequeue_locked(job.id);
            state().live.push_back(job);
            if (throttled_) {
                admitted_at_.push_back(now);
            }
            if (state().queue.empty()) {
                throttled_ = false;
                admitted_at_.clear();
            }
            cond_.notify_all();
            lock.unlock();
            publish();
            return job;
        }
        // Refused at once when reclaim has nothing left (an episode started
        // after this job queued ran every step), else at T, or with the client.
        const bool final = decision.why.starts_with("FUSE mount limit");
        if (!decision.ok && (final || exhausted_seq_ > queued_after || now > deadline ||
                             (ctx != nullptr && ctx->done()))) {
            dequeue_locked(job.id);
            cond_.notify_all();
            lock.unlock();
            std::string consumers;
            if (decision.short_fs != nullptr && hooks_.consumers) {
                consumers = "; largest consumers: " +
                            hooks_.consumers(*decision.short_fs,
                                             decision.why.starts_with("inode exhaustion"));
            }
            std::string what = "space";
            if (final) {
                what = "FUSE mounts";
            } else if (decision.why.starts_with("memory short")) {
                what = "memory";
            }
            return std::unexpected("admission refused (" + what + "): " + kind + " of project " + project +
                                   " reserves " + u64(reserve) + " bytes (" + basis + "); " + decision.why +
                                   consumers);
        }
        if (!decision.ok) {
            kicked_ = true;
            kick_cv_.notify_all();
        }
        cond_.wait_for(lock, std::chrono::milliseconds(250));
    }
}

void SpaceLedger::folder_created(const SpaceJob &job, bool ok) {
    {
        std::lock_guard lock(lock_mutex());
        if (ok) {
            for (SpaceJob &live : state().live) {
                if (live.id == job.id) {
                    live.created = true;
                    break;
                }
            }
        } else {
            state().live.erase(
                std::remove_if(state().live.begin(), state().live.end(),
                               [&job](const SpaceJob &live) { return live.id == job.id; }),
                state().live.end());
        }
        cond_.notify_all();
    }
    publish();
}

void SpaceLedger::drop_folder(const std::string &id) {
    {
        std::lock_guard lock(lock_mutex());
        state().live.erase(
            std::remove_if(state().live.begin(), state().live.end(),
                           [&id](const SpaceJob &job) {
                               return job.kind == "folder" && job.key == id && job.created;
                           }),
            state().live.end());
        cond_.notify_all();
    }
    publish();
}

bool SpaceLedger::observe(const SpaceSample &sample) {
    std::lock_guard lock(lock_mutex());
    state().sample = sample;
    cond_.notify_all();
    return short_locked(sample);
}

void SpaceLedger::kick() {
    {
        std::lock_guard lock(lock_mutex());
        kicked_ = true;
    }
    kick_cv_.notify_all();
}

bool SpaceLedger::wait_kick(const std::atomic<bool> *stop) {
    std::unique_lock lock(lock_mutex());
    for (;;) {
        if (kicked_) {
            kicked_ = false;
            return true;
        }
        if (stop != nullptr && stop->load()) {
            return false;
        }
        kick_cv_.wait_for(lock, std::chrono::milliseconds(100));
    }
}

SpaceLedger::WaitEvent SpaceLedger::wait_event_until(std::chrono::steady_clock::time_point deadline,
                                                     const std::atomic<bool> *stop) {
    std::unique_lock lock(lock_mutex());
    for (;;) {
        if (stop != nullptr && stop->load()) {
            return WaitEvent::Stop;
        }
        if (kicked_) {
            kicked_ = false;
            return WaitEvent::Kick;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return WaitEvent::Timeout;
        }
        kick_cv_.wait_until(lock, deadline);
    }
}

void SpaceLedger::episode(const CancelContext *ctx) {
    {
        std::lock_guard lock(lock_mutex());
        if (running_) {
            return;
        }
        running_ = true;
        ++episode_starts_;
    }
    const auto measure = [this] { return hooks_.measure ? hooks_.measure() : SpaceSample{}; };
    const auto healthy = [this](const SpaceSample &sample) {
        std::lock_guard lock(lock_mutex());
        state().sample = sample;
        return state().healthy(sample);
    };
    const ReclaimRun run = run_reclaim_steps(hooks_.steps, measure, healthy, hooks_.log, ctx);
    std::unique_lock lock(lock_mutex());
    state().sample = run.sample;
    running_ = false;
    ++episodes_;
    if (!run.reached) {
        exhausted_seq_ = episode_starts_;
        exhausted_at_ = std::chrono::steady_clock::now();
    } else if (!state().queue.empty()) {
        throttled_ = true;
        admitted_at_.clear();
    }
    cond_.notify_all();
    lock.unlock();
    log_reclaim_finished(hooks_.log, run);
}

bool SpaceLedger::idle_retry_suppressed(bool kicked) const {
    std::lock_guard lock(lock_mutex());
    if (kicked || exhausted_at_ == std::chrono::steady_clock::time_point{} || !state().queue.empty()) {
        return false;
    }
    return std::chrono::steady_clock::now() - exhausted_at_ < kReclaimPeriod;
}

void SpaceLedger::publish() {
    if (hooks_.state_path.empty()) {
        return;
    }
    std::string view;
    {
        std::lock_guard lock(lock_mutex());
        view = space_view_bytes(state(), state().sample.at, hooks_.delegation, running_, episodes_);
    }
    if (auto wrote = atomic_write(hooks_.state_path, view); !wrote) {
        // publish logs its write failure and the daemon goes on
        // (spaceloop.go:626: logger.Warn with path and error).
        if (hooks_.log) {
            hooks_.log("WARN", "space ledger: write status view",
                       {{"path", hooks_.state_path}, {"error", wrote.error().to_string()}});
        }
    }
}

SpaceLedgerSnapshot SpaceLedger::snapshot_locked() const {
    SpaceLedgerSnapshot out;
    out.state = state();
    out.next_id = state().next_id;
    out.episode_starts = episode_starts_;
    out.episodes = episodes_;
    out.exhausted_seq = exhausted_seq_;
    out.throttled = throttled_;
    out.running = running_;
    out.admitted_at = admitted_at_.size();
    return out;
}

SpaceLedgerSnapshot SpaceLedger::snapshot() const {
    std::lock_guard lock(lock_mutex());
    return snapshot_locked();
}

} // namespace ws

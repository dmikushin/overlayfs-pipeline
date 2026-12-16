// SPDX-License-Identifier: GPL-2.0-or-later
//
// The space ledger's decisions and its published view (port of
// internal/engine/spaceloop.go; see space_ledger.hpp for the slice).

#include "core/space_ledger.hpp"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <functional>

#include "core/audit.hpp"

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

std::map<std::string, std::string> space_request_flag_pairs(const std::vector<std::string> &argv) {
    std::map<std::string, std::string> out;
    if (argv.empty()) {
        return out;
    }
    std::size_t i = 1;
    while (i < argv.size() && argv[i] != "--") {
        const std::string name = argv[i].substr(argv[i].find_first_not_of('-') == std::string::npos
                                                       ? argv[i].size()
                                                       : argv[i].find_first_not_of('-'));
        if (name == "json") {
            out[name] = "true";
            ++i;
            continue;
        }
        if (i + 1 >= argv.size()) {
            break;
        }
        out[name] = argv[i + 1];
        i += 2;
    }
    return out;
}

std::string space_admission_kind(const std::vector<std::string> &argv) {
    if (argv.empty() || argv[0] != "folder") {
        return {};
    }
    const auto flags = space_request_flag_pairs(argv);
    const auto op = flags.find("op");
    if (op != flags.end() && op->second == "create") {
        return "folder";
    }
    return {};
}

SpaceAdmissionLedger::SpaceAdmissionLedger(SpaceAdmissionHooks hooks) : hooks_(std::move(hooks)) {}

void SpaceAdmissionLedger::dequeue(uint64_t id) {
    state_.queue.erase(
        std::remove_if(state_.queue.begin(), state_.queue.end(),
                       [&](const SpaceJob &job) { return job.id == id; }),
        state_.queue.end());
}

void SpaceAdmissionLedger::publish() {
    if (hooks_.publish) {
        hooks_.publish(state_, state_.sample.at, running_, episodes_);
        return;
    }
    if (!hooks_.state_path.empty()) {
        (void)publish_space_view(hooks_.state_path, state_, state_.sample.at, hooks_.delegation, running_,
                                 episodes_);
    }
}

void SpaceAdmissionLedger::observe(SpaceSample sample) {
    state_.sample = std::move(sample);
}

void SpaceAdmissionLedger::episode() {
    if (running_) {
        return;
    }
    running_ = true;
    episode_starts_++;
    bool reached = false;
    for (const SpaceReclaimStep &step : hooks_.steps) {
        const SpaceSample before = hooks_.measure ? hooks_.measure() : state_.sample;
        state_.sample = before;
        reached = state_.healthy(before);
        if (reached) {
            break;
        }
        if (step.run) {
            step.run();
        }
    }
    const SpaceSample after = hooks_.measure ? hooks_.measure() : state_.sample;
    state_.sample = after;
    reached = reached || state_.healthy(after);
    running_ = false;
    episodes_++;
    if (!reached) {
        exhausted_seq_ = episode_starts_;
    }
}

std::expected<SpaceJob, IoError> SpaceAdmissionLedger::admit(std::string_view kind, std::string_view project,
                                                             std::string_view key) {
    std::optional<uint64_t> folder_cap;
    if (kind == "folder" && hooks_.folder_cap) {
        folder_cap = hooks_.folder_cap(project);
    }
    const uint64_t warm = hooks_.warm ? hooks_.warm(kind, project) : 0;
    uint64_t ceiling = 0;
    if (hooks_.ceiling) {
        if (auto capped = hooks_.ceiling(kind, project)) {
            ceiling = capped->first;
        }
    }
    auto [reserve, basis] =
        state_.reservation(kind, folder_cap ? &*folder_cap : nullptr, warm, ceiling);
    SpaceJob job;
    job.id = ++next_id_;
    job.kind = std::string(kind);
    job.project = std::string(project);
    job.key = std::string(key);
    job.reserve = reserve;
    job.basis = basis;
    job.dev = hooks_.dev_of ? hooks_.dev_of(kind, project) : 0;
    state_.queue.push_back(job);
    const uint64_t queued_after = episode_starts_;
    for (int guard = 0; guard < 1000; ++guard) {
        const SpaceSample sample = hooks_.measure ? hooks_.measure() : state_.sample;
        state_.sample = sample;
        const FitDecision decision = state_.fits(sample, job);
        if (decision.ok && !state_.queue.empty() && state_.queue.front().id == job.id) {
            dequeue(job.id);
            state_.live.push_back(job);
            publish();
            return job;
        }
        const bool final = decision.why.starts_with("FUSE mount limit");
        if (!decision.ok && (final || exhausted_seq_ > queued_after)) {
            dequeue(job.id);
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
            IoError refused{EAGAIN,
                            "admission refused (" + what + "): " + std::string(kind) + " of project " +
                                std::string(project) + " reserves " + std::to_string(job.reserve) +
                                " bytes (" + job.basis + "); " + decision.why + consumers};
            return std::unexpected(std::move(refused));
        }
        if (!decision.ok) {
            episode();
        }
    }
    dequeue(job.id);
    return std::unexpected(IoError{EAGAIN, "admission ledger did not settle"});
}

void SpaceAdmissionLedger::folder_created(uint64_t id, bool ok) {
    auto found = std::find_if(state_.live.begin(), state_.live.end(),
                              [&](const SpaceJob &job) { return job.id == id; });
    if (found != state_.live.end()) {
        if (ok) {
            found->created = true;
        } else {
            state_.live.erase(found);
        }
    }
    publish();
}

void SpaceAdmissionLedger::drop_folder(std::string_view id) {
    state_.live.erase(
        std::remove_if(state_.live.begin(), state_.live.end(),
                       [&](const SpaceJob &job) {
                           return job.kind == "folder" && job.key == id && job.created;
                       }),
        state_.live.end());
    publish();
}

void SpaceAdmissionLedger::book_folder(std::string_view project, std::string_view id, uint64_t cap) {
    SpaceJob job;
    job.id = ++next_id_;
    job.kind = "folder";
    job.project = std::string(project);
    job.key = std::string(id);
    job.reserve = std::max<uint64_t>(cap, 1);
    job.basis = "folder cap";
    job.dev = hooks_.dev_of ? hooks_.dev_of("folder", project) : 0;
    job.created = true;
    state_.live.push_back(std::move(job));
}

} // namespace ws

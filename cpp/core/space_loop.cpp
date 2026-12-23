// SPDX-License-Identifier: GPL-2.0-or-later
//
// One iteration of the space loop (port of internal/engine/spaceloop.go
// loop's sampling half and startSpaceLoop's ledger; see space_loop.hpp).

#include "core/space_loop.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <thread>
#include <utility>

#include "core/folder_lifecycle.hpp"
#include "core/folder_repo.hpp"
#include "core/folder_shadow.hpp"
#include "core/journal.hpp"
#include "core/path_util.hpp"
#include "core/space_sample.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

/// The records filepath.Glob(<dir>/*.json) lists, sorted as Glob sorts. Glob's
/// "*" matches every byte but '/', a leading dot included, so "x.json.1" is
/// hidden (no ".json" suffix) and ".json" itself is a match.
std::vector<std::string> folder_record_files(const std::string &dir) {
    std::vector<std::string> files;
    auto listing = ovl::sys::stdfs::read_dir(dir);
    if (!listing) {
        return files;
    }
    for (const ovl::sys::stdfs::DirEntry &entry : *listing) {
        const std::string &name = entry.name;
        if (name.size() >= 5 && name.ends_with(".json")) {
            files.push_back(join_path(dir, name));
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

} // namespace

SpaceLoopState space_loop_start(const SpaceLoopInputs &inputs, const Sampler &sampler) {
    SpaceLoopState state;
    // startSpaceLoop: l.delegation is "ok", or why the leaf is not capped.
    if (inputs.delegation_error.empty()) {
        state.delegation = "ok";
    } else {
        state.delegation = std::string(kDelegationMissing) + ": " + inputs.delegation_error;
    }
    Layout layout;
    layout.root = inputs.root;
    // The records are loadFolder(<root>.State/folders/<id>.json), and STATE
    // is the fixture's: Go's cfg.State.
    layout.state = inputs.folder_state_dir.substr(0, inputs.folder_state_dir.rfind('/'));
    // Go's startSpaceLoop sets l.warm (warmSize: the base's snapshot usage via
    // the control client) and l.ceiling (reservationCeiling: 25 % of MemTotal)
    // just before it books the folders; space_loop_inputs and SpaceLoopRunner
    // carry both hooks, and reservation() reads them only in admit
    // (spaceloop.go:437). The one read that follows here is devOf below
    // (spaceloop.go:576, l.devOf over cfg.Root), and it is kept here because
    // that function cleans the path it is given (deviceOf's filepath.Clean).
    // bookFolder (spaceloop.go:575): every folder found at start is booked at
    // its recorded cap, for its lifetime, on the store's device (devOf).
    const uint64_t dev = sampler.stat_device(clean_path(inputs.root)).value_or(0);
    for (const std::string &file : folder_record_files(inputs.folder_state_dir)) {
        const std::string base = file.substr(file.rfind('/') + 1);
        auto record = load_folder(layout, base.substr(0, base.size() - 5));
        if (!record) {
            continue; // Go skips a record that does not load
        }
        SpaceJob job;
        job.id = ++state.ledger.next_id;
        job.kind = "folder";
        job.project = record->project;
        job.key = record->id.empty() ? base.substr(0, base.size() - 5) : record->id;
        job.reserve = std::max<uint64_t>(record->max_upper_bytes < 0 ? 0 : static_cast<uint64_t>(record->max_upper_bytes), 1);
        job.basis = "folder cap";
        job.dev = dev;
        job.created = true;
        state.ledger.live.push_back(job);
    }
    return state;
}

SpaceLoopRunner::SpaceLoopRunner(SpaceLoopState state, SpaceLoopInputs inputs, Sampler sampler, std::string state_path)
    : state_(std::move(state)), inputs_(std::move(inputs)), sampler_(std::move(sampler)), state_path_(std::move(state_path)) {
    SpaceLedgerHooks hooks;
    hooks.measure = [this] {
        return take_space_sample(inputs_.engine_paths, inputs_.root, inputs_.quota, inputs_.service_cgroup, sampler_);
    };
    hooks.dev_of = [this](std::string_view, const std::string &) -> uint64_t {
        return sampler_.stat_device(clean_path(inputs_.root)).value_or(0);
    };
    hooks.warm = inputs_.warm;
    hooks.folder_cap = inputs_.folder_cap;
    hooks.ceiling = [this](std::string_view, const std::string &) -> std::pair<uint64_t, std::string> {
        return reservation_ceiling(meminfo("MemTotal", sampler_.paths));
    };
    hooks.consumers = inputs_.consumers;
    hooks.log = inputs_.log;
    hooks.steps = inputs_.steps;
    hooks.default_reserve = inputs_.default_reserve;
    hooks.state_path = state_path_;
    hooks.delegation = state_.delegation;
    runtime_ = std::make_unique<SpaceLedger>(std::move(hooks), &state_.ledger, &mu_);
}

SpaceLoopRunner::~SpaceLoopRunner() {
    // A destructor must not leave the thread running against a state that is
    // about to die: stop() is idempotent and joins.
    stop();
}

void SpaceLoopRunner::start() {
    if (started_) {
        return;
    }
    stop_requested_.store(false);
    started_ = true;
    thread_ = std::thread([this] { run(); });
}

void SpaceLoopRunner::stop() {
    if (!started_) {
        return;
    }
    stop_requested_.store(true);
    {
        std::lock_guard lock(mu_);
        stopping_ = true;
    }
    if (runtime_) {
        runtime_->kick();
    }
    wake_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
    if (episode_thread_.joinable()) {
        episode_thread_.join();
    }
    started_ = false;
}

void SpaceLoopRunner::sync_folders() {
    struct ShadowBooking {
        std::string project;
        uint64_t cap = 0;
        uint64_t bytes = 0;
        uint64_t dev = 0;
    };
    std::map<std::string, uint64_t> charged;
    std::map<std::string, ShadowBooking> shadows;
    Layout layout;
    layout.root = inputs_.root;
    layout.state = inputs_.folder_state_dir.substr(0, inputs_.folder_state_dir.rfind('/'));
    for (const std::string &file : folder_record_files(inputs_.folder_state_dir)) {
        const std::string base = file.substr(file.rfind('/') + 1);
        auto record = load_folder(layout, base.substr(0, base.size() - 5));
        if (!record) continue;
        const std::string id = record->id;
        charged[id] = dir_bytes(folder_upper(*record));
        if (record->git && !record->git->repo.empty()) {
            const std::string repo = shadow_repo(*record);
            const std::string private_dir = std::filesystem::path(record->git->repo).parent_path().parent_path().string();
            shadows.emplace(id, ShadowBooking{record->project,
                std::max<uint64_t>(record->max_upper_bytes < 0 ? 0 : static_cast<uint64_t>(record->max_upper_bytes), 1),
                dir_bytes(repo), sampler_.stat_device(private_dir).value_or(0)});
        }
        if (record->kind == "overlay" && record->snapshot) {
            // The snapshot is a copy of the upper, so the upper's cap.
            const std::string dir = std::filesystem::path(record->snapshot->dir).parent_path().string();
            shadows.emplace(id, ShadowBooking{record->project,
                std::max<uint64_t>(record->max_upper_bytes < 0 ? 0 : static_cast<uint64_t>(record->max_upper_bytes), 1),
                dir_bytes(dir), sampler_.stat_device(dir).value_or(0)});
        }
    }
    std::string view_bytes;
    {
        std::lock_guard lock(mu_);
        std::map<std::string, bool> booked;
        for (auto it = state_.ledger.live.begin(); it != state_.ledger.live.end();) {
            if (it->kind != "folder" || !it->created) {
                ++it;
                continue;
            }
            const auto charge = charged.find(it->key);
            if (charge == charged.end()) {
                it = state_.ledger.live.erase(it);
                continue;
            }
            if (it->shadow) {
                booked[it->key] = true;
                if (const auto shadow = shadows.find(it->key); shadow != shadows.end()) {
                    it->upper = shadow->second.bytes;
                    it->reserve = shadow->second.cap;
                }
            } else {
                it->upper = charge->second;
            }
            ++it;
        }
        for (const auto &[id, shadow] : shadows) {
            if (!charged.contains(id) || booked.contains(id)) continue;
            state_.ledger.live.push_back(SpaceJob{++state_.ledger.next_id, "folder", shadow.project, id, shadow.cap,
                                                  "folder shadow cap", shadow.dev, true, shadow.bytes, true});
        }
        // Go's syncFolders ends with l.cond.Broadcast() under l.mu and then
        // l.publish() outside it: waiters wake to the new bookings and the
        // status view carries them at once instead of at the next 5 s sample.
        sync_counters_locked();
        if (runtime_) {
            runtime_->notify_waiters_locked();
        }
        wake_.notify_all();
        view_bytes = space_view_bytes(state_.ledger, state_.ledger.sample.at, state_.delegation,
                                      state_.running, state_.episodes);
    }
    if (!state_path_.empty()) {
        if (auto wrote = atomic_write(state_path_, view_bytes); !wrote) {
            // Go's publish logs its write failure and the loop goes on
            // (spaceloop.go:626: logger.Warn with path and error).
            if (inputs_.log) {
                inputs_.log("WARN", "space ledger: write status view",
                            {{"path", state_path_}, {"error", wrote.error().to_string()}});
            }
        }
    }
}

std::size_t SpaceLoopRunner::live_jobs() const {
    std::lock_guard lock(mu_);
    return state_.ledger.live.size();
}

std::expected<SpaceJob, std::string> SpaceLoopRunner::admit(const CancelContext *ctx, const std::string &kind,
                                                             const std::string &project, const std::string &key) {
    return runtime_->admit(ctx, kind, project, key);
}

void SpaceLoopRunner::folder_created(const SpaceJob &job, bool ok) { runtime_->folder_created(job, ok); }

void SpaceLoopRunner::drop_folder(const std::string &id) { runtime_->drop_folder(id); }

void SpaceLoopRunner::kick() { runtime_->kick(); }

SpaceLedgerSnapshot SpaceLoopRunner::snapshot() const { return runtime_->snapshot(); }

void SpaceLoopRunner::sync_counters_locked() {
    if (!runtime_) {
        return;
    }
    const SpaceLedgerSnapshot snap = runtime_->snapshot_locked();
    state_.running = snap.running;
    state_.episodes = snap.episodes;
    state_.episode_starts = snap.episode_starts;
    state_.exhausted_seq = snap.exhausted_seq;
}

void SpaceLoopRunner::run() {
    // time.Ticker maintains its cadence independently of the iteration.
    std::unique_lock lock(mu_);
    auto next = std::chrono::steady_clock::now() + kSpaceSampleInterval;
    bool buffered_tick = false;
    while (!stopping_) {
        bool kicked = false;
        if (!buffered_tick) {
            // Go's select (spaceloop.go:706-712): ctx.Done, the 5 s ticker or
            // the cap-1 trigger. A kick does not advance the ticker's next
            // deadline; a missed ticker tick is retained once below.
            lock.unlock();
            const SpaceLedger::WaitEvent event = runtime_->wait_event_until(next, &stop_requested_);
            lock.lock();
            if (event == SpaceLedger::WaitEvent::Stop || stopping_) {
                return;
            }
            if (event == SpaceLedger::WaitEvent::Kick) {
                kicked = true;
            } else {
                next += kSpaceSampleInterval;
            }
        }
        buffered_tick = false;
        // Go's loop: s := l.measure() outside l.mu, observe(s) under it,
        // publish() builds the view under l.mu and writes the file outside it
        // (spaceloop.go ~714-717, ~617-637). A slow statfs must not hold mu_
        // against sync_folders() or live_jobs().
        lock.unlock();
        const SpaceSample sample =
            take_space_sample(inputs_.engine_paths, inputs_.root, inputs_.quota, inputs_.service_cgroup, sampler_);
        const bool short_now = runtime_->observe(sample);
        lock.lock();
        sync_counters_locked();
        wake_.notify_all();
        const std::string view = space_view_bytes(state_.ledger, state_.ledger.sample.at, state_.delegation,
                                                  state_.running, state_.episodes);
        lock.unlock();
        if (!state_path_.empty()) {
            if (auto wrote = atomic_write(state_path_, view); !wrote) {
                // publish logs its write failure and the daemon goes on
                // (spaceloop.go:626: logger.Warn with path and error).
                if (inputs_.log) {
                    inputs_.log("WARN", "space ledger: write status view",
                                {{"path", state_path_}, {"error", wrote.error().to_string()}});
                }
            }
        }
        if (short_now && !stop_requested_.load() && !runtime_->idle_retry_suppressed(kicked)) {
            // spaceloop.go:720-727: a short sample starts the ordered reclaim
            // episode unless the sampler's idle retry is suppressed after an
            // exhausted episode (once per P, queue empty, not kicked). Go's
            // `go l.episode(ctx)` runs it in its own goroutine so the 5 s
            // samples and publish go on; stop() cancels the episode's ctx and
            // joins the thread. At most one episode thread is live at a time.
            if (!episode_active_.exchange(true)) {
                if (episode_thread_.joinable()) {
                    episode_thread_.join();
                }
                episode_thread_ = std::thread([this] {
                    CancelContext episode_ctx;
                    episode_ctx.cancelled = &stop_requested_;
                    runtime_->episode(&episode_ctx);
                    episode_active_.store(false);
                });
            }
        }
        lock.lock();
        const auto now = std::chrono::steady_clock::now();
        while (next <= now) {
            next += kSpaceSampleInterval;
            buffered_tick = true;
        }
    }
}

std::expected<SpaceLoopOnce, IoError> space_loop_once(SpaceLoopState &state, const SpaceLoopInputs &inputs,
                                                      const Sampler &sampler, std::string_view state_path) {
    // loop(): s := l.measure(); short := l.observe(s); l.publish().
    SpaceLoopOnce once;
    once.sample = take_space_sample(inputs.engine_paths, inputs.root, inputs.quota, inputs.service_cgroup, sampler);
    SpaceLedgerState &ledger = state.ledger;
    ledger.sample = once.sample;
    once.short_now = ledger.short_now(once.sample);
    once.view = space_view_bytes(ledger, ledger.sample.at, state.delegation, state.running, state.episodes);
    if (!state_path.empty()) {
        if (auto wrote = atomic_write(state_path, once.view); !wrote) {
            return std::unexpected(wrote.error());
        }
    }
    return once;
}

} // namespace ws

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
    // just before it books the folders. Nothing calls either of them during
    // the start: bookFolder computes reservation() only in admit (spaceloop.go
    // :437), and the port has no admit. The one read that follows is devOf
    // below (spaceloop.go:576, l.devOf over cfg.Root), and it is kept here
    // because that function cleans the path it is given (deviceOf's
    // filepath.Clean).
    // bookFolder (spaceloop.go:575): every folder found at start is booked at
    // its recorded cap, for its lifetime, on the store's device (devOf).
    const uint64_t dev = sampler.stat_device(clean_path(inputs.root)).value_or(0);
    uint64_t next_id = 0;
    for (const std::string &file : folder_record_files(inputs.folder_state_dir)) {
        const std::string base = file.substr(file.rfind('/') + 1);
        auto record = load_folder(layout, base.substr(0, base.size() - 5));
        if (!record) {
            continue; // Go skips a record that does not load
        }
        SpaceJob job;
        job.id = ++next_id;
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
    SpaceAdmissionHooks hooks;
    hooks.measure = [this] {
        return take_space_sample(inputs_.engine_paths, inputs_.root, inputs_.quota, inputs_.service_cgroup,
                                 sampler_);
    };
    hooks.dev_of = [this](std::string_view, std::string_view) {
        return sampler_.stat_device(clean_path(inputs_.root)).value_or(0);
    };
    hooks.warm = [](std::string_view, std::string_view) { return uint64_t{0}; };
    if (inputs_.folder_cap) {
        hooks.folder_cap = [this](std::string_view project) -> std::optional<uint64_t> {
            return inputs_.folder_cap(project);
        };
    }
    hooks.ceiling = [this](std::string_view, std::string_view) -> std::optional<std::pair<uint64_t, std::string>> {
        const uint64_t total = meminfo("MemTotal", sampler_.paths);
        if (total == 0) {
            return std::nullopt;
        }
        auto capped = reservation_ceiling(total);
        if (capped.first == 0) {
            return std::nullopt;
        }
        return capped;
    };
    hooks.publish = [this](const SpaceLedgerState &ledger, std::string_view at, bool running, uint64_t episodes) {
        if (state_path_.empty()) {
            return;
        }
        (void)atomic_write(state_path_, space_view_bytes(ledger, at, state_.delegation, running, episodes));
    };
    hooks.state_path = state_path_;
    hooks.delegation = state_.delegation;
    admission_ = std::make_shared<SpaceAdmissionLedger>(std::move(hooks));
    admission_->state() = state_.ledger;
    admission_->state().default_reserve = inputs_.default_reserve;
}

std::expected<SpaceJob, IoError> SpaceLoopRunner::admit(std::string_view kind, std::string_view project,
                                                        std::string_view key) {
    std::lock_guard lock(ledger_mu_);
    return admission_->admit(kind, project, key);
}

void SpaceLoopRunner::folder_created(uint64_t id, bool ok) {
    std::lock_guard lock(ledger_mu_);
    admission_->folder_created(id, ok);
}

void SpaceLoopRunner::drop_folder(std::string_view id) {
    std::lock_guard lock(ledger_mu_);
    admission_->drop_folder(id);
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
    started_ = true;
    thread_ = std::thread([this] { run(); });
}

void SpaceLoopRunner::stop() {
    if (!started_) {
        return;
    }
    {
        std::lock_guard lock(mu_);
        stopping_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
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
    }
    std::string view_bytes;
    {
        std::lock_guard lock(ledger_mu_);
        SpaceLedgerState &ledger = admission_->state();
        std::map<std::string, bool> booked;
        for (auto it = ledger.live.begin(); it != ledger.live.end();) {
            if (it->kind != "folder" || !it->created) {
                ++it;
                continue;
            }
            const auto charge = charged.find(it->key);
            if (charge == charged.end()) {
                it = ledger.live.erase(it);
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
        uint64_t next_id = 0;
        for (const SpaceJob &job : ledger.live) next_id = std::max(next_id, job.id);
        for (const auto &[id, shadow] : shadows) {
            if (!charged.contains(id) || booked.contains(id)) continue;
            ledger.live.push_back(SpaceJob{++next_id, "folder", shadow.project, id, shadow.cap,
                                           "folder shadow cap", shadow.dev, true, shadow.bytes, true});
        }
        // Go's syncFolders ends with l.cond.Broadcast() under l.mu and then
        // l.publish() outside it: waiters wake to the new bookings and the
        // status view carries them at once instead of at the next 5 s sample.
        wake_.notify_all();
        view_bytes = space_view_bytes(ledger, ledger.sample.at, state_.delegation, state_.running,
                                      state_.episodes);
    }
    if (!state_path_.empty()) {
        if (auto wrote = atomic_write(state_path_, view_bytes); !wrote) {
            // Go's publish logs its write failure and the loop goes on.
            std::fprintf(stderr, "space ledger: write status view: %s\n", wrote.error().to_string().c_str());
        }
    }
}

std::size_t SpaceLoopRunner::live_jobs() const {
    std::lock_guard lock(ledger_mu_);
    return admission_->state().live.size();
}

void SpaceLoopRunner::run() {
    // time.Ticker maintains its cadence independently of the iteration.
    std::unique_lock lock(mu_);
    auto next = std::chrono::steady_clock::now() + kSpaceSampleInterval;
    bool buffered_tick = false;
    while (!stopping_) {
        if (!buffered_tick) {
            wake_.wait_until(lock, next, [this] { return stopping_; });
            if (stopping_) {
                return;
            }
            next += kSpaceSampleInterval;
        }
        buffered_tick = false;
        // Go's loop: s := l.measure() outside l.mu, observe(s) under it,
        // publish() builds the view under l.mu and writes the file outside it
        // (spaceloop.go ~714-717, ~617-637). A slow statfs must not hold mu_
        // against sync_folders() or live_jobs().
        lock.unlock();
        // loop(): sample outside the lock, observe and build the view through
        // the admission ledger, then publish outside it.
        const SpaceSample sample =
            take_space_sample(inputs_.engine_paths, inputs_.root, inputs_.quota, inputs_.service_cgroup, sampler_);
        std::string view;
        {
            std::lock_guard ledger_lock(ledger_mu_);
            admission_->observe(sample);
            wake_.notify_all();
            view = space_view_bytes(admission_->state(), sample.at, state_.delegation, state_.running,
                                    state_.episodes);
        }
        if (!state_path_.empty()) {
            if (auto wrote = atomic_write(state_path_, view); !wrote) {
                // publish logs its write failure and the daemon goes on (Go).
                std::fprintf(stderr, "space ledger: write status view: %s\n", wrote.error().to_string().c_str());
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

// SPDX-License-Identifier: GPL-2.0-or-later
//
// One iteration of the space loop (port of internal/engine/spaceloop.go
// loop's sampling half and startSpaceLoop's ledger; see space_loop.hpp).

#include "core/space_loop.hpp"

#include <algorithm>
#include <cstdint>
#include <string>

#include "core/folder_lifecycle.hpp"
#include "core/journal.hpp"
#include "core/path_util.hpp"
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

SpaceLoopState space_loop_start(const SpaceLoopInputs &inputs, const std::string &folder_state_dir,
                                const Sampler &sampler) {
    SpaceLoopState state;
    // startSpaceLoop: l.delegation is "ok", or why the leaf is not capped.
    if (inputs.delegation_error.empty()) {
        state.delegation = "ok";
    } else {
        state.delegation = std::string(kDelegationMissing) + ": " + inputs.delegation_error;
    }
    Layout layout;
    layout.root = inputs.root;
    // bookFolder (spaceloop.go:575): every folder found at start is booked at
    // its recorded cap, for its lifetime, on the store's device (devOf).
    const uint64_t dev = sampler.stat_device(inputs.root).value_or(0);
    uint64_t next_id = 0;
    for (const std::string &file : folder_record_files(folder_state_dir)) {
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

// SPDX-License-Identifier: GPL-2.0-or-later
//
// The `sweep` body after commands::dispatch_main has parsed its FlagSet, loaded
// the configuration, installed logging and applied the state-format gate.

#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace ws::commands {
struct EngineConfig;
}

namespace ws {

/// What the sweep body produced after dispatch has handled shared preflight.
struct ControlSweepRun {
    int code = 0;
    std::string stdout_text;
};

/// Runs only main.go's sweep body (gc.go sweep and its result line). The common
/// dispatch supplies the parsed roots and flags plus the already-loaded config.
ControlSweepRun control_sweep_run(const commands::EngineConfig &cfg, const std::vector<std::string> &roots,
                                  bool apply, bool everything);

/// strconv.Atoi: optional sign, then digits only, int64's range. OUT is the
/// value; false on any other text (strconv's syntax and range errors).
bool atoi_go(std::string_view text, int64_t &out);

} // namespace ws

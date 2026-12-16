// SPDX-License-Identifier: GPL-2.0-or-later
//
// main.go's sweep case after dispatch has completed its shared FlagSet,
// configuration, logging, state-format and plugin-dial steps.

#include "core/control_sweep.hpp"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <climits>
#include <string>
#include <utility>
#include <vector>

#include "core/commands.hpp"
#include "core/gc_sweep.hpp"

namespace ws {

bool atoi_go(std::string_view text, int64_t &out) {
    if (text.empty()) return false;
    bool negative = false;
    std::size_t at = 0;
    if (text.front() == '+' || text.front() == '-') {
        negative = text.front() == '-';
        at = 1;
    }
    if (at == text.size()) return false;
    int64_t value = 0;
    for (; at < text.size(); ++at) {
        if (text[at] < '0' || text[at] > '9') return false;
        const int digit = text[at] - '0';
        if (value > (INT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    out = negative ? -value : value;
    return true;
}

ControlSweepRun control_sweep_run(const commands::EngineConfig &cfg, const std::vector<std::string> &roots,
                                  bool apply, bool everything) {
    ControlSweepRun run;
    GcSweepConfig sweep_cfg;
    sweep_cfg.root = cfg.root;
    sweep_cfg.state = cfg.state;
    sweep_cfg.projects = cfg.projects;
    sweep_cfg.protect = cfg.protect;
    const int timeout_s = cfg.sweep_timeout_seconds;
    const auto stop_at = std::chrono::system_clock::now() + std::chrono::seconds(timeout_s);
    const auto lock_timeout = std::chrono::milliseconds(static_cast<long long>(cfg.lock_timeout_seconds) * 1000);
    auto swept = gc_sweep(sweep_cfg, roots, apply, everything, stop_at, timeout_s, lock_timeout);

    GcSweepResult result;
    if (swept) {
        result = *swept;
    } else {
        result.logs = swept.error().logs;
    }
    for (const GcSweepLog &record : result.logs) {
        std::vector<Attr> attrs;
        attrs.reserve(record.attrs.size());
        for (const GcSweepAttr &attr : record.attrs) {
            switch (attr.kind) {
            case GcSweepAttr::Kind::String:
                attrs.push_back(Attr::str(attr.key, attr.text));
                break;
            case GcSweepAttr::Kind::Int:
                attrs.push_back(Attr::integer(attr.key, attr.i));
                break;
            case GcSweepAttr::Kind::Bool:
                attrs.push_back(Attr::str(attr.key, attr.b ? "true" : "false"));
                break;
            }
        }
        commands::command_record(record.level, record.msg, attrs);
    }
    for (const std::string &name : result.first_order) {
        run.stdout_text += name + "\n";
    }
    char line[256];
    std::snprintf(line, sizeof line, "kept=%d eligible=%d removed=%d failed=%d left=%d leases_removed=%d apply=%s\n",
                  result.kept, result.eligible, result.removed, result.failed, result.left, result.leases_removed,
                  apply ? "true" : "false");
    run.stdout_text += line;
    if (swept) {
        return run;
    }
    run.code = gc_sweep_timeout_seconds(swept.error().text) ? 75 : 1;
    commands::command_failure(swept.error().to_string(), run.code);
    return run;
}

} // namespace ws

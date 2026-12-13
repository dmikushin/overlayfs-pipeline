// SPDX-License-Identifier: GPL-2.0-or-later
//
// Read-only domain commands the request child runs (one child per request,
// ruling R8): status, ps, list, head, config, logs. The Go sources are
// status.go, git_source.go ps, gc.go list, publication.go readHead,
// daemon.go's dispatch of config and logs (main.go:475-484), explain.go
// logsOfRequest, and the request banner plus the final audit record in
// ops.go setupLogging / main.go's deferred logger.Error. Other commands stay
// the stub child.

#pragma once

#include <cstdint>
#include <cstdio>
#include <expected>
#include <string>
#include <string_view>

namespace ws::commands {

/// The paths and thresholds status/ps/list/head read. Field names are the Go
/// Config json tags. A missing numeric field is Go's zero, not the init flag
/// default: init writes the default into the file.
struct EngineConfig {
    std::string path;
    std::string root;
    std::string socket;
    std::string state;
    std::string view;
    std::string projects;
    std::string log_file;
    std::string user_quota;
    uint64_t min_free_bytes = 0;
    uint64_t max_backend_bytes = 0;
    int log_keep = 0;
    int64_t log_max_bytes = 0;
};

/// status, ps, list, head, config, logs. The request child runs these; every
/// other command stays the stub.
bool domain_command(std::string_view name);

/// Parse a config file. PATH is recorded so status can print it.
std::expected<EngineConfig, std::string> load_config(std::string path);

/// What the Go daemon writes before it serves: daemon.json, the reserve pool
/// (fillReserve: counter and four spares), an empty snapshot store, the lease
/// directory, and a space view so status can copy daemon_memory_max out.
/// The sampler loop is not this slice; the view is the ledger's published
/// document with a zero sample, which is enough for the keys status copies.
std::expected<void, std::string> prepare_serving(const EngineConfig &cfg);

/// `--request <command> [flags...]`. Config comes from BUILD_SNAPSHOTTER_CONFIG.
/// Returns the process exit code.
int request_main(int argc, char **argv);

} // namespace ws::commands

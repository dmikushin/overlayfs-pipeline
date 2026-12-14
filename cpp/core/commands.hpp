// SPDX-License-Identifier: GPL-2.0-or-later
//
// Read-only domain commands the request child runs (one child per request,
// ruling R8): status, ps, list, head. The Go sources are status.go,
// git_source.go ps, gc.go list, publication.go readHead, the reserve pool of
// reserve.go, the space breakdown of breakdown.go, the project-kind
// generation of git_base.go, the quota sentence of durable.go, and the
// request banner and the failure record of ops.go setupLogging / main.go.
// Other commands stay the stub child.

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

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
    /// log_max_bytes truncates the audit log's positioning header (Go's LogMaxBytes); log_keep is how many rotated
    /// logs the engine.logs sentence names (Go's LogKeep).
    uint64_t log_max_bytes = 0;
    uint64_t log_keep = 0;
    /// project_paths (Go's Config ProjectPaths): the directories a project
    /// file's path must lie under.
    std::vector<std::string> project_paths;
    /// error is the loader's own refusal (Go's "config loader: <path>: ...")
    /// when the document the daemon was given is not acceptable. Go reads the
    /// file inside every request child, so its daemon keeps serving and each
    /// request answers exit 75 with this text; this program refuses to serve
    /// that document and says so. Empty when the document loaded.
    std::string error;
};

/// status, ps, list, head. The request child runs these; every other command
/// stays the stub.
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

/// The config loader's refusal as this program states it: one slog text record
/// at level=ERROR with the sentence (clipped), the program as "component" and
/// exit=1, since Go's loader logs through the package logger before dispatch
/// runs; a sentence this program wrote itself (prefix "commands:") keeps its
/// plain line. Called by the request child, and by the server's own start for
/// a document this program cannot read at all.
std::string config_refusal_text(const std::string &error);

/// load_serving_config reads the daemon's document at PATH the way the Go
/// daemon's start does: a document that does not parse, or that validate
/// refuses, does not stop the daemon (Go reads the file again in every
/// request and refuses the request instead). Only a file that cannot be read
/// at all is returned as an error; otherwise the config carries the loader's
/// refusal in `error` and the request child answers exit 75 with it.
std::expected<EngineConfig, std::string> load_serving_config(const std::string &path);

} // namespace ws::commands

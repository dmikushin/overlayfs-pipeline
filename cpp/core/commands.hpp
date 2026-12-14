// SPDX-License-Identifier: GPL-2.0-or-later
//
// Read-only domain commands the request child runs (one child per request,
// ruling R8): status, ps, list, head, config, logs. The Go sources are
// status.go, git_source.go ps, gc.go list, publication.go readHead,
// daemon.go's dispatch of config and logs (main.go:475-484), explain.go
// logsOfRequest and readAudit, and the request banner plus the failure record
// in ops.go setupLogging / main.go's deferred logger.Error. Other commands
// stay the stub child.

#pragma once

#include <cstdint>
#include <cstdio>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/space_loop.hpp"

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
    /// log_max_bytes truncates the audit log and one request transcript (Go's
    /// LogMaxBytes); log_keep is how many rotated logs (and, multiplied by
    /// log_max_bytes, the budget of the request transcripts) the reader walks
    /// (Go's LogKeep).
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
    /// error_record is stderr's text when `error` is the config loader's own
    /// record (slog text with time=, level=ERROR, msg=, component=, exit=);
    /// what the request child prints verbatim instead of wrapping it again.
    std::string error_record;
};

/// status, ps, list, head, config, logs. The request child runs these; every
/// other command stays the stub.
bool domain_command(std::string_view name);

/// Parse a config file. PATH is recorded so status can print it.
std::expected<EngineConfig, std::string> load_config(std::string path);

/// load_config without the raised floor, for a caller that must not lose the
/// document: a file that does not parse, and a document validate refuses,
/// become EngineConfig::error with the other fields still read; only a file
/// that cannot be read is an error.
std::expected<EngineConfig, std::string> load_config_or_refusal(std::string path);

/// What the Go daemon writes before it serves: daemon.json, the reserve pool
/// (fillReserve: counter and four spares), an empty snapshot store, the lease
/// directory, and a space view so status can copy daemon_memory_max out.
/// The sampler loop is not this slice; the view is the ledger's published
/// document with a zero sample, which is enough for the keys status copies.
std::expected<void, std::string> prepare_serving(const EngineConfig &cfg);

/// startSpaceLoop's inputs (spaceloop.go:1039-1079): the engine paths, the
/// store and its quota, the folder records' directory, the delegated service,
/// setupJobCgroups' refusal (read under inputs.cgroup_paths, the cgroup root a
/// caller may stand in for /sys/fs/cgroup) and the document's
/// service_memory_max_bytes.
ws::SpaceLoopInputs space_loop_inputs(const EngineConfig &cfg);

/// The running space loop: the ledger between iterations, its inputs and the
/// ticker thread. Held by whatever serves the daemon for as long as it serves;
/// destroying it stops the thread (SpaceLoopRunner's destructor).
struct SpaceLoopSession {
    SpaceLoopSession() = default;
    /// Neither copy nor move: the ticker thread holds POINTERS to
    /// input_storage and state, so another object would tie it to the wrong
    /// ones. start_space_loop builds it in the optional's storage in place.
    SpaceLoopSession(const SpaceLoopSession &) = delete;
    SpaceLoopSession &operator=(const SpaceLoopSession &) = delete;
    SpaceLoopSession(SpaceLoopSession &&) = delete;
    SpaceLoopSession &operator=(SpaceLoopSession &&) = delete;
    /// Declaration order matters: runner is destroyed first and joins on a
    /// state and inputs that are still alive.
    SpaceLoopInputs input_storage;
    SpaceLoopState state;
    std::unique_ptr<SpaceLoopRunner> runner;
};

/// startSpaceLoop (spaceloop.go:1039): publish_space_loop's ledger, and then
/// Go's `go l.loop(ctx)` -- one iteration every kSpaceSampleInterval until the
/// session is destroyed, which is the daemon's shutdown (ctx.Done). A document
/// the loader refuses (cfg.error set) starts no loop, as the daemon is refused
/// that document. The returned session owns the loop and is never moved or
/// copied (SpaceLoopSession); a unique_ptr keeps it in a fixed address.
std::optional<std::unique_ptr<SpaceLoopSession>> start_space_loop(const EngineConfig &cfg);

/// `--request <command> [flags...]`. Config comes from BUILD_SNAPSHOTTER_CONFIG.
/// Returns the process exit code.
int request_main(int argc, char **argv);

/// The config loader's refusal as this program states it: one slog text record
/// at level=ERROR with the WHOLE sentence (Go's loader error reaches
/// main.go:134's logger.Error unclipped), the program as "component" and
/// exit=1, since Go's loader logs through the package logger before dispatch
/// runs; a sentence this program wrote itself (prefix "commands:") keeps its
/// plain line. Called by the request child and by the server's own start.
std::string config_refusal_text(const std::string &error);

/// load_serving_config reads the daemon's document at PATH the way the Go
/// daemon's start does: a document that does not parse, or that validate
/// refuses, does not stop the daemon (Go reads the file again in every
/// request and refuses the request instead). Only a file that cannot be read
/// at all is returned as an error; otherwise the config carries the loader's
/// refusal in `error` and every request answers exit 1 with the record.
std::expected<EngineConfig, std::string> load_serving_config(const std::string &path);

} // namespace ws::commands

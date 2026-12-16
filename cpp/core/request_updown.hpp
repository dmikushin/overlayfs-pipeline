// SPDX-License-Identifier: GPL-2.0-or-later
//
// The request child's `up` and `down`: what `workspaced up` and
// `workspaced down -config FILE` do after loadConfig (internal/engine/main.go
// :294-467) on top of the landed store functions (project.hpp project_up and
// project_down, overlay_base.hpp overlay_up).
//
// The child is one process per request, ruling R8: commands::request_main
// reads the daemon's config (commands.hpp) and hands up/down here, argv being
// the request's words after the command name (`up -file-fd 3 ...`,
// `down -project alpha -purge`). The descriptors the flags name are this
// process's own 0, 1, 2, 3, ... as the control server left them (Go's
// cmd.ExtraFiles: files[3] is the child's 3).
//
// What a client sees is Go's: the request-id line (ops.go setupLogging:99-107),
// the flag parse's own messages (main.go:350-355), the command's stdout, its
// failure record as the logger writes it (main.go:125-137, 405-420), and the
// exit status exitCode gives the error (main.go:185-200).

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "core/commands.hpp"

namespace ws::request {

/// True when the request's command is one this file runs.
bool handles(std::string_view command);

enum class SpoolFailureKind { Usage, Refusal, Other };

struct SpoolFailure {
    SpoolFailureKind kind;
    std::string text;
};

/// spool's bounded, idle-aware stream copy (modules.go:235-265). LIMIT is the
/// caller's maxSpoolBytes: production supplies Go's 16 GiB constant; tests use
/// a small value to exercise the same refusal without a multi-GiB transfer.
/// An empty result means BYTES holds the complete stream.
std::expected<void, SpoolFailure> spool_bounded(int fd, std::string_view what,
                                                std::chrono::milliseconds idle, int64_t limit,
                                                std::string &bytes);

/// daemon.go strictMountOwners: pre-read an up's project descriptor, enforce
/// its stream limits in the daemon, replace it with identical seekable bytes,
/// and return only stream-level refusals. Project-file parse failures remain
/// the child's responsibility.
struct UpPrecheck {
    int exit = 0;
    std::string error;
};
UpPrecheck precheck_up(const commands::EngineConfig &cfg, const std::vector<std::string> &argv,
                       std::vector<int> &fds);

/// The up/down FlagSet output dispatch_main parsed before loading configuration.
struct UpDownFlags {
    std::string command;
    std::vector<std::string> positional;
    int64_t file_fd = -1;
    std::string kind;
    int64_t tar_fd = -1;
    int64_t tar_bytes = 0;
    std::string tar_sha256;
    int64_t objects_fd = -1;
    std::string tip;
    int64_t modules_fd = -1;
    std::string project;
    bool purge = false;
};

/// `up` (git and overlay) and `down` (incl. -purge), after dispatch_main has
/// parsed their flags once and loaded CFG. LINE_MAX_BYTES is the config's
/// line_max_bytes (0: Go's default, 1 MiB).
int run_updown(const UpDownFlags &flags, const commands::EngineConfig &cfg, int line_max_bytes);
/// Test-facing direct invocation adapter; production dispatch_main parses once.
int run_updown(const std::vector<std::string> &argv, const commands::EngineConfig &cfg, int line_max_bytes);

} // namespace ws::request

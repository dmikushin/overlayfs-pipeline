// SPDX-License-Identifier: GPL-2.0-or-later
//
// The daemon's config file as a request child reads it (internal/engine
// config.go Config, loadConfig config.go:238-274, parseConfig:262-274,
// validate:300-417): the keys the sweep command reads are typed, every other
// key of Go's struct is known by name (a key it does not have is Go's
// DisallowUnknownFields refusal), and every rule of validate is checked here,
// so a config Go refuses is refused with Go's sentence.

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace ws {

struct ControlConfig {
    std::string path;
    // The four required paths (config.go:302-307) and the optional ones
    // (config.go:308-327).
    std::string root;
    std::string socket;
    std::string state;
    std::string view;
    std::string control;
    std::string projects;
    std::string shadow_root;
    std::string previous_log_file;
    std::string log_file;
    std::vector<std::string> project_paths;
    // The numbers validate bounds (config.go:346-407).
    int64_t log_max_bytes = 0;
    int64_t service_memory_max_bytes = 0;
    int64_t line_max_bytes = 0;
    int64_t log_keep = 0;
    int64_t migrations_log_max_bytes = 0;
    int64_t checkpoint_depth = 0;
    std::string user_quota;
    int64_t maintenance_every = 0;
    int64_t maintenance_interval_seconds = 0;
    int64_t maintenance_min_interval_seconds = 0;
    int64_t lock_timeout_seconds = 600;
    int64_t publication_wait_seconds = 0;
    int64_t max_clients = 0;
    int64_t max_clients_per_uid = 0;
    int64_t read_only_clients = 0;
    int64_t readonly_plugin_timeout_seconds = 0;
    int64_t sweep_timeout_seconds = 60;
    int64_t restore_timeout_seconds = 0;
    int64_t reap_interval_seconds = 0;
    int64_t request_timeout_seconds = 0;
    int64_t cleanup_timeout_seconds = 0;
    std::vector<std::string> protect;
};

/// loadConfig (config.go:238): the file at PATH, else $BUILD_SNAPSHOTTER_CONFIG.
/// The error text is Go's: a usage sentence without a config path, else
/// "config loader: ..." naming the operation that failed.
std::expected<ControlConfig, std::string> load_control_config(const std::string &path);

} // namespace ws

// SPDX-License-Identifier: GPL-2.0-or-later
//
// The daemon's config file as a request child reads it (internal/engine
// config.go Config, loadConfig config.go:238-274, parseConfig:262-274): the
// keys the sweep command needs are typed, every other key is kept as its raw
// JSON value so a later reader can find what it needs. A key the struct does
// not know is a refusal, as Go's decoder.DisallowUnknownFields refuses it.

#pragma once

#include <expected>
#include <string>
#include <vector>

namespace ws {

struct ControlConfig {
    std::string path;
    std::string root;
    std::string socket;
    std::string state;
    std::string view;
    std::string log_file;
    std::string projects;
    int lock_timeout_seconds = 600;
    int sweep_timeout_seconds = 60;
    std::vector<std::string> protect;
    std::vector<std::string> project_paths;
};

/// loadConfig (config.go:238): the file at PATH, else $BUILD_SNAPSHOTTER_CONFIG.
/// The error text is Go's: a usage sentence without a config path, else
/// "config loader: ..." naming the operation that failed.
std::expected<ControlConfig, std::string> load_control_config(const std::string &path);

} // namespace ws

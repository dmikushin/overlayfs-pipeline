// SPDX-License-Identifier: GPL-2.0-or-later
// Differential-test driver for the production encoding/json-compatible decoder.
#include "core/control_config.hpp"
#include "core/fsread.hpp"
#include "core/json_go.hpp"

#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

std::string unbase64(const std::string &text) {
    static const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    unsigned bits = 0;
    int have = 0;
    for (const unsigned char c : text) {
        if (c == '=') break;
        const std::size_t at = alphabet.find(c);
        if (at == std::string::npos) return {};
        bits = (bits << 6) | static_cast<unsigned>(at);
        have += 6;
        if (have >= 8) {
            have -= 8;
            out.push_back(static_cast<char>(bits >> have));
            bits &= (1U << have) - 1;
        }
    }
    return out;
}

ws::json::Value config_value(const ws::ControlConfig &c) {
    using V = ws::json::Value;
    // This is engine.Config's json.Marshal field order and omitempty contract,
    // not ControlConfig's production serialization (which it has none of).
    std::vector<std::pair<std::string, V>> out = {
        {"root", V::string(c.root)}, {"socket", V::string(c.socket)}, {"state", V::string(c.state)},
        {"view", V::string(c.view)}, {"log_file", V::string(c.log_file)},
    };
    if (!c.previous_log_file.empty()) out.emplace_back("previous_log_file", V::string(c.previous_log_file));
    out.emplace_back("log_max_bytes", V::integer(c.log_max_bytes));
    out.emplace_back("log_keep", V::integer(c.log_keep));
    auto optional_integer = [&](std::string key, int64_t value) {
        if (value != 0) out.emplace_back(std::move(key), V::integer(value));
    };
    auto optional_unsigned = [&](std::string key, uint64_t value) {
        if (value != 0) out.emplace_back(std::move(key), V::number(std::to_string(value)));
    };
    optional_integer("migrations_log_max_bytes", c.migrations_log_max_bytes);
    optional_integer("service_memory_max_bytes", c.service_memory_max_bytes);
    optional_integer("line_max_bytes", c.line_max_bytes);
    out.emplace_back("checkpoint_depth", V::integer(c.checkpoint_depth));
    out.emplace_back("min_free_bytes", V::number(std::to_string(c.min_free_bytes)));
    optional_unsigned("default_reservation_bytes", c.default_reservation_bytes);
    optional_unsigned("default_worktree_reservation_bytes", c.default_worktree_reservation_bytes);
    out.emplace_back("max_backend_bytes", V::number(std::to_string(c.max_backend_bytes)));
    out.emplace_back("user_quota", V::string(c.user_quota));
    out.emplace_back("maintenance_every", V::integer(c.maintenance_every));
    out.emplace_back("maintenance_min_interval_seconds", V::integer(c.maintenance_min_interval_seconds));
    optional_integer("maintenance_interval_seconds", c.maintenance_interval_seconds);
    out.emplace_back("lock_timeout_seconds", V::integer(c.lock_timeout_seconds));
    out.emplace_back("publication_wait_seconds", V::integer(c.publication_wait_seconds));
    out.emplace_back("cleanup_timeout_seconds", V::integer(c.cleanup_timeout_seconds));
    out.emplace_back("protect", c.protect_present ? V::strings(c.protect) : V::null());
    if (!c.projects.empty()) out.emplace_back("projects", V::string(c.projects));
    out.emplace_back("control", V::string(c.control));
    if (!c.project_paths.empty()) out.emplace_back("project_paths", V::strings(c.project_paths));
    if (!c.shadow_root.empty()) out.emplace_back("shadow_root", V::string(c.shadow_root));
    if (!c.folders.empty()) out.emplace_back("folders", V::string(c.folders));
    if (!c.fuse_overlayfs.empty()) out.emplace_back("fuse_overlayfs", V::string(c.fuse_overlayfs));
    out.emplace_back("max_clients", V::integer(c.max_clients));
    optional_integer("max_clients_per_uid", c.max_clients_per_uid);
    optional_integer("read_only_clients", c.read_only_clients);
    out.emplace_back("request_timeout_seconds", V::integer(c.request_timeout_seconds));
    out.emplace_back("reap_interval_seconds", V::integer(c.reap_interval_seconds));
    out.emplace_back("sweep_timeout_seconds", V::integer(c.sweep_timeout_seconds));
    out.emplace_back("readonly_plugin_timeout_seconds", V::integer(c.readonly_plugin_timeout_seconds));
    out.emplace_back("restore_timeout_seconds", V::integer(c.restore_timeout_seconds));
    optional_unsigned("quota_bytes", c.quota_bytes);
    return V::object(std::move(out));
}

ws::json::Value decoded_config(std::string_view input) {
    using V = ws::json::Value;
    const auto value = ws::decode_control_config(input);
    if (!value) return V::object({{"error", V::string(value.error())}});
    return V::object({{"ok", V::boolean(true)}, {"value", config_value(*value)}});
}

std::string json_string_bytes(std::string_view input) {
    std::string out;
    for (std::size_t at = 0; at < input.size();) {
        const auto lead = static_cast<unsigned char>(input[at]);
        std::size_t width = lead < 0x80 ? 1 : (lead >= 0xc2 && lead <= 0xdf ? 2 : (lead >= 0xe0 && lead <= 0xef ? 3 : (lead >= 0xf0 && lead <= 0xf4 ? 4 : 0)));
        bool valid = width != 0 && at + width <= input.size();
        for (std::size_t i = 1; valid && i < width; ++i) valid = (static_cast<unsigned char>(input[at + i]) & 0xc0) == 0x80;
        if (valid && width == 3 && ((lead == 0xe0 && static_cast<unsigned char>(input[at + 1]) < 0xa0) ||
                                    (lead == 0xed && static_cast<unsigned char>(input[at + 1]) >= 0xa0))) valid = false;
        if (valid && width == 4 && ((lead == 0xf0 && static_cast<unsigned char>(input[at + 1]) < 0x90) ||
                                    (lead == 0xf4 && static_cast<unsigned char>(input[at + 1]) > 0x8f))) valid = false;
        if (valid) {
            out.append(input.substr(at, width));
            at += width;
        } else {
            out += "\xEF\xBF\xBD";
            ++at;
        }
    }
    return out;
}

ws::json::Value decoded_fsread(std::string_view input) {
    using V = ws::json::Value;
    const auto request = ws::fsread::decode_request(input);
    if (!request) return V::object({{"error", V::string(request.error())}});
    return V::object({{"ok", V::boolean(true)},
                      {"value", V::object({{"group", V::string(request->group)},
                                             {"config_path", V::string(request->config_path)},
                                             {"config", V::string(request->has_config ? json_string_bytes(request->config_raw) : "")}})}});
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    std::ifstream corpus(argv[1]);
    std::string line;
    while (std::getline(corpus, line)) {
        const std::string input = unbase64(line);
        std::cout << ws::json::Value::object({{"config", decoded_config(input)}, {"fsread", decoded_fsread(input)}}).dump() << '\n';
    }
    return corpus.eof() ? 0 : 2;
}

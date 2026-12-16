// SPDX-License-Identifier: GPL-2.0-or-later
// Differential-test driver for the production encoding/json-compatible decoder.
#include "core/control_config.hpp"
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
    return V::object({
        {"root", V::string(c.root)}, {"socket", V::string(c.socket)}, {"state", V::string(c.state)},
        {"view", V::string(c.view)}, {"log_file", V::string(c.log_file)},
        {"log_max_bytes", V::integer(c.log_max_bytes)}, {"log_keep", V::integer(c.log_keep)},
        {"checkpoint_depth", V::integer(c.checkpoint_depth)}, {"min_free_bytes", V::number(std::to_string(c.min_free_bytes))},
        {"max_backend_bytes", V::number(std::to_string(c.max_backend_bytes))}, {"user_quota", V::string(c.user_quota)},
        {"maintenance_every", V::integer(c.maintenance_every)},
        {"maintenance_min_interval_seconds", V::integer(c.maintenance_min_interval_seconds)},
        {"maintenance_interval_seconds", V::integer(c.maintenance_interval_seconds)},
        {"lock_timeout_seconds", V::integer(c.lock_timeout_seconds)},
        {"publication_wait_seconds", V::integer(c.publication_wait_seconds)},
        {"cleanup_timeout_seconds", V::integer(c.cleanup_timeout_seconds)}, {"protect", V::strings(c.protect)},
        {"control", V::string(c.control)}, {"max_clients", V::integer(c.max_clients)},
        {"request_timeout_seconds", V::integer(c.request_timeout_seconds)}, {"reap_interval_seconds", V::integer(c.reap_interval_seconds)},
        {"sweep_timeout_seconds", V::integer(c.sweep_timeout_seconds)},
        {"readonly_plugin_timeout_seconds", V::integer(c.readonly_plugin_timeout_seconds)},
        {"restore_timeout_seconds", V::integer(c.restore_timeout_seconds)},
    });
}

ws::json::Value decoded_config(std::string_view input) {
    using V = ws::json::Value;
    const auto value = ws::decode_control_config(input);
    if (!value) return V::object({{"error", V::string(value.error())}});
    return V::object({{"ok", V::boolean(true)}, {"value", config_value(*value)}});
}

ws::json::Value decoded_fsread(std::string_view input) {
    using V = ws::json::Value;
    std::vector<std::pair<std::string, ws::JsonMember>> members;
    std::string error;
    if (!ws::go_json_members(input, "main.fsReadRequest", members, error)) {
        return V::object({{"error", V::string(error)}});
    }
    std::string group;
    std::string path;
    // The generated corpus keeps config absent. fs-read itself uses this exact
    // member decoder for group/config_path; RawMessage is tested separately by
    // its production helper cases.
    for (const auto &[key, value] : members) {
        if (key == "group") {
            if (value.kind != "string" && value.kind != "null")
                return V::object({{"error", V::string(ws::go_json_field_type_error(value.kind, "fsReadRequest", key, "string"))}});
            if (value.kind == "string") group = value.text;
        } else if (key == "config_path") {
            if (value.kind != "string" && value.kind != "null")
                return V::object({{"error", V::string(ws::go_json_field_type_error(value.kind, "fsReadRequest", key, "string"))}});
            if (value.kind == "string") path = value.text;
        }
    }
    return V::object({{"ok", V::boolean(true)}, {"value", V::object({{"group", V::string(group)}, {"config_path", V::string(path)}})}});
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

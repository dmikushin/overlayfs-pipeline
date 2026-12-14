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
#include <utility>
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
    // The numbers validate bounds (config.go:346-407), in the Go field's own
    // type (int, int64 or uint64): the type decides which numbers the decoder
    // takes, and its name is what a refusal says ("of type uint64"). An int
    // field is int64 here, which is int on this 64-bit host, as Go's is.
    int64_t log_max_bytes = 0;                // int64
    int64_t service_memory_max_bytes = 0;     // int64
    int64_t line_max_bytes = 0;               // int64
    int64_t log_keep = 0;                     // int
    int64_t migrations_log_max_bytes = 0;     // int64
    int64_t checkpoint_depth = 0;             // int
    std::string user_quota;
    int64_t maintenance_every = 0;            // int
    int64_t maintenance_interval_seconds = 0; // int
    int64_t maintenance_min_interval_seconds = 0; // int
    int64_t lock_timeout_seconds = 0;         // int
    int64_t publication_wait_seconds = 0;     // int
    int64_t max_clients = 0;                  // int
    int64_t max_clients_per_uid = 0;          // int
    int64_t read_only_clients = 0;            // int
    int64_t readonly_plugin_timeout_seconds = 0; // int
    int64_t sweep_timeout_seconds = 0;        // int
    int64_t restore_timeout_seconds = 0;      // int
    int64_t reap_interval_seconds = 0;        // int
    int64_t request_timeout_seconds = 0;      // int
    int64_t cleanup_timeout_seconds = 0;      // int
    // The uint64 fields (config.go:57-67, 146): a negative number is refused
    // by the decoder, and the whole 64-bit range is taken.
    uint64_t min_free_bytes = 0;
    uint64_t max_backend_bytes = 0;
    uint64_t quota_bytes = 0;
    uint64_t default_reservation_bytes = 0;
    uint64_t default_worktree_reservation_bytes = 0;
    std::vector<std::string> protect;
};

/// loadConfig (config.go:238): the file at PATH, else $BUILD_SNAPSHOTTER_CONFIG.
/// The error text is Go's: a usage sentence without a config path, else
/// "config loader: ..." naming the operation that failed.
std::expected<ControlConfig, std::string> load_control_config(const std::string &path);

/// One member of a decoded JSON document, for the readers outside the config
/// loader that take Go's own sentences from its decoder (project.cpp's record).
struct JsonMember {
    /// encoding/json's name of the value's type: "null", "bool", "number",
    /// "string", "array", "object".
    std::string kind;
    std::string text;  ///< a string's bytes, or a number's text as the file has it
    bool boolean = false;  ///< a bool's value
};

/// Go's json.Unmarshal of TEXT into a struct, which is what Go's
/// "cannot unmarshal" sentences name: OUT gets every member in file order,
/// unknown members included (the caller ignores what it does not know), and
/// ERROR is the sentence when TEXT is not one JSON value ("invalid character
/// 'o' in literal null (expecting 'u')") or is not an object ("json: cannot
/// unmarshal array into Go value of type <GO_TYPE>").
bool go_json_members(std::string_view text, std::string_view go_type,
                     std::vector<std::pair<std::string, JsonMember>> &out, std::string &error);

/// "json: cannot unmarshal <KIND> into Go struct field <GO_STRUCT>.<FIELD> of
/// type <GO_TYPE>"; KIND is "number 1.5" for a refused number.
std::string go_json_field_type_error(std::string_view kind, std::string_view go_struct, std::string_view field,
                                     std::string_view go_type);

/// strconv.ParseInt(TEXT, 10, 64) takes TEXT: what an int field of Go takes.
bool go_json_int64_takes(std::string_view text);

/// TEXT as that int64.
int64_t go_json_int64(std::string_view text);

} // namespace ws

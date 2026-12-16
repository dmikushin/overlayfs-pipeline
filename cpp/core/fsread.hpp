// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <expected>
#include <map>
#include <string>
#include <vector>

namespace ws::fsread {

inline constexpr char kHelperEnv[] = "BUILD_SNAPSHOTTER_FS_READ_HELPER";

struct Request {
    std::string group;
    std::string config_path;
    std::string config_raw;
    bool has_config = false;
};

/// Decode the request exactly as fs-read's production helper does. The config
/// member remains its original RawMessage bytes for the subsequent Config
/// decoder.
std::expected<Request, std::string> decode_request(std::string_view input);

/// `fs-read`: one JSON request on stdin, one JSON reply on stdout.
int main();

struct HelperResult {
    std::string stdout_text;
    std::string stderr_text;
    int exit_status = 0;
};

/// The abstract-socket mark name shared by every bounded filesystem helper.
std::string fs_read_name(const std::string &group, const std::string &path);

/// Run this binary with ARGV in its own session. The caller supplies the
/// in-flight NAME, stdin bytes and deadline; the runner owns every descriptor.
/// A timeout kills but deliberately does not wait for the helper, preserving
/// the abandonment mark until a D-state helper really returns.
std::expected<HelperResult, std::string> run_helper(const std::string &op, const std::string &name,
                                                     const std::vector<std::string> &argv,
                                                     const std::map<std::string, std::string> &env,
                                                     const std::string &stdin_bytes, int bound_ms);

/// Read PATH through an isolated helper and then parse its returned bytes. No
/// caller filesystem descriptor reaches the helper, and a stuck read expires
/// after Go's fixed configReadBound.
std::expected<std::string, std::string> read_config_bounded(const std::string &path);

struct FormatReply {
    int64_t value = 0;
    std::string error;
    bool refusal = false;
    /// readStateFormat reports this so migrateState writes only an absent
    /// format record, never rewrites the current recorded format.
    bool recorded = false;
};

/// Read the state format through the fs-read helper, bounded by
/// request_timeout_seconds as checkStateFormatBounded does in Go.
std::expected<FormatReply, std::string> read_format_bounded(const std::string &config_path, const std::string &state,
                                                            int64_t request_timeout_seconds);

} // namespace ws::fsread

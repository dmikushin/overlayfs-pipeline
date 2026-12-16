// SPDX-License-Identifier: GPL-2.0-or-later
//
// Control-socket request boundary (internal/engine/daemon.go:38-43, 50,
// 132-224, 971-1038). Names and refusal text are the Go daemon's. Domain
// commands are not this file: check_request stops where a process would start.

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace ws::control {

inline constexpr int kMaxRequest = 64 * 1024;
inline constexpr int kMaxDescriptors = 6;
inline constexpr int kExitFailure = 1;
inline constexpr int kExitUsage = 2;
inline constexpr int kExitTempfail = 75;
inline constexpr int kExitConfig = 78;

std::string folder_paths(const std::vector<std::string> &args);

/// The live service socket. This process must not bind, connect, or unlink it
/// (tests/protocol/README.md: the recordings are a temporary socket).
inline constexpr std::string_view kLiveSocket = "/run/overlayfs-pipeline/control.sock";

inline constexpr std::string_view kPeerUidEnv = "BUILD_SNAPSHOTTER_PEER_UID";
inline constexpr std::string_view kPeerPidEnv = "BUILD_SNAPSHOTTER_PEER_PID";
inline constexpr std::string_view kPeerCmdlineEnv = "BUILD_SNAPSHOTTER_PEER_CMDLINE";
inline constexpr std::string_view kDaemonPidEnv = "BUILD_SNAPSHOTTER_DAEMON_PID";
inline constexpr std::string_view kRequestEnv = "BUILD_SNAPSHOTTER_REQUEST";
inline constexpr std::string_view kRequestQuietEnv = "BUILD_SNAPSHOTTER_REQUEST_QUIET";
/// The engine sets it in the descendants of its request's first process;
/// such a process writes neither the banner nor the transcript (ops.go).
inline constexpr std::string_view kRequestNestedEnv = "BUILD_SNAPSHOTTER_REQUEST_NESTED";

struct Request {
    std::vector<std::string> argv;
    bool quiet = false;
    std::vector<std::string> tips;
};

struct Reply {
    int exit_code = 0;
    std::string error;
    std::string request;
    std::vector<std::string> folder_head;
};

/// encoding/json.Marshal of controlReply (daemon.go:216-224): field order
/// exit, error, request; omitempty drops an empty error or request.
std::string marshal_reply(const Reply &reply);

/// The line, without its newline. The error is Go's `parse request: %w`
/// (daemon.go:1031-1033): a syntax error is encoding/json's SyntaxError text,
/// a type error is its UnmarshalTypeError text. Measured against go1.27.1.
std::expected<Request, std::string> parse_request(std::string_view line);

/// encoding/json's syntax error for TEXT as json.Unmarshal reports it: the
/// scanner's "invalid character 'x' ..." sentence at the byte it broke on, or
/// "unexpected end of JSON input" for an unfinished value. Empty when TEXT is
/// one JSON value followed only by whitespace.
std::string json_syntax_error(std::string_view text);

/// checkRequest (daemon.go:132-202). Empty when the request may start a
/// process. Otherwise the refusal text, which the socket writes as exit 2.
std::string check_request(const std::vector<std::string> &argv, int extra);

/// readOnlyCommands (daemon.go:848).
bool read_only_command(std::string_view command);

/// First 12 hex digits of a random id (ops.go newID, daemon.go:1074).
std::string new_request_id();

/// True when PATH is the live socket, or a path whose realpath is. The caller
/// must not then bind or connect.
bool is_live_socket(std::string_view path);

std::string busy_unread_uid(unsigned uid, int held, int cap);
std::string busy_unread_total(int held);
std::string busy_running_uid(unsigned uid, int held, int cap);
std::string busy_running_total(int held);


} // namespace ws::control

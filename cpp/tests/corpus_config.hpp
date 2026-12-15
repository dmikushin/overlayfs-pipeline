// SPDX-License-Identifier: GPL-2.0-or-later
//
// The pipeline config the protocol corpus is recorded against: the one Go's
// initPipeline writes for the arguments internal/engine/protocol_corpus_test.go
// startCorpusDaemon passes (internal/engine/config.go:421-514), field for
// field, in its order, with the same two-space indent and the values those
// flags' defaults leave. The goldens in tests/protocol are Go's answers over
// exactly this file, and this port's loader reads Go's validate: a
// hand-written subset is a config Go refuses (measured: "control must be an
// absolute canonical path other than /, got """), which is no pipeline at all.
// The text is the Go probe binary's `init` output for those arguments
// (/home/marcusmae/scratch/overlayfs-pipeline/swarm/w8a3/initprobe). Both
// corpus tests (control_corpus_test.cpp, control_client_test.cpp) write it.

#pragma once

#include <gtest/gtest.h>

#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "core/commands.hpp"
#include "core/json_go.hpp"

namespace ws::test {

/// The arguments `init` is given for the corpus (the same list
/// internal/engine/protocol_corpus_test.go startCorpusDaemon passes).
inline std::vector<std::string> corpus_init_args(const std::string &root) {
    return {"-config", root + "/config.json", "-root", root + "/root", "-socket", root + "/s/plugin.sock",
            "-state", root + "/state", "-view", root + "/view", "-projects", root + "/projects",
            "-project-path", root + "/src", "-control", root + "/s/control.sock", "-log-file",
            root + "/audit.jsonl", "-user-quota", "off", "-min-free-bytes", "0", "-line-max-bytes", "1024",
            "-request-timeout", "1", "-cleanup-timeout", "1", "-readonly-plugin-timeout", "5", "-reap-interval", "3600",
            "-maintenance-interval", "3600", "-maintenance-min-interval", "3600", "-max-clients", "1",
            "-max-clients-per-uid", "1", "-read-only-clients", "1"};
}

/// Writes ROOT/config.json through the port's own `init` (commands_ops.cpp,
/// config.go initPipeline): the flag set, Config.validate's sentences, the
/// directories it makes and the one JSON document it writes. Before this, the
/// fixture wrote the text itself, and nothing proved the port's writer equal to
/// Go's; now every corpus test that reads this file also runs init.
///
/// Go never forks: initPipeline's one line on clientStdout is the caller's
/// stdout, which here is the test binary's. This fixture takes that line back
/// out of stdout while it calls init: ControlCorpus.
/// ServerDiesWithTheTestProcessThatStartedIt forks a server child from a test
/// whose body wrote the config first, and an inherited line would arrive at the
/// test as the child's report (measured: the child's report began with this
/// config path, then the pid line).
inline std::string normalize_corpus_json(std::string text) {
    static const std::set<std::string> volatile_keys{
        "time", "pid", "daemon_pid", "peer_pid", "child", "seconds", "boot_id", "invocation", "daemon_started",
        "daemon_uptime_seconds", "started", "used_bytes", "used_inodes", "free_bytes", "free_inodes", "release",
        "daemon_release", "fs_avail_bytes", "memory_current_bytes", "memory_limit_bytes", "space", "space_breakdown", "quota"};
    std::function<json::Value(const json::Value &)> normalize = [&](const json::Value &value) {
        if (value.is_object()) {
            std::vector<std::pair<std::string, json::Value>> fields;
            for (const auto &[key, child] : value.object()) {
                fields.emplace_back(key, volatile_keys.contains(key) ? json::Value::string("<" + key + ">") : normalize(child));
            }
            return json::Value::object(std::move(fields));
        }
        if (value.is_array()) {
            std::vector<json::Value> values;
            for (const auto &child : value.array()) {
                values.push_back(normalize(child));
            }
            return json::Value::array(std::move(values));
        }
        return value;
    };
    std::string out;
    std::size_t begin = 0;
    while (begin <= text.size()) {
        const std::size_t end = text.find('\n', begin);
        std::string line = text.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        const std::size_t first = line.find_first_not_of(" \t");
        if (first != std::string::npos) {
            const std::string trimmed = line.substr(first);
            if (trimmed.front() == '{' || trimmed.front() == '[') {
                if (const auto parsed = json::parse(trimmed)) {
                    line.replace(first, trimmed.size(), normalize(*parsed).dump());
                }
            }
        }
        out += line;
        if (end == std::string::npos) {
            break;
        }
        out += '\n';
        begin = end + 1;
    }
    for (const auto &[escaped, literal] : std::vector<std::pair<std::string, std::string>>{
             {"\\u003c", "<"}, {"\\u003e", ">"}, {"\\u0026", "&"}}) {
        for (std::size_t at = 0; (at = out.find(escaped, at)) != std::string::npos;) {
            out.replace(at, escaped.size(), literal);
            at += literal.size();
        }
    }
    return out;
}

inline std::string write_corpus_config(const std::string &root) {
    std::fflush(stdout);
    const int saved = ::dup(STDOUT_FILENO);
    const int sink = ::open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (saved < 0 || sink < 0 || ::dup2(sink, STDOUT_FILENO) < 0) {
        ADD_FAILURE() << "write_corpus_config: cannot set stdout aside: " << std::strerror(errno);
        if (saved >= 0) {
            ::close(saved);
        }
        if (sink >= 0) {
            ::close(sink);
        }
        return {};
    }
    const std::vector<std::string> args = corpus_init_args(root);
    const int code = ws::commands::run_init(args);
    std::fflush(stdout);
    ::dup2(saved, STDOUT_FILENO);
    ::close(saved);
    ::close(sink);
    if (code != 0) {
        ADD_FAILURE() << "init " << root << "/config.json failed; see stderr";
        return {};
    }
    return root + "/config.json";
}

} // namespace ws::test

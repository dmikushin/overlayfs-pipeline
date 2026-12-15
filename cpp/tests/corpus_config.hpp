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

#include <filesystem>
#include <fstream>
#include <string>

namespace ws::test {

/// Writes ROOT/config.json as Go's `init` writes it for the corpus arguments,
/// and makes the directories initPipeline makes (config.go:471-492).
inline std::string write_corpus_config(const std::string &root) {
    const std::string path = root + "/config.json";
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "{\n"
           "  \"root\": \"" + root + "/root\",\n"
           "  \"socket\": \"" + root + "/s/plugin.sock\",\n"
           "  \"state\": \"" + root + "/state\",\n"
           "  \"view\": \"" + root + "/view\",\n"
           "  \"log_file\": \"" + root + "/audit.jsonl\",\n"
           "  \"log_max_bytes\": 16777216,\n"
           "  \"log_keep\": 4,\n"
           "  \"line_max_bytes\": 1024,\n"
           "  \"checkpoint_depth\": 24,\n"
           "  \"min_free_bytes\": 0,\n"
           "  \"default_reservation_bytes\": 1073741824,\n"
           "  \"default_worktree_reservation_bytes\": 268435456,\n"
           "  \"max_backend_bytes\": 0,\n"
           "  \"user_quota\": \"off\",\n"
           "  \"maintenance_every\": 8,\n"
           "  \"maintenance_min_interval_seconds\": 3600,\n"
           "  \"maintenance_interval_seconds\": 3600,\n"
           "  \"lock_timeout_seconds\": 600,\n"
           "  \"publication_wait_seconds\": 3600,\n"
           "  \"cleanup_timeout_seconds\": 1,\n"
           "  \"protect\": null,\n"
           "  \"projects\": \"" + root + "/projects\",\n"
           "  \"control\": \"" + root + "/s/control.sock\",\n"
           "  \"project_paths\": [\n"
           "    \"" + root + "/src\"\n"
           "  ],\n"
           "  \"max_clients\": 1,\n"
           "  \"max_clients_per_uid\": 1,\n"
           "  \"read_only_clients\": 1,\n"
           "  \"request_timeout_seconds\": 1,\n"
           "  \"reap_interval_seconds\": 3600,\n"
           "  \"sweep_timeout_seconds\": 60,\n"
           "  \"readonly_plugin_timeout_seconds\": 5,\n"
           "  \"restore_timeout_seconds\": 1800\n"
           "}\n";
    out.close();
    for (const std::string &dir : {root + "/root", root + "/s", root + "/state", root + "/view",
                                   root + "/projects", root + "/src"}) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
    }
    return path;
}

} // namespace ws::test

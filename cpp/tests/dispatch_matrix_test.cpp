// SPDX-License-Identifier: GPL-2.0-or-later

#include "support.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <fcntl.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "core/json_go.hpp"

#ifndef WS_CONTROL
#error "WS_CONTROL must name wscore_control"
#endif
#ifndef WS_PROTOCOL
#error "WS_PROTOCOL must name the protocol goldens"
#endif

namespace {

struct Result {
    int code = -1;
    std::string out;
    std::string err;
};

Result invoke(const std::vector<std::string> &words, const std::string &dir, const std::string &config) {
    const std::string out_path = dir + "/stdout";
    const std::string err_path = dir + "/stderr";
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::mkdir(dir.c_str(), 0700);
        const int out = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        const int err = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (out < 0 || err < 0 || !ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent ||
            ::dup2(out, STDOUT_FILENO) < 0 || ::dup2(err, STDERR_FILENO) < 0) {
            ::_exit(127);
        }
        ::close(out);
        ::close(err);
        ::unsetenv("BUILD_SNAPSHOTTER_CONFIG");
        const std::string missing_control = (std::filesystem::path(dir).parent_path() / "missing-control.sock").string();
        ::setenv("BUILD_SNAPSHOTTER_CONTROL", missing_control.c_str(), 1);
        if (!config.empty()) {
            ::setenv("BUILD_SNAPSHOTTER_CONFIG", config.c_str(), 1);
        }
        std::vector<char *> argv;
        for (const std::string &word : words) {
            argv.push_back(const_cast<char *>(word.c_str()));
        }
        argv.push_back(nullptr);
        ::execv(argv[0], argv.data());
        ::_exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, ws::test::read_file(out_path), ws::test::read_file(err_path)};
}

std::string normalize(std::string text, std::string_view root) {
    const std::string root_text(root);
    for (std::size_t at = 0; (at = text.find(root_text, at)) != std::string::npos;) {
        text.replace(at, root_text.size(), "<root>");
        at += sizeof("<root>") - 1;
    }
    const auto space_field = [&text](std::string_view key) {
        for (std::size_t at = 0; (at = text.find(key, at)) != std::string::npos;) {
            const std::size_t begin = at + key.size();
            const std::size_t end = text.find(' ', begin);
            const std::size_t value_end = end == std::string::npos ? text.size() : end;
            text.replace(begin, value_end - begin, "<value>");
            at = begin + sizeof("<value>") - 1;
        }
    };
    const auto json_field = [&text](std::string_view key, bool quoted) {
        for (std::size_t at = 0; (at = text.find(key, at)) != std::string::npos;) {
            const std::size_t begin = at + key.size();
            std::size_t end = begin;
            if (quoted) {
                end = text.find('"', begin);
            } else {
                if (end == text.size() || text[end] < '0' || text[end] > '9') {
                    at = begin + 1;
                    continue;
                }
                while (end < text.size() && text[end] >= '0' && text[end] <= '9') {
                    ++end;
                }
            }
            if (end == std::string::npos) {
                break;
            }
            text.replace(begin, end - begin, "<value>");
            at = begin + sizeof("<value>") - 1;
        }
    };
    for (std::size_t at = 0; (at = text.find("release=", at)) != std::string::npos;) {
        const std::size_t begin = at + sizeof("release=") - 1;
        const std::size_t end = text.find('\n', begin);
        text.replace(begin, (end == std::string::npos ? text.size() : end) - begin, "<release>");
        at = begin + sizeof("<release>") - 1;
    }
    for (std::size_t at = 0; (at = text.find("time=", at)) != std::string::npos;) {
        const std::size_t begin = at + sizeof("time=") - 1;
        const std::size_t end = text.find(' ', begin);
        const std::size_t value_end = end == std::string::npos ? text.size() : end;
        text.replace(begin, value_end - begin, "<time>");
        at = begin + sizeof("<time>") - 1;
    }
    space_field("request=");
    space_field("invocation=");
    space_field("pid=");
    json_field("\"time\":\"", true);
    json_field("\"request\":\"", true);
    json_field("\"invocation\":\"", true);
    json_field("\"pid\":\"", true);
    json_field("\"pid\":", false);
    for (std::size_t at = 0; (at = text.find("\"pid\":<value>", at)) != std::string::npos;) {
        const std::size_t value = at + sizeof("\"pid\":") - 1;
        text.replace(value, sizeof("<value>") - 1, "\"<value>\"");
        at = value + sizeof("\"<value>\"") - 1;
    }
    for (std::size_t at = 0; (at = text.find("(", at)) != std::string::npos;) {
        const std::size_t release = at + 1;
        const std::size_t line_end = text.find('\n', release);
        const std::size_t suffix = text.find(" reads format ", release);
        if (suffix == std::string::npos || (line_end != std::string::npos && suffix >= line_end)) {
            at = release;
            continue;
        }
        text.replace(release, suffix - release, "<release>");
        at = release + sizeof("<release>") - 1;
    }
    return text;
}

std::string string_field(const ws::json::Value &row, std::string_view name) {
    const ws::json::Value *field = row.field(name);
    return field == nullptr ? std::string{} : field->str();
}

TEST(Dispatch, GoMatrix) {
    const auto parsed = ws::json::parse(ws::test::read_file(std::string(WS_PROTOCOL) + "/dispatch-matrix.json"));
    ASSERT_TRUE(parsed.has_value()) << parsed.error();
    ASSERT_TRUE(parsed->is_array());
    ASSERT_EQ(parsed->array().size(), 85U);

    ws::test::TempDir dir;
    const std::string root = std::filesystem::canonical(dir.path()).string();
    const std::string state = root + "/state";
    const std::string config = root + "/config.json";
    ASSERT_EQ(::mkdir(state.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir((root + "/root").c_str(), 0700), 0);
    ASSERT_EQ(::mkdir((root + "/view").c_str(), 0700), 0);
    ASSERT_EQ(::mkdir((root + "/projects").c_str(), 0700), 0);
    ASSERT_EQ(::mkdir((root + "/src").c_str(), 0700), 0);
    std::ofstream(config) << "{\"root\":\"" << root << "/root\",\"socket\":\"" << root
                          << "/s/plugin.sock\",\"state\":\"" << state << "\",\"view\":\"" << root
                          << "/view\",\"log_file\":\"" << root << "/audit.jsonl\",\"log_max_bytes\":4096,\"log_keep\":1,\"projects\":\""
                          << root << "/projects\",\"project_paths\":[\"" << root << "/src\"],\"control\":\"" << root
                          << "/s/control.sock\",\"checkpoint_depth\":2,\"maintenance_every\":1,\"lock_timeout_seconds\":1,\"publication_wait_seconds\":1,\"sweep_timeout_seconds\":1,\"reap_interval_seconds\":1,\"cleanup_timeout_seconds\":1,\"request_timeout_seconds\":1,\"max_clients\":1,\"max_clients_per_uid\":1,\"user_quota\":\"off\"}\n";

    std::size_t equal = 0;
    for (const ws::json::Value &row : parsed->array()) {
        const ws::json::Value *argv_field = row.field("argv");
        ASSERT_NE(argv_field, nullptr);
        std::vector<std::string> argv{WS_CONTROL};
        for (const ws::json::Value &word : argv_field->array()) {
            argv.push_back(word.str());
        }
        const std::string format = string_field(row, "format");
        const std::string format_path = state + "/format_version";
        (void)::rmdir(format_path.c_str());
        (void)::unlink(format_path.c_str());
        if (format == "directory") {
            ASSERT_EQ(::mkdir(format_path.c_str(), 0700), 0);
        } else if (format != "none") {
            std::ofstream(format_path) << format << '\n';
        }
        const bool has_config = row.field("config")->boolean();
        const Result actual = invoke(argv, dir("matrix-" + std::to_string(equal)), has_config ? config : "");
        const int expected_code = static_cast<int>(row.field("exit")->integer());
        const std::string label = argv[1] + "/" + string_field(row, "case");
        const std::string actual_out = normalize(actual.out, root);
        const std::string actual_err = normalize(actual.err, root);
        const std::string expected_out = normalize(string_field(row, "stdout"), root);
        const std::string expected_err = normalize(string_field(row, "stderr"), root);
        bool row_equal = true;
        if (actual.code != expected_code) {
            ADD_FAILURE() << "command=" << argv[1] << " case=" << string_field(row, "case")
                          << " field=exit Go=" << expected_code << " C++=" << actual.code;
            row_equal = false;
        }
        if (actual_out != expected_out) {
            ADD_FAILURE() << "command=" << argv[1] << " case=" << string_field(row, "case")
                          << " field=stdout Go=" << ::testing::PrintToString(expected_out)
                          << " C++=" << ::testing::PrintToString(actual_out);
            row_equal = false;
        }
        if (actual_err != expected_err) {
            ADD_FAILURE() << "command=" << argv[1] << " case=" << string_field(row, "case")
                          << " field=stderr Go=" << ::testing::PrintToString(expected_err)
                          << " C++=" << ::testing::PrintToString(actual_err);
            row_equal = false;
        }
        if (row_equal) {
            ++equal;
        }
    }
    EXPECT_EQ(equal, 85U);
}

} // namespace

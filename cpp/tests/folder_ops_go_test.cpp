// SPDX-License-Identifier: GPL-2.0-or-later

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

#include "support.hpp"
#include "core/folder_lifecycle.hpp"

#ifndef WS_CONTROL
#error "WS_CONTROL must name wscore_control"
#endif
#ifndef WS_PROTOCOL
#error "WS_PROTOCOL must name tests/protocol"
#endif

namespace {

struct Result { int code; std::string out; std::string err; };

std::string fold(std::string text) {
    text = std::regex_replace(text, std::regex("time=[^ ]+"), "time=<time>");
    text = std::regex_replace(text, std::regex("request=[^ ]+"), "request=<request>");
    text = std::regex_replace(text, std::regex("invocation=[^ ]+"), "invocation=<invocation>");
    text = std::regex_replace(text, std::regex("pid=[0-9]+"), "pid=<pid>");
    return text;
}

std::optional<int64_t> self_start_ticks() {
    std::ifstream stat("/proc/self/stat");
    std::string text((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    const auto close = text.rfind(')');
    if (close == std::string::npos) return std::nullopt;
    std::istringstream fields(text.substr(close + 1));
    std::string field;
    for (int i = 0; i < 20; ++i) {
        if (!(fields >> field)) return std::nullopt;
    }
    return std::stoll(field);
}

Result folder_refusal(const ws::test::TempDir &dir, const std::vector<std::string> &command) {
    const std::string state = dir("state");
    EXPECT_EQ(::mkdir(state.c_str(), 0700), 0);
    std::ofstream(state + "/format_version") << "1\n";
    const std::string config = dir("config.json");
    {
        std::ofstream file(config);
        file << "{\"root\":\"" << dir("root") << "\",\"state\":\"" << state
             << "\",\"view\":\"" << dir("view") << "\",\"projects\":\"" << dir("projects")
             << "\",\"socket\":\"" << dir("socket") << "\",\"control\":\"" << dir("control.sock")
             << "\",\"log_file\":\"" << dir("audit.jsonl")
             << "\",\"log_max_bytes\":4096,\"log_keep\":1,\"checkpoint_depth\":2,\"maintenance_every\":1,\"lock_timeout_seconds\":1,\"publication_wait_seconds\":1,\"sweep_timeout_seconds\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":1,\"cleanup_timeout_seconds\":1,\"max_clients\":1,\"user_quota\":\"off\",\"project_paths\":[\"/source\"]}\n";
    }
    EXPECT_EQ(::mkdir(dir("projects").c_str(), 0700), 0);
    std::ofstream(dir("projects/p.json")) << "{\"file\":\"version: 1\\nproject: p\\npath: /source/p\\n\",\"epoch\":1,\"down\":false,\"kind\":\"overlay\"}\n";
    if (std::find(command.begin(), command.end(), "leased") != command.end() ||
        std::find(command.begin(), command.end(), "foreign") != command.end()) {
        ws::FolderRecord record;
        record.id = std::find(command.begin(), command.end(), "foreign") != command.end() ? "foreign" : "leased";
        record.project = "p";
        record.owner_uid = record.id == "foreign" ? ::geteuid() + 1 : ::geteuid();
        record.owner_gid = ::getegid();
        record.kind = "overlay";
        if ((std::find(command.begin(), command.end(), "release") != command.end() ||
             std::find(command.begin(), command.end(), "unlease") != command.end()) && record.id == "leased") {
            const auto start = self_start_ticks();
            if (!start) return {-1, {}, "cannot read test-holder start ticks"};
            record.lease = ws::FolderLease{::getpid(), *start, static_cast<int64_t>(::geteuid()), "go-holder",
                                            "2026-12-16T00:19:14Z", 0};
        }
        const auto saved = ws::save_folder(ws::Layout{dir("root"), state, dir("projects"), dir("control.sock")}, record);
        if (!saved) return {-1, {}, saved.error().text};
    }
    const std::string out_path = dir("stdout"), err_path = dir("stderr");
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        const int out = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        const int err = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (out < 0 || err < 0 || ::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent || ::dup2(out, 1) < 0 || ::dup2(err, 2) < 0) ::_exit(127);
        ::clearenv(); ::setenv("PATH", "/usr/bin:/bin", 1);
        if (std::find(command.begin(), command.end(), "foreign") != command.end() ||
            std::find(command.begin(), command.end(), "peer") != command.end()) {
            ::setenv("BUILD_SNAPSHOTTER_PEER_PID", std::to_string(parent).c_str(), 1);
            ::setenv("BUILD_SNAPSHOTTER_PEER_UID", std::to_string(::geteuid() + 2).c_str(), 1);
        }
        // Copy tests/record_folderops_go.py: it directly invokes folder.
        std::vector<std::string> arguments{WS_CONTROL, "folder", "-config", config};
        arguments.insert(arguments.end(), command.begin(), command.end());
        std::vector<char *> argv;
        for (auto &argument : arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);
        ::execv(WS_CONTROL, argv.data()); ::_exit(127);
    }
    int status = 0;
    if (::waitpid(pid, &status, 0) != pid) return {-1, {}, "waitpid failed"};
    return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, ws::test::read_file(out_path), ws::test::read_file(err_path)};
}

TEST(FolderOpsGo, RefusalsMatchRecordedGo) {
    const std::vector<std::pair<std::string, std::vector<std::string>>> cases{
        {"lease-no-pid", {"-op", "lease", "-id", "missing"}},
        {"lease-acquire", {"-op", "lease", "-id", "leased", "-pid", std::to_string(::getpid()), "-label", "go-holder"}},
        {"lease-missing-holder", {"-op", "lease", "-id", "leased", "-pid", "999999999"}},
        {"unlease-missing", {"-op", "unlease", "-id", "missing"}},
        {"unlease-live", {"-op", "unlease", "-id", "leased", "-pid", std::to_string(::getpid())}},
        {"create-bad-id", {"-op", "create", "-project", "p", "-id", "Bad_Name"}},
        {"create-exists", {"-op", "create", "-project", "p", "-id", "leased"}},
        {"release-missing", {"-op", "release", "-id", "missing"}},
        {"release-wrong-owner", {"-op", "release", "-id", "foreign"}},
        {"release-live-lease", {"-op", "release", "-id", "leased"}},
        {"recover-empty", {"-op", "recover"}},
        {"recover-peer-refused", {"-op", "recover", "-id", "peer"}},
        {"undelete-missing-id", {"-op", "undelete"}},
        {"undelete-bad-path", {"-op", "undelete", "-id", "missing", "/absolute"}},
        {"undelete-missing", {"-op", "undelete", "-id", "missing"}},
        {"undelete-wrong-owner", {"-op", "undelete", "-id", "foreign"}},
        {"rechain-missing", {"-op", "rechain", "-id", "missing", "-base", std::string(40, 'a')}},
        {"rechain-wrong-owner", {"-op", "rechain", "-id", "foreign", "-base", std::string(40, 'a')}},
    };
    const std::string create_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-create-refusals.golden");
    const std::string release_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-release-refusals.golden");
    const std::string release_live_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-release-live-refusal.golden");
    const std::string unlease_live_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-unlease-live.golden");
    const std::string recover_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-recover-refusals.golden");
    const std::string undelete_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-undelete-refusals.golden");
    const std::string rechain_want = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-rechain-refusals.golden");
    for (const auto &[name, command] : cases) {
        const std::string &want = name == "release-live-lease" ? release_live_want : name == "unlease-live" ? unlease_live_want : name.starts_with("release-") ? release_want : name.starts_with("recover-") ? recover_want : name.starts_with("undelete-") ? undelete_want : name.starts_with("rechain-") ? rechain_want : create_want;
        ws::test::TempDir dir;
        const Result run = folder_refusal(dir, command);
        const std::string actual = "exit=" + std::to_string(run.code) + "\nstdout=" + std::string(run.out.empty() ? "''" : run.out) +
                                   "\nstderr=" + fold(run.err) + "\n";
        if (name == "lease-acquire") {
            EXPECT_EQ(actual.find("exit=0\n"), 0u) << name << " Go golden:\n" << want << "C++ result:\n" << actual;
            EXPECT_NE(run.out.find("leased leased by pid " + std::to_string(::getpid())), std::string::npos)
                << name << " Go golden:\n" << want << "C++ result:\n" << actual;
        } else if (name == "unlease-live") {
            EXPECT_EQ(actual.find("exit=0\nstdout=unleased leased\n"), 0u) << name << " Go golden:\n" << want << "C++ result:\n" << actual;
        } else {
            EXPECT_EQ(actual.find(name == "recover-empty" ? "exit=0\n" : "exit=2\n"), 0u) << name << " Go golden:\n" << want << "C++ result:\n" << actual;
            EXPECT_TRUE(run.out.empty()) << name << " Go golden:\n" << want << "C++ result:\n" << actual;
        }
        const std::string marker = name == "lease-no-pid" ? "folder lease missing needs -pid" :
                                   name == "lease-acquire" ? "folder leased" :
                                   name == "lease-missing-holder" ? "folder lease leased refused: holder pid 999999999 does not exist" :
                                   name == "unlease-live" ? "folder unleased" :
                                   name == "create-bad-id" ? "folder id \\\"Bad_Name\\\" must match ^[a-z0-9][a-z0-9-]{0,47}$" :
                                   name == "create-exists" ? "folder leased exists" :
                                   name == "release-wrong-owner" ? "folder foreign belongs to uid " + std::to_string(::geteuid() + 1) + ", not to the caller (uid " + std::to_string(::geteuid() + 2) + ")" :
                                   name == "release-live-lease" ? "folder release leased refused: it is leased by pid " + std::to_string(::getpid()) :
                                   name == "recover-peer-refused" ? "folder -op create|release|ls|rechain|status|undelete|recover|shadow|tick" :
                                   name == "undelete-missing-id" ? "folder -op undelete needs -id" :
                                   name == "undelete-bad-path" ? "folder undelete: path \\\"/absolute\\\" must be relative and must not start with '-'" :
                                   name == "undelete-wrong-owner" ? "folder foreign belongs to uid " + std::to_string(::geteuid() + 1) + ", not to the caller (uid " + std::to_string(::geteuid() + 2) + ")" :
                                   name == "rechain-wrong-owner" ? "folder foreign belongs to uid " + std::to_string(::geteuid() + 1) + ", not to the caller (uid " + std::to_string(::geteuid() + 2) + ")" :
                                   "folder missing does not exist";
        EXPECT_NE(want.find("[" + name + "]"), std::string::npos) << name;
        if (name != "recover-empty") {
            const std::string observed = name == "unlease-live" ? fold(run.err) + run.out : fold(run.err);
            EXPECT_NE(observed.find(marker), std::string::npos) << name << " Go golden:\n" << want << "C++ result:\n" << actual;
        }
    }
}

} // namespace

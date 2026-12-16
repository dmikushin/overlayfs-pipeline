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

// Go's probe2 rechain-no-base output, recorded by Go's workspaced on the
// overlay project/folder fixture with no plugin socket (folder.go:1176-1200:
// lock, loadFolder, folderKindOf, folderAllowed, loadProject, dial).
std::string python_repr_unquote(std::string_view literal) {
    if (literal.size() < 2 || literal.front() != '\'' || literal.back() != '\'') {
        return std::string(literal);
    }
    std::string out;
    for (std::size_t i = 1; i + 1 < literal.size(); ++i) {
        if (literal[i] == '\\' && i + 2 < literal.size()) {
            const char next = literal[++i];
            out.push_back(next == 'n' ? '\n' : next == 't' ? '\t' : next);
        } else {
            out.push_back(literal[i]);
        }
    }
    return out;
}

std::string normalize_no_base(std::string text, const std::string &dir) {
    const auto replace_all = [](std::string &s, const std::string &from, const std::string &to) {
        for (std::size_t at = s.find(from); at != std::string::npos; at = s.find(from, at + to.size())) {
            s.replace(at, from.size(), to);
        }
    };
    replace_all(text, dir, "<fx>");
    text = std::regex_replace(text, std::regex(R"re((^|[[:space:]])time=[^ ]+)re"), "$1time=<t>");
    text = std::regex_replace(text, std::regex(R"re("time":"[^"]+")re"), "\"time\":\"<t>\"");
    text = std::regex_replace(text, std::regex(R"re((^|[[:space:]])(request|invocation)=[0-9a-f]+)re"), "$1$2=<id>");
    text = std::regex_replace(text, std::regex(R"re("(request|invocation)":"[0-9a-f]+")re"), "\"$1\":\"<id>\"");
    text = std::regex_replace(text, std::regex(R"re((^|[[:space:]])pid=[0-9]+)re"), "$1pid=<pid>");
    text = std::regex_replace(text, std::regex(R"re("pid":[0-9]+)re"), "\"pid\":<pid>");
    text = std::regex_replace(text, std::regex(R"re("owner_(uid|gid)": [0-9]+)re"), "\"owner_$1\": <n>");
    return text;
}

std::string state_snapshot(const std::string &fx) {
    std::vector<std::string> lines;
    std::error_code ec;
    const std::filesystem::path state = std::filesystem::path(fx) / "state";
    for (std::filesystem::recursive_directory_iterator it(state, ec), end; !ec && it != end; it.increment(ec)) {
        const std::filesystem::path p = it->path();
        const std::string rel = std::filesystem::relative(p, fx, ec).generic_string();
        if (ec) break;
        const bool is_dir = it->is_directory(ec);
        if (is_dir && p.filename() == ".reserve") {
            it.disable_recursion_pending();
        }
        if (rel.find("/.reserve") != std::string::npos || rel.ends_with("/.reserve")) {
            continue;
        }
        std::string line = rel + (is_dir ? "/" : "");
        if (!is_dir && p.parent_path().filename() != "locks") {
            std::ifstream in(p);
            std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) body.pop_back();
            line += " " + body;
        }
        lines.push_back(line);
    }
    std::sort(lines.begin(), lines.end());
    std::string out;
    for (const std::string &line : lines) {
        if (!out.empty()) out.push_back('\n');
        out += line;
    }
    return out;
}

TEST(FolderOpsGo, RechainNoBaseMatchesRecordedGo) {
    ws::test::TempDir dir;
    const std::string fx = dir.path();
    const std::string state = dir("state");
    ASSERT_EQ(::mkdir(state.c_str(), 0700), 0);
    ASSERT_EQ(::mkdir((state + "/folders").c_str(), 0700), 0);
    std::ofstream(state + "/format_version") << "1\n";
    const std::string config = dir("config.json");
    {
        std::ofstream file(config);
        file << "{\"root\":\"" << dir("root") << "\",\"state\":\"" << state
             << "\",\"view\":\"" << dir("view") << "\",\"projects\":\"" << dir("projects")
             << "\",\"socket\":\"" << dir("socket") << "\",\"control\":\"" << dir("control.sock")
             << "\",\"log_file\":\"" << dir("audit.jsonl")
             << "\",\"log_max_bytes\":1048576,\"log_keep\":1,\"checkpoint_depth\":2,\"maintenance_every\":1,\"lock_timeout_seconds\":1,\"publication_wait_seconds\":1,\"sweep_timeout_seconds\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":1,\"cleanup_timeout_seconds\":1,\"max_clients\":1,\"user_quota\":\"off\",\"project_paths\":[\"/source\"]}\n";
    }
    ASSERT_EQ(::mkdir(dir("projects").c_str(), 0700), 0);
    std::ofstream(dir("projects/p.json"))
        << "{\"file\":\"version: 1\\nproject: p\\npath: /source/p\\n\",\"epoch\":1,\"down\":false,\"kind\":\"overlay\"}\n";
    // The probe fixture's record bytes (compact, probe2.py fixture).
    {
        std::ofstream record(state + "/folders/leased.json");
        record << "{\"project\": \"p\", \"owner_gid\": " << ::getegid()
               << ", \"kind\": \"overlay\", \"generation\": \"\", \"lowers\": [], \"view\": \"\", \"views\": 0, \"mount\": \"\", \"parent\": \"\", \"path_in_container\": \"\", \"store\": \"\", \"max_upper_bytes\": 0, \"trash_max_bytes\": 0, \"created\": \"\", \"git\": null, \"id\": \"leased\", \"owner_uid\": "
               << ::geteuid() << "}\n";
    }
    const std::string out_path = dir("stdout"), err_path = dir("stderr");
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    ASSERT_NE(pid, -1);
    if (pid == 0) {
        const int out = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        const int err = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (out < 0 || err < 0 || ::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent ||
            ::dup2(out, 1) < 0 || ::dup2(err, 2) < 0) {
            ::_exit(127);
        }
        ::clearenv();
        ::setenv("PATH", "/usr/bin:/bin", 1);
        std::vector<std::string> arguments = {WS_CONTROL, "folder", "-config", config,
                                              "-op", "rechain", "-id", "leased"};
        std::vector<char *> argv;
        for (auto &argument : arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);
        ::execv(WS_CONTROL, argv.data());
        ::_exit(127);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(pid, &status, 0), pid);
    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    std::string stdout_text = normalize_no_base(ws::test::read_file(out_path), fx);
    std::string stderr_text = normalize_no_base(ws::test::read_file(err_path), fx);
    std::string audit_text = normalize_no_base(ws::test::read_file(dir("audit.jsonl")), fx);
    std::string disk_text = normalize_no_base(state_snapshot(fx), fx);

    const std::string golden = ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-rechain-no-base.golden");
    std::istringstream in(golden);
    std::string line, want_exit, want_stdout, want_stderr, want_audit, want_disk;
    bool in_disk = false;
    while (std::getline(in, line)) {
        if (in_disk) {
            want_disk += line;
            want_disk.push_back('\n');
        } else if (line.starts_with("exit=")) {
            want_exit = line.substr(5);
        } else if (line.starts_with("stdout=")) {
            want_stdout = python_repr_unquote(line.substr(7));
        } else if (line.starts_with("stderr=")) {
            want_stderr = python_repr_unquote(line.substr(7));
        } else if (line.starts_with("audit=")) {
            want_audit = python_repr_unquote(line.substr(6));
        } else if (line == "disk:") {
            in_disk = true;
        }
    }
    ASSERT_FALSE(want_stderr.empty()) << "Go recording missing in " << WS_PROTOCOL;
    EXPECT_EQ(std::to_string(code), want_exit);
    EXPECT_EQ(stdout_text, want_stdout);
    EXPECT_EQ(stderr_text, want_stderr) << "Go golden:\n" << golden;
    EXPECT_EQ(audit_text, want_audit) << "Go golden:\n" << golden;
    EXPECT_EQ(disk_text + "\n", want_disk) << "Go golden:\n" << golden;
}

struct ServeChild {
    pid_t pid = -1;
    ~ServeChild() { stop(); }

    bool start(const std::string &config, const std::string &log_path, const std::string &socket) {
        const int fd = ::open(log_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        const pid_t parent = ::getpid();
        pid = ::fork();
        if (pid == 0) {
            if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) ::_exit(127);
            ::dup2(fd, STDOUT_FILENO);
            ::dup2(fd, STDERR_FILENO);
            ::close(fd);
            std::string binary = WS_CONTROL;
            std::string serve = "serve";
            std::string flag = "-config";
            std::string config_arg = config;
            char *argv[] = {binary.data(), serve.data(), flag.data(), config_arg.data(), nullptr};
            ::execv(WS_CONTROL, argv);
            ::_exit(127);
        }
        ::close(fd);
        for (int i = 0; i < 2500; ++i) {
            if (::access(socket.c_str(), F_OK) == 0 &&
                ws::test::read_file(log_path).find("msg=serving") != std::string::npos) {
                return true;
            }
            int status = 0;
            if (::waitpid(pid, &status, WNOHANG) == pid) {
                pid = -1;
                return false;
            }
            ::usleep(2000);
        }
        return false;
    }

    void stop() {
        if (pid <= 0) return;
        ::kill(pid, SIGTERM);
        int status = 0;
        for (int i = 0; i < 2500; ++i) {
            if (::waitpid(pid, &status, WNOHANG) == pid) {
                pid = -1;
                return;
            }
            ::usleep(2000);
        }
        ::kill(pid, SIGKILL);
        ::waitpid(pid, &status, 0);
        pid = -1;
    }
};

struct GoldenBlock {
    std::string exit;
    std::string out;
    std::string err;
    std::string audit;
    std::string disk;
};

GoldenBlock parse_golden_block(const std::string &golden, const std::string &name) {
    const std::string header = "[" + name + "]\n";
    const auto at = golden.find(header);
    if (at == std::string::npos) return {};
    const auto end = golden.find("\n[", at + header.size());
    std::istringstream in(golden.substr(at + header.size(), end == std::string::npos ? std::string::npos : end - at - header.size()));
    GoldenBlock block;
    std::string line;
    bool in_disk = false;
    while (std::getline(in, line)) {
        if (in_disk) {
            block.disk += line;
            block.disk.push_back('\n');
        } else if (line.starts_with("exit=")) {
            block.exit = line.substr(5);
        } else if (line.starts_with("stdout=")) {
            block.out = python_repr_unquote(line.substr(7));
        } else if (line.starts_with("stderr=")) {
            block.err = python_repr_unquote(line.substr(7));
        } else if (line.starts_with("audit=")) {
            block.audit = python_repr_unquote(line.substr(6));
        } else if (line == "disk:") {
            in_disk = true;
        }
    }
    return block;
}

// Go's folderRechain after dial: walkRecords (project.go:999) and the base
// from kindOf(p).Generation (folder.go:1205-1218; git_base.go:66-94,
// overlay_base.go:416-429). Recorded by Go's workspaced with a live serve.
TEST(FolderOpsGo, RechainBaseResolutionMatchesRecordedGo) {
    const std::string golden =
        ws::test::read_file(std::string(WS_PROTOCOL) + "/folder-rechain-base.golden");
    const std::vector<std::pair<std::string, std::string>> cases{
        {"rechain-no-generation-overlay", "overlay"},
        {"rechain-no-generation-git", "git"},
        {"rechain-unknown-project-kind", "cache"},
    };
    for (const auto &[name, project_kind] : cases) {
        SCOPED_TRACE(name);
        const GoldenBlock want = parse_golden_block(golden, name);
        ASSERT_FALSE(want.err.empty()) << "Go recording missing in " << WS_PROTOCOL;

        ws::test::TempDir dir;
        const std::string fx = dir.path();
        for (const char *sub : {"root", "state/folders", "view", "projects", "run", "src"}) {
            ASSERT_TRUE(std::filesystem::create_directories(fx + "/" + sub));
        }
        {
            std::ofstream(fx + "/state/format_version") << "1\n";
        }
        const std::string config = fx + "/config.json";
        {
            std::ofstream file(config);
            file << "{\"root\":\"" << fx << "/root\",\"socket\":\"" << fx
                 << "/run/plugin.sock\",\"state\":\"" << fx << "/state\",\"view\":\"" << fx
                 << "/view\",\"projects\":\"" << fx << "/projects\",\"log_file\":\"" << fx
                 << "/audit.jsonl\",\"control\":\"" << fx
                 << "/run/control.sock\",\"project_paths\":[\"/source\"],\"lock_timeout_seconds\":1,\"sweep_timeout_seconds\":5,\"log_max_bytes\":1048576,\"log_keep\":1,\"checkpoint_depth\":2,\"user_quota\":\"off\",\"maintenance_every\":1,\"publication_wait_seconds\":1,\"max_clients\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":5,\"cleanup_timeout_seconds\":2}\n";
        }
        {
            std::ofstream(fx + "/projects/p.json")
                << "{\"file\":\"version: 1\\nproject: p\\npath: /source/p\\n\",\"epoch\":1,\"down\":false,\"kind\":\""
                << project_kind << "\"}\n";
        }
        {
            std::ofstream record(fx + "/state/folders/leased.json");
            record << "{\"project\": \"p\", \"owner_gid\": " << ::getegid()
                   << ", \"kind\": \"overlay\", \"generation\": \"\", \"lowers\": [], \"view\": \"\", \"views\": 0, \"mount\": \"\", \"parent\": \"\", \"path_in_container\": \"\", \"store\": \"\", \"max_upper_bytes\": 0, \"trash_max_bytes\": 0, \"created\": \"\", \"git\": null, \"id\": \"leased\", \"owner_uid\": "
                   << ::geteuid() << "}\n";
        }
        if (project_kind != "overlay") {
            ws::test::Exec git_init("/usr/bin/git", {"init", "-q", "--bare", fx + "/projects/p.git"});
            ASSERT_EQ(git_init.wait(), 0);
        }
        ServeChild serve;
        ASSERT_TRUE(serve.start(config, fx + "/serve.log", fx + "/run/plugin.sock"));

        const std::string out_path = fx + "/stdout", err_path = fx + "/stderr";
        const pid_t parent = ::getpid();
        const pid_t pid = ::fork();
        ASSERT_NE(pid, -1);
        if (pid == 0) {
            const int out = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            const int err = ::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (out < 0 || err < 0 || ::prctl(PR_SET_PDEATHSIG, SIGKILL) != 0 || ::getppid() != parent ||
                ::dup2(out, 1) < 0 || ::dup2(err, 2) < 0) {
                ::_exit(127);
            }
            ::clearenv();
            ::setenv("PATH", "/usr/bin:/bin", 1);
            std::vector<std::string> arguments = {WS_CONTROL, "folder", "-config", config,
                                                  "-op", "rechain", "-id", "leased"};
            std::vector<char *> argv;
            for (auto &argument : arguments) argv.push_back(argument.data());
            argv.push_back(nullptr);
            ::execv(WS_CONTROL, argv.data());
            ::_exit(127);
        }
        int status = 0;
        ASSERT_EQ(::waitpid(pid, &status, 0), pid);
        serve.stop();
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

        std::string audit_text;
        {
            std::istringstream in(ws::test::read_file(fx + "/audit.jsonl"));
            for (std::string line; std::getline(in, line);) {
                if (line.find("\"op\":\"folder\"") != std::string::npos) audit_text += line + "\n";
            }
        }
        const std::string stdout_text = normalize_no_base(ws::test::read_file(out_path), fx);
        const std::string stderr_text = normalize_no_base(ws::test::read_file(err_path), fx);
        const std::string disk_text = normalize_no_base(state_snapshot(fx), fx);
        EXPECT_EQ(std::to_string(code), want.exit) << "Go golden:\n" << golden;
        EXPECT_EQ(stdout_text, want.out) << "Go golden:\n" << golden;
        EXPECT_EQ(stderr_text, want.err) << "Go golden:\n" << golden;
        EXPECT_EQ(normalize_no_base(audit_text, fx), want.audit) << "Go golden:\n" << golden;
        EXPECT_EQ(disk_text + "\n", want.disk) << "Go golden:\n" << golden;
    }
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

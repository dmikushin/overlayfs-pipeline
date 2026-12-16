// SPDX-License-Identifier: GPL-2.0-or-later
//
// pin's oracle is Go built from this tree. The recorder values below are its
// stdout, stderr and exit status after folding time, invocation and pid.

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "support.hpp"

#ifndef WS_CONTROL
#error "WS_CONTROL required"
#endif

namespace {

struct PinResult { int code; std::string out; std::string err; };

std::string config(const ws::test::TempDir &dir) {
    const std::string path = dir("config.json");
    std::ofstream f(path);
    f << "{\"root\":\"" << dir("root") << "\",\"socket\":\"" << dir("plugin.sock")
      << "\",\"state\":\"" << dir("state") << "\",\"view\":\"" << dir("view")
      << "\",\"log_file\":\"\",\"previous_log_file\":\"\",\"log_max_bytes\":16777216,\"log_keep\":4"
      << ",\"migrations_log_max_bytes\":0,\"service_memory_max_bytes\":0,\"line_max_bytes\":0,\"checkpoint_depth\":2"
      << ",\"min_free_bytes\":0,\"default_reservation_bytes\":0,\"default_worktree_reservation_bytes\":0,\"max_backend_bytes\":0"
      << ",\"user_quota\":\"off\",\"maintenance_every\":1,\"maintenance_min_interval_seconds\":3600,\"maintenance_interval_seconds\":0"
      << ",\"lock_timeout_seconds\":1,\"publication_wait_seconds\":5,\"cleanup_timeout_seconds\":1,\"protect\":null"
      << ",\"projects\":\"" << dir("projects") << "\",\"control\":\"" << dir("control.sock")
      << "\",\"project_paths\":[\"" << dir.path() << "\"],\"shadow_root\":\"\",\"folders\":\"\",\"fuse_overlayfs\":\"\""
      << ",\"max_clients\":8,\"max_clients_per_uid\":0,\"read_only_clients\":0,\"request_timeout_seconds\":5"
      << ",\"reap_interval_seconds\":3600,\"sweep_timeout_seconds\":5,\"readonly_plugin_timeout_seconds\":0,\"restore_timeout_seconds\":0,\"quota_bytes\":0}\n";
    return path;
}

PinResult pin(const std::string &cfg, const std::vector<std::string> &args) {
    ws::test::TempDir dir;
    const std::string out = dir("out"), err = dir("err");
    const pid_t pid = ::fork();
    if (pid == 0) {
        const int ofd = ::open(out.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
        const int efd = ::open(err.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
        ::dup2(ofd, 1); ::dup2(efd, 2); ::close(ofd); ::close(efd);
        ::setenv("BUILD_SNAPSHOTTER_CONFIG", cfg.c_str(), 1);
        ::setenv("BUILD_SNAPSHOTTER_REQUEST", "0123456789ab", 1);
        std::vector<char *> av{const_cast<char *>(WS_CONTROL), const_cast<char *>("--request")};
        for (const std::string &s : args) av.push_back(const_cast<char *>(s.c_str()));
        av.push_back(nullptr); ::execv(WS_CONTROL, av.data()); ::_exit(127);
    }
    int status = 0; ::waitpid(pid, &status, 0);
    return {WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), ws::test::read_file(out), ws::test::read_file(err)};
}

std::string fold(std::string s) {
    for (const char *key : {"time=", "invocation=", "pid="}) {
        for (size_t p = s.find(key); p != std::string::npos; p = s.find(key, p + 1)) {
            const size_t e = s.find(' ', p); s.replace(p, (e == std::string::npos ? s.size() : e) - p, std::string(key) + "<value>");
        }
    }
    return s;
}

std::string base64_decode(const std::string &encoded) {
    static const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string decoded;
    int bits = 0, value = 0;
    for (unsigned char c : encoded) {
        if (c == '=') break;
        const size_t digit = alphabet.find(c);
        if (digit == std::string::npos) return {};
        value = (value << 6) | static_cast<int>(digit);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            decoded.push_back(static_cast<char>((value >> bits) & 0xff));
        }
    }
    return decoded;
}

bool wait_ready_or_child_exit(const std::string &ready, pid_t pid, const std::string &stderr_path) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{60};
    for (;;) {
        if (::access(ready.c_str(), F_OK) == 0) {
            return true;
        }
        int status = 0;
        const pid_t observed = ::waitpid(pid, &status, WNOHANG);
        if (observed == -1) {
            ADD_FAILURE() << "waitpid " << pid << ": " << std::strerror(errno);
            return false;
        }
        if (observed == pid) {
            ADD_FAILURE() << "wscore_control exited before ready, code "
                          << (WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status))
                          << " stderr:\n" << ws::test::read_file(stderr_path);
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ADD_FAILURE() << "wscore_control did not create " << ready << " within 60 seconds; stderr:\n"
                          << ws::test::read_file(stderr_path);
            return false;
        }
        ::usleep(1000);
    }
}

std::map<std::string, std::string> golden() {
    std::ifstream in(std::string(WS_GOLDENS) + "/pin-go-recorded.txt");
    EXPECT_TRUE(in) << WS_GOLDENS;
    std::map<std::string, std::string> values;
    for (std::string line; std::getline(in, line);) {
        if (line.empty() || line[0] == '#') continue;
        const size_t equal = line.find('=');
        EXPECT_NE(equal, std::string::npos) << line;
        if (equal != std::string::npos) values.emplace(line.substr(0, equal), line.substr(equal + 1));
    }
    return values;
}

void expect_go(const std::map<std::string, std::string> &values, const std::string &name, const PinResult &got) {
    const auto code = values.find(name + ".code");
    const auto out = values.find(name + ".stdout.base64");
    const auto err = values.find(name + ".stderr.base64");
    ASSERT_NE(code, values.end()) << name;
    ASSERT_NE(out, values.end()) << name;
    ASSERT_NE(err, values.end()) << name;
    EXPECT_EQ(got.code, std::stoi(code->second)) << name << " stderr:\n" << fold(got.err);
    EXPECT_EQ(fold(got.out), base64_decode(out->second)) << name;
    EXPECT_EQ(fold(got.err), base64_decode(err->second)) << name;
}

TEST(Pin, MatchesGoRecordedValues) {
    ws::test::TempDir dir;
    const std::string cfg = config(dir);
    const auto values = golden();
    expect_go(values, "bad_flag", pin(cfg, {"pin", "-x", "--", "/bin/true"}));
    expect_go(values, "invalid", pin(cfg, {"pin", "bad/name", "--", "/bin/true"}));
    expect_go(values, "missing", pin(cfg, {"pin", "alpha", "/bin/true"}));
    expect_go(values, "failure", pin(cfg, {"pin", "alpha", "--", "/bin/sh", "-c", "printf ok; exit 7"}));
    expect_go(values, "killed", pin(cfg, {"pin", "alpha", "--", "/bin/sh", "-c", "kill -KILL $$"}));
    expect_go(values, "exec_missing", pin(cfg, {"pin", "alpha", "--", "/no/such/binary"}));
    expect_go(values, "doubledash", pin(cfg, {"pin", "--", "--", "/bin/true"}));
    expect_go(values, "clipped", pin(cfg, {"pin", std::string(202, 'x'), "--", "/bin/true"}));
}

TEST(Pin, HoldsLeaseUntilCommandExitsThenReleases) {
    ws::test::TempDir dir;
    const std::string cfg = config(dir), ready = dir("ready"), go = dir("go"), err = dir("err");
    ASSERT_EQ(::mkfifo(go.c_str(), 0600), 0);
    const std::string script = "touch " + ready + "; read x < " + go;
    const pid_t pid = ::fork();
    if (pid == 0) { const int efd = ::open(err.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600); ::dup2(efd, 2); ::close(efd); ::setenv("BUILD_SNAPSHOTTER_CONFIG", cfg.c_str(), 1); std::vector<char *> av{const_cast<char *>(WS_CONTROL), const_cast<char *>("--request"), const_cast<char *>("pin"), const_cast<char *>("alpha"), const_cast<char *>("--"), const_cast<char *>("/bin/sh"), const_cast<char *>("-c"), const_cast<char *>(script.c_str()), nullptr}; ::execv(WS_CONTROL, av.data()); ::_exit(127); }
    ASSERT_TRUE(wait_ready_or_child_exit(ready, pid, err));
    const std::string lease = dir("state/leases/alpha.lease");
    const int fd = ::open(lease.c_str(), O_RDWR); ASSERT_GE(fd, 0);
    EXPECT_EQ(::flock(fd, LOCK_EX | LOCK_NB), -1); EXPECT_EQ(errno, EWOULDBLOCK); ::close(fd);
    std::ofstream(go) << "x"; int status = 0; ::waitpid(pid, &status, 0);
    const int after = ::open(lease.c_str(), O_RDWR); ASSERT_GE(after, 0); EXPECT_EQ(::flock(after, LOCK_EX | LOCK_NB), 0); ::close(after);
}

TEST(Pin, KillsTermIgnoringChildAfterCleanupTimeout) {
    ws::test::TempDir dir;
    const std::string cfg = config(dir), ready = dir("ready"), child_file = dir("child"), out = dir("out"), err = dir("err");
    const pid_t pid = ::fork();
    if (pid == 0) { const int ofd = ::open(out.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600); const int efd = ::open(err.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600); ::dup2(ofd, 1); ::dup2(efd, 2); ::close(ofd); ::close(efd); ::setenv("BUILD_SNAPSHOTTER_CONFIG", cfg.c_str(), 1); ::setenv("BUILD_SNAPSHOTTER_REQUEST", "0123456789ab", 1); const std::string script = "trap '' TERM; echo $$ > " + child_file + "; touch " + ready + "; while :; do :; done"; std::vector<char *> av{const_cast<char *>(WS_CONTROL), const_cast<char *>("--request"), const_cast<char *>("pin"), const_cast<char *>("alpha"), const_cast<char *>("--"), const_cast<char *>("/bin/sh"), const_cast<char *>("-c"), const_cast<char *>(script.c_str()), nullptr}; ::execv(WS_CONTROL, av.data()); ::_exit(127); }
    ASSERT_TRUE(wait_ready_or_child_exit(ready, pid, err));
    const pid_t child = static_cast<pid_t>(std::stoi(ws::test::read_file(child_file)));
    const auto cancelled = std::chrono::steady_clock::now();
    ASSERT_EQ(::kill(pid, SIGTERM), 0);
    ::usleep(900'000);
    EXPECT_EQ(::kill(child, 0), 0) << "cmd_pin killed its child before Go's one-second WaitDelay";
    int status = 0; ::waitpid(pid, &status, 0);
    const auto elapsed = std::chrono::steady_clock::now() - cancelled;
    EXPECT_GE(elapsed, std::chrono::milliseconds{1000});
    EXPECT_LT(elapsed, std::chrono::milliseconds{1500});
    EXPECT_EQ(WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), 1);
    EXPECT_NE(fold(ws::test::read_file(dir("err"))).find("level=INFO msg=cancelled component=workspaced op=pin request=0123456789ab invocation=<value> pid=<value> after=\"signal: killed\" exit=1"), std::string::npos);
}

TEST(Pin, CancellationRecordsChildExitStatus) {
    ws::test::TempDir dir;
    const std::string cfg = config(dir), ready = dir("ready"), out = dir("out"), err = dir("err");
    const pid_t pid = ::fork();
    if (pid == 0) { const std::string script = "trap 'exit 3' TERM; touch " + ready + "; while :; do :; done"; const int ofd = ::open(out.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600); const int efd = ::open(err.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600); ::dup2(ofd, 1); ::dup2(efd, 2); ::close(ofd); ::close(efd); ::setenv("BUILD_SNAPSHOTTER_CONFIG", cfg.c_str(), 1); ::setenv("BUILD_SNAPSHOTTER_REQUEST", "0123456789ab", 1); std::vector<char *> av{const_cast<char *>(WS_CONTROL), const_cast<char *>("--request"), const_cast<char *>("pin"), const_cast<char *>("alpha"), const_cast<char *>("--"), const_cast<char *>("/bin/sh"), const_cast<char *>("-c"), const_cast<char *>(script.c_str()), nullptr}; ::execv(WS_CONTROL, av.data()); ::_exit(127); }
    ASSERT_TRUE(wait_ready_or_child_exit(ready, pid, err));
    ASSERT_EQ(::kill(pid, SIGTERM), 0);
    int status = 0; ::waitpid(pid, &status, 0);
    EXPECT_EQ(WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), 3);
    EXPECT_NE(fold(ws::test::read_file(err)).find("level=INFO msg=cancelled component=workspaced op=pin request=0123456789ab invocation=<value> pid=<value> after=\"exit status 3\" exit=3"), std::string::npos);
}

TEST(Pin, ForwardsSigtermToChild) {
    ws::test::TempDir dir;
    const std::string cfg = config(dir), ready = dir("ready"), got = dir("got"), err = dir("err");
    const pid_t pid = ::fork();
    if (pid == 0) { const int efd = ::open(err.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600); ::dup2(efd, 2); ::close(efd); ::setenv("BUILD_SNAPSHOTTER_CONFIG", cfg.c_str(), 1); const std::string script = "trap 'touch " + got + "; exit 0' TERM; touch " + ready + "; while :; do :; done"; std::vector<char *> av{const_cast<char *>(WS_CONTROL), const_cast<char *>("--request"), const_cast<char *>("pin"), const_cast<char *>("alpha"), const_cast<char *>("--"), const_cast<char *>("/bin/sh"), const_cast<char *>("-c"), const_cast<char *>(script.c_str()), nullptr}; ::execv(WS_CONTROL, av.data()); ::_exit(127); }
    ASSERT_TRUE(wait_ready_or_child_exit(ready, pid, err));
    // cmd_pin installs its parent signal handlers after spawning; wait until
    // that setup cannot race the test's signal delivery.
    ::usleep(20'000);
    ASSERT_EQ(::kill(pid, SIGTERM), 0); int status = 0; ::waitpid(pid, &status, 0);
    EXPECT_EQ(WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status), 1);
    EXPECT_EQ(::access(got.c_str(), F_OK), 0);
}

} // namespace

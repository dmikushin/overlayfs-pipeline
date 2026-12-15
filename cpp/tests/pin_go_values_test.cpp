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

#include <fstream>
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
      << "\",\"projects\":\"" << dir("projects") << "\",\"log_file\":\"\",\"user_quota\":\"off\""
      << ",\"min_free_bytes\":0,\"max_backend_bytes\":0,\"project_paths\":[\"" << dir.path()
      << "\"],\"log_max_bytes\":16777216,\"log_keep\":4,\"checkpoint_depth\":2,\"maintenance_every\":1"
      << ",\"maintenance_min_interval_seconds\":3600,\"lock_timeout_seconds\":0,\"publication_wait_seconds\":5"
      << ",\"max_clients\":8,\"sweep_timeout_seconds\":5,\"reap_interval_seconds\":3600"
      << ",\"request_timeout_seconds\":5,\"cleanup_timeout_seconds\":1}\n";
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

TEST(Pin, GoRecordedRefusalsAndChildStatus) {
    ws::test::TempDir dir;
    const std::string cfg = config(dir);
    const PinResult invalid = pin(cfg, {"pin", "bad/name", "--", "/bin/true"});
    EXPECT_EQ(invalid.code, 2);
    EXPECT_EQ(invalid.out, "");
    EXPECT_NE(fold(invalid.err).find("msg=\"snapshot name \\\"bad/name\\\" must match"), std::string::npos);
    const PinResult missing = pin(cfg, {"pin", "alpha", "/bin/true"});
    EXPECT_EQ(missing.code, 2);
    EXPECT_NE(fold(missing.err).find("msg=\"pin requires NAME -- command [args...]\""), std::string::npos);
    const PinResult failed = pin(cfg, {"pin", "alpha", "--", "/bin/sh", "-c", "printf ok; exit 7"});
    EXPECT_EQ(failed.code, 7);
    EXPECT_EQ(failed.out, "ok");
    EXPECT_NE(fold(failed.err).find("level=INFO msg=pinned"), std::string::npos);
    EXPECT_NE(fold(failed.err).find("msg=\"exit status 7\""), std::string::npos);
}

TEST(Pin, HoldsLeaseUntilCommandExitsThenReleases) {
    ws::test::TempDir dir;
    const std::string cfg = config(dir), ready = dir("ready"), go = dir("go");
    ASSERT_EQ(::mkfifo(go.c_str(), 0600), 0);
    const std::string script = "touch " + ready + "; read x < " + go;
    const pid_t pid = ::fork();
    if (pid == 0) { ::setenv("BUILD_SNAPSHOTTER_CONFIG", cfg.c_str(), 1); std::vector<char *> av{const_cast<char *>(WS_CONTROL), const_cast<char *>("--request"), const_cast<char *>("pin"), const_cast<char *>("alpha"), const_cast<char *>("--"), const_cast<char *>("/bin/sh"), const_cast<char *>("-c"), const_cast<char *>(script.c_str()), nullptr}; ::execv(WS_CONTROL, av.data()); ::_exit(127); }
    while (::access(ready.c_str(), F_OK) != 0) { ::usleep(1000); }
    const std::string lease = dir("state/leases/alpha.lease");
    const int fd = ::open(lease.c_str(), O_RDWR); ASSERT_GE(fd, 0);
    EXPECT_EQ(::flock(fd, LOCK_EX | LOCK_NB), -1); EXPECT_EQ(errno, EWOULDBLOCK); ::close(fd);
    std::ofstream(go) << "x"; int status = 0; ::waitpid(pid, &status, 0);
    const int after = ::open(lease.c_str(), O_RDWR); ASSERT_GE(after, 0); EXPECT_EQ(::flock(after, LOCK_EX | LOCK_NB), 0); ::close(after);
}

TEST(Pin, ForwardsSigtermToChild) {
    ws::test::TempDir dir;
    const std::string cfg = config(dir), ready = dir("ready"), got = dir("got");
    const pid_t pid = ::fork();
    if (pid == 0) { ::setenv("BUILD_SNAPSHOTTER_CONFIG", cfg.c_str(), 1); const std::string script = "trap 'touch " + got + "; exit 0' TERM; touch " + ready + "; while :; do sleep 1; done"; std::vector<char *> av{const_cast<char *>(WS_CONTROL), const_cast<char *>("--request"), const_cast<char *>("pin"), const_cast<char *>("alpha"), const_cast<char *>("--"), const_cast<char *>("/bin/sh"), const_cast<char *>("-c"), const_cast<char *>(script.c_str()), nullptr}; ::execv(WS_CONTROL, av.data()); ::_exit(127); }
    while (::access(ready.c_str(), F_OK) != 0) { ::usleep(1000); }
    ASSERT_EQ(::kill(pid, SIGTERM), 0); int status = 0; ::waitpid(pid, &status, 0);
    EXPECT_EQ(::access(got.c_str(), F_OK), 0);
}

} // namespace

// SPDX-License-Identifier: GPL-2.0-or-later

#include "server.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#ifndef WS_CONTROL
#error "WS_CONTROL"
#endif
#ifndef WS_GO_WORKSPACED
#define WS_GO_WORKSPACED "/home/marcusmae/scratch/overlayfs-pipeline/swarm/run3/workspaced"
#endif

namespace {
struct Result { int code; std::string out, err; };
Result invoke(const char *bin, const std::vector<std::string>& words, const std::string& dir, bool cpp) {
    const std::string out = dir + "/out", err = dir + "/err";
    int ofd = ::open(out.c_str(), O_CREAT|O_TRUNC|O_WRONLY|O_CLOEXEC, 0600);
    int efd = ::open(err.c_str(), O_CREAT|O_TRUNC|O_WRONLY|O_CLOEXEC, 0600);
    const pid_t p = ::fork();
    if (p == 0) {
        ::dup2(ofd, STDOUT_FILENO); ::dup2(efd, STDERR_FILENO);
        std::vector<char*> a{const_cast<char*>(bin)};
        if (cpp) a.push_back(const_cast<char*>("--request"));
        for (const auto& w: words) a.push_back(const_cast<char*>(w.c_str()));
        a.push_back(nullptr); ::execv(bin, a.data()); ::_exit(127);
    }
    ::close(ofd); ::close(efd); int status{}; ::waitpid(p,&status,0);
    return {WIFEXITED(status)?WEXITSTATUS(status):128+WTERMSIG(status), ws::test::read_file(out), ws::test::read_file(err)};
}
std::string config(const ws::test::TempDir& d) {
    std::filesystem::create_directories(d("s"));
    const std::string c=d("c.json"); std::ofstream f(c);
    f << "{\"root\":\""<<d("root")<<"\",\"socket\":\""<<d("s/p.sock")<<"\",\"state\":\""<<d("state")<<"\",\"view\":\""<<d("view")<<"\",\"projects\":\""<<d("projects")<<"\",\"log_file\":\""<<d("audit")<<"\",\"control\":\""<<d("s/c.sock")<<"\",\"project_paths\":[\""<<d("src")<<"\"],\"lock_timeout_seconds\":1,\"sweep_timeout_seconds\":1,\"checkpoint_depth\":2,\"user_quota\":\"off\",\"maintenance_every\":1,\"publication_wait_seconds\":1,\"max_clients\":1,\"reap_interval_seconds\":1,\"request_timeout_seconds\":1,\"cleanup_timeout_seconds\":1,\"log_max_bytes\":4096,\"log_keep\":1}";
    return c;
}
void equal_refusal(std::vector<std::string> tail, bool plugin_present = true) {
    ws::test::TempDir d; ASSERT_FALSE(d.path().empty()); const std::string c=config(d);
    std::filesystem::create_directories(d("go")); std::filesystem::create_directories(d("cpp"));
    ws::PluginServer plugin;
    if (plugin_present) {
        ASSERT_TRUE(plugin.start(d("s/p.sock")));
    }
    std::vector<std::string> args{"run", "-config", c}; args.insert(args.end(), tail.begin(), tail.end());
    auto go=invoke(WS_GO_WORKSPACED,args,d("go"),false); auto cpp=invoke(WS_CONTROL,args,d("cpp"),true);
    const auto normalize = [](std::string text) {
        for (const char *key : {"time=", "request=", "invocation=", "pid="}) {
            for (std::size_t p = text.find(key); p != std::string::npos; p = text.find(key, p + 1)) {
                const std::size_t end = text.find(' ', p);
                text.replace(p, (end == std::string::npos ? text.size() : end) - p, std::string(key) + "<value>");
            }
        }
        return text;
    };
    EXPECT_EQ(cpp.code,go.code); EXPECT_EQ(cpp.out,go.out); EXPECT_EQ(normalize(cpp.err),normalize(go.err));
}
TEST(RunGoParity, RefusesNoCommand) { equal_refusal({"-commit", "name"}); }
TEST(RunGoParity, RefusesBadCommitName) { equal_refusal({"-commit", "build-0123456789abcdef0123456789abcdef", "--", "true"}); }
TEST(RunGoParity, RefusesMissingPlugin) { equal_refusal({"-commit", "name", "--", "true"}, false); }
TEST(RunGoParity, RefusesReservedProtectName) { equal_refusal({"-commit", "name", "-protect", "arch-0123456789abcdef0123456789abcdef", "--", "true"}); }
TEST(RunGoParity, RefusesPausedBuild) {
    ws::test::TempDir d; ASSERT_FALSE(d.path().empty()); const std::string c=config(d);
    std::filesystem::create_directories(d("go")); std::filesystem::create_directories(d("cpp"));
    std::filesystem::create_directories(d("state")); std::ofstream(d("state/paused")) << "maintenance";
    ws::PluginServer plugin; ASSERT_TRUE(plugin.start(d("s/p.sock")));
    const std::vector<std::string> a{"run", "-config", c, "-commit", "name", "--", "true"};
    auto go=invoke(WS_GO_WORKSPACED,a,d("go"),false); auto cpp=invoke(WS_CONTROL,a,d("cpp"),true);
    EXPECT_EQ(cpp.code,go.code); EXPECT_EQ(cpp.out,go.out);
    EXPECT_NE(cpp.err.find("admission paused by operator"), std::string::npos);
    EXPECT_NE(go.err.find("admission paused by operator"), std::string::npos);
}
// Success, command-failure and kill/recovery require a host that permits the
// real mount-worker namespace-and-mount sequence. The coordinator runs them
// on that host; this sandbox's worker probe returns EPERM at MS_PRIVATE.
} // namespace

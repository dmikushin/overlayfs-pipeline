// SPDX-License-Identifier: GPL-2.0-or-later
//
// The kill hook's own contract (CPPD-CRASH section 1.1, port of journal.go
// killPoint): one point per environment, the environment read once, the
// once-claim's O_CREAT|O_EXCL under concurrency (gate G1.4: exactly one
// POINT.killed however many processes reach the point), the two-step death.
// The env scrub of a release (gate G0.4) lives in child_env_test.cpp.
//
// The cases that need the real hook run in the testhooks build only.

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core/killpoint.hpp"
#include "support.hpp"

namespace {

using namespace std::chrono_literals;

#if defined(WS_TESTHOOKS)

// Every dying process is an exec of this test binary in its helper modes
// (tests/main.cpp), so each one starts with exactly the environment it is given;
// a forked child's environment depends on how setenv() resolves in the test
// process, which is not what these tests are about (tests/support.hpp).

TEST(Hooks, TesthooksBuildSaysSo) { EXPECT_TRUE(ws::testhooks_built()); }

TEST(Hooks, ConfiguredPointIsReadFromTheEnvironment) {
    // One point per process: the process configured for POINT dies at it, one
    // configured for another point passes it.
    ws::test::Exec hit(WS_SELF, {"--die", "only-this-point"},
                       {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "only-this-point"}});
    ws::test::Exec miss(WS_SELF, {"--die", "only-this-point"},
                        {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "another-point"}});
    ws::test::Exec unset(WS_SELF, {"--die", "only-this-point"});
    EXPECT_EQ(hit.wait(), -SIGKILL);
    EXPECT_EQ(miss.wait(), 3) << "--die returns 3 when the point is not this process's";
    EXPECT_EQ(unset.wait(), 3);
}

TEST(Hooks, OnceClaimLetsExactlyOneOfManyProcessesDie) {
    // Ordered case of the r4_once contract (journal.go:32-38): under
    // BUILD_SNAPSHOTTER_TEST_KILL_ONCE the first process creates
    // DIR/POINT.killed with O_CREAT|O_EXCL and dies; a later process finds the
    // marker and lives on.
    ws::test::TempDir dir;
    const std::string once = dir("once");
    ASSERT_EQ(::mkdir(once.c_str(), 0700), 0);
    setenv("BUILD_SNAPSHOTTER_TEST_KILL_ONCE", once.c_str(), 1);
    setenv("BUILD_SNAPSHOTTER_TEST_KILL_AT", "race/0", 1);
    const int first = ws::test::Exec(WS_SELF, {"--die", "race/0"}).wait();
    const int second = ws::test::Exec(WS_SELF, {"--die", "race/0"}).wait();
    const int third = ws::test::Exec(WS_SELF, {"--die", "race/0"}).wait();
    unsetenv("BUILD_SNAPSHOTTER_TEST_KILL_AT");
    unsetenv("BUILD_SNAPSHOTTER_TEST_KILL_ONCE");
    EXPECT_EQ(first, -SIGKILL);
    EXPECT_EQ(second, 3) << "--die returns 3 when the point does not kill the process";
    EXPECT_EQ(third, 3);
    EXPECT_EQ(ws::test::list_dir(once), std::vector<std::string>{"race_0.killed"});
}

TEST(Hooks, OnceClaimUnderConcurrencyKillsExactlyOne) {
    // N helpers, started together, each exec'd with an explicit envp that names
    // the same point and the same BUILD_SNAPSHOTTER_TEST_KILL_ONCE directory.
    // O_EXCL admits one creator: that process is SIGKILL (or 137 if the signal
    // was ignored), the others return from die() and exit 3, and one marker
    // file remains.
    ws::test::TempDir dir;
    const std::string once = dir("once");
    ASSERT_EQ(::mkdir(once.c_str(), 0700), 0);
    const std::vector<std::pair<std::string, std::string>> env = {
        {"BUILD_SNAPSHOTTER_TEST_KILL_AT", "race/0"},
        {"BUILD_SNAPSHOTTER_TEST_KILL_ONCE", once},
    };
    constexpr int n = 20;
    std::vector<std::unique_ptr<ws::test::Exec>> kids;
    kids.reserve(n);
    for (int i = 0; i < n; ++i) {
        kids.push_back(std::make_unique<ws::test::Exec>(
            WS_SELF, std::vector<std::string>{"--die", "race/0"}, env, ws::test::ExecEnv::Explicit));
    }
    int killed = 0;
    int lived = 0;
    for (const auto &kid : kids) {
        const int status = kid->wait();
        if (status == -SIGKILL || status == 137) {
            ++killed;
        } else if (status == 3) {
            ++lived;
        } else {
            ADD_FAILURE() << "helper status " << status << " is neither a kill nor --die's normal exit 3";
        }
    }
    EXPECT_EQ(killed, 1);
    EXPECT_EQ(lived, n - 1);
    EXPECT_EQ(ws::test::list_dir(once), std::vector<std::string>{"race_0.killed"});
}

TEST(Hooks, StoreKillAtIsASeparateVariable) {
    // configured_store_kill_at() reads BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT, the
    // variable the store-loss driver uses (integration_test.py killed_daemon);
    // a point named only there does not fire through WS_KILL_POINT, as in Go,
    // where killPoint reads KILL_AT only.
    ws::test::Exec unison(WS_SELF, {"--die", "x"},
                          {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "x"},
                           {"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "y"}});
    // The point is KILL_AT's, so the process dies at "x" and not at "y"; the
    // store variable alone, below, kills nothing.
    EXPECT_EQ(unison.wait(), -SIGKILL);
    ws::test::Exec store_only(WS_SELF, {"--die", "y"},
                              {{"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "y"}});
    EXPECT_EQ(store_only.wait(), 3);
}

TEST(Hooks, DiesBySignalOrExits137) {
    // die() is SIGKILL to self, then _exit(137) when that was ignored (the PID
    // namespace init's case); the visible result of the first step is a
    // signalled process.
    ws::test::Exec child(WS_SELF, {"--die", "step"}, {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "step"}});
    EXPECT_EQ(child.wait(), -SIGKILL);
}

// jobTrace and jobGate (hooks_test_build.go): the trace's two lines, and the
// gated job's child, which SIGTERM does not end.
TEST(Hooks, JobTraceAndStubbornChild) {
    ws::test::TempDir dir;
    const std::string hooks = dir.path() + "/test-hooks";
    std::filesystem::create_directory(hooks);
    const std::string config = dir.path() + "/config.json";
    const auto put = [&](const char *name, const std::string &text) { std::ofstream(hooks + "/" + name) << text; };
    put("gate", "");
    put("JOB_TRACE", hooks + "/trace\n");
    put("JOB_GATE", hooks + "/gate remove\n");
    put("JOB_STUBBORN", "remove\n");
    {
        const ws::testhook::JobTrace trace(config, "f", "remove");
        ws::testhook::job_gate(config, "snapshot");
        EXPECT_FALSE(std::filesystem::exists(hooks + "/JOB_STUBBORN.pid"));
        ws::testhook::job_gate(config, "remove");
    }
    pid_t child = 0;
    std::ifstream(hooks + "/JOB_STUBBORN.pid") >> child;
    ASSERT_GT(child, 1);
    EXPECT_EQ(::getsid(child), child);
    // Once it is sleep, its trap is set.
    std::string comm;
    for (int i = 0; i < 500 && comm != "sleep"; ++i) {
        std::ifstream("/proc/" + std::to_string(child) + "/comm") >> comm;
        std::this_thread::sleep_for(10ms);
    }
    ASSERT_EQ(comm, "sleep");
    EXPECT_EQ(std::filesystem::read_symlink("/proc/" + std::to_string(child) + "/fd/1"), "/dev/null");
    ::kill(child, SIGTERM);
    ::kill(child, SIGINT);
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(::kill(child, 0), 0);
    ::kill(child, SIGKILL);
    // Reaped by the gate, so that a canceller does not take its zombie for a live child.
    for (int i = 0; i < 500 && ::kill(child, 0) == 0; ++i) {
        std::this_thread::sleep_for(10ms);
    }
    EXPECT_EQ(::kill(child, 0), -1);

    std::ifstream trace(hooks + "/trace");
    for (const char *want : {"start", "end"}) {
        std::string event, id, op;
        long long pid = 0, at = 0;
        trace >> event >> pid >> at >> id >> op;
        EXPECT_EQ(event, want);
        EXPECT_EQ(pid, ::getpid());
        EXPECT_GT(at, 0);
        EXPECT_EQ(id + " " + op, "f remove");
    }
}

#else

TEST(Hooks, ReleaseHasNoHook) {
    EXPECT_FALSE(ws::testhooks_built());
    // The release reads no variable, so its getters answer "" whatever the
    // environment holds, and a configured point dies nowhere.
    ws::test::Exec child(WS_SELF, {"--die", "x"},
                         {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "x"},
                          {"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "x"}});
    EXPECT_EQ(child.wait(), 3);
    EXPECT_EQ(ws::testhook::configured_kill_at(), "");
    EXPECT_EQ(ws::testhook::configured_store_kill_at(), "");
}

TEST(Hooks, UnclaimedPointReturns) {
    // In the release claim_once is false, so even the empty point name dies
    // nowhere.
    EXPECT_FALSE(ws::testhook::claim_once(""));
}

#endif

} // namespace

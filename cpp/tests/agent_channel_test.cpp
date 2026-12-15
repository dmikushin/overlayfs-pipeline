// SPDX-License-Identifier: GPL-2.0-or-later
//
// The Go fixture is the protocol peer: it calls daemon.go's real readRequest,
// then records the bytes and descriptors observed from both clients.

#include "support.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <fstream>
#include <string>

#ifndef WS_CONTROL
#error "WS_CONTROL must name the C++ workspaced command"
#endif
#ifndef WS_REPO
#error "WS_REPO must name the source checkout"
#endif

namespace {

TEST(AgentChannel, GoComparedHarnessRecordsEveryRequiredErrorPath) {
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    const std::string output = dir("agent");
    const pid_t child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        const std::string runner = std::string(WS_REPO) + "/tests/agent_channel/run.sh";
        ::execl("/bin/bash", "bash", runner.c_str(), WS_REPO, WS_CONTROL,
                output.c_str(), static_cast<char *>(nullptr));
        ::_exit(127);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(WEXITSTATUS(status), 0);
    std::ifstream go(output + "/go.json");
    std::ifstream cpp(output + "/cpp.json");
    const std::string got((std::istreambuf_iterator<char>(go)), {});
    const std::string port((std::istreambuf_iterator<char>(cpp)), {});
    // The fixture itself exercises normal status/sync and the four required
    // errors: unset agent socket, absent socket, peer close, malformed reply.
    for (const char *name : {"status", "sync-outside-repo", "unset-agent-env", "socket-missing",
                             "close-after-accept", "malformed-reply"}) {
        EXPECT_NE(got.find(name), std::string::npos);
        EXPECT_NE(port.find(name), std::string::npos);
    }
}

} // namespace

// SPDX-License-Identifier: GPL-2.0-or-later
//
// The Go fixture is the protocol peer: it calls daemon.go's real readRequest,
// then records the bytes and descriptors observed from both clients.

#include "support.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <cctype>
#include <cstring>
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
    ASSERT_FALSE(got.empty());
    ASSERT_FALSE(port.empty());
    // Each run has a private root, process id and fresh slog values. Those are
    // transport-independent volatility; every exit, stdout, stderr message and
    // observed request frame must otherwise be Go-equal.
    const auto normalize = [](std::string text) {
        for (std::size_t at = 0; (at = text.find("/go/", at)) != std::string::npos;) {
            text.replace(at, 4, "/CLIENT/");
            at += 8;
        }
        for (std::size_t at = 0; (at = text.find("/cpp/", at)) != std::string::npos;) {
            text.replace(at, 5, "/CLIENT/");
            at += 8;
        }
        for (const char *key : {"time=", "request=", "invocation=", "pid="}) {
            for (std::size_t at = 0; (at = text.find(key, at)) != std::string::npos;) {
                const std::size_t begin = at + std::strlen(key);
                std::size_t end = begin;
                while (end < text.size() && !std::isspace(static_cast<unsigned char>(text[end]))) ++end;
                text.replace(begin, end - begin, "<volatile>");
                at = begin + 10;
            }
        }
        return text;
    };
    EXPECT_EQ(normalize(port), normalize(got));
}

} // namespace

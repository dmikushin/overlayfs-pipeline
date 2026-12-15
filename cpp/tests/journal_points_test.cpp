// SPDX-License-Identifier: GPL-2.0-or-later
//
// Option A scanner (CPPD-CRASH 1.2): every WS_KILL_POINT("literal") and every
// die_store("literal") in cpp/**/*.cpp is a point of the exported table. A
// store-channel literal must be the point of a row whose env column is the
// STORE variable, so a typo or a stale die_store call fails this test. The
// site column is not parsed out of the signature; the row states it, and a
// reviewer greps the function. A linker section (option B) would not fail
// this test when a new literal is added and forgotten in the table.

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include "core/journal_points.hpp"
#include "support.hpp"

#ifndef WS_CONTROL
#error "WS_CONTROL must name wscore_control"
#endif
#ifndef WS_REPO
#error "WS_REPO must name repository root"
#endif

#ifndef WS_CPP_DIR
#error "WS_CPP_DIR: the cpp/ source directory"
#endif

namespace {

// A hook is CALL("literal") outside a comment. Comments are skipped so a
// sentence that names the call form is not a hook; string arguments of the
// call itself are not skipped, or the literal would be gone before the match.
// CALL is WS_KILL_POINT (KILL_AT) or die_store (STORE_KILL_AT).
std::vector<std::string> call_literals(const std::string &text, const std::string &key) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            i += 2;
            while (i < text.size() && text[i] != '\n') {
                ++i;
            }
            continue;
        }
        if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            i += 2;
            while (i + 1 < text.size() && !(text[i] == '*' && text[i + 1] == '/')) {
                ++i;
            }
            i = std::min(i + 2, text.size());
            continue;
        }
        if (i + key.size() < text.size() && text.compare(i, key.size(), key) == 0) {
            const bool ident = i > 0 && (std::isalnum(static_cast<unsigned char>(text[i - 1])) ||
                                         text[i - 1] == '_');
            if (!ident) {
                std::size_t j = i + key.size();
                while (j < text.size() && std::isspace(static_cast<unsigned char>(text[j]))) {
                    ++j;
                }
                if (j < text.size() && text[j] == '(') {
                    ++j;
                    while (j < text.size() && std::isspace(static_cast<unsigned char>(text[j]))) {
                        ++j;
                    }
                    if (j < text.size() && text[j] == '"') {
                        ++j;
                        std::string lit;
                        while (j < text.size() && text[j] != '"') {
                            lit.push_back(text[j]);
                            ++j;
                        }
                        out.push_back(lit);
                        i = j;
                        continue;
                    }
                }
            }
        }
        ++i;
    }
    return out;
}

std::vector<std::string> cpp_files() {
    std::vector<std::string> out;
    for (const auto &entry : std::filesystem::recursive_directory_iterator(WS_CPP_DIR)) {
        if (entry.is_regular_file() && entry.path().extension() == ".cpp") {
            out.push_back(entry.path().string());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string go_journal_points(const ws::test::TempDir &dir) {
    const std::string binary = dir("workspaced");
    const std::string log = dir("go-build.log");
    const pid_t build = ::fork();
    if (build == 0) {
        const int fd = ::open(log.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0 || ::dup2(fd, STDOUT_FILENO) < 0 || ::dup2(fd, STDERR_FILENO) < 0 || ::chdir(WS_REPO) != 0) {
            ::_exit(127);
        }
        ::close(fd);
        ::setenv("GO111MODULE", "on", 1);
#if defined(WS_TESTHOOKS)
        char *const argv[] = {const_cast<char *>("go"), const_cast<char *>("build"), const_cast<char *>("-tags"),
                              const_cast<char *>("testhooks"), const_cast<char *>("-o"), const_cast<char *>(binary.c_str()),
                              const_cast<char *>("./cmd/workspaced"), nullptr};
#else
        char *const argv[] = {const_cast<char *>("go"), const_cast<char *>("build"), const_cast<char *>("-o"),
                              const_cast<char *>(binary.c_str()), const_cast<char *>("./cmd/workspaced"), nullptr};
#endif
        ::execv("/usr/bin/go", argv);
        ::_exit(127);
    }
    int status = 0;
    if (build == -1 || ::waitpid(build, &status, 0) != build || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        ADD_FAILURE() << "go build ./cmd/workspaced failed:\n" << ws::test::read_file(log);
        return {};
    }

    const std::string output = dir("go-journal-points");
    const pid_t run = ::fork();
    if (run == 0) {
        const int fd = ::open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0 || ::dup2(fd, STDOUT_FILENO) < 0 || ::dup2(fd, STDERR_FILENO) < 0) {
            ::_exit(127);
        }
        ::close(fd);
        char *const argv[] = {const_cast<char *>(binary.c_str()), const_cast<char *>("journal-points"), nullptr};
        ::execv(binary.c_str(), argv);
        ::_exit(127);
    }
    if (run == -1 || ::waitpid(run, &status, 0) != run || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        ADD_FAILURE() << "workspaced journal-points failed";
        return {};
    }
    return ws::test::read_file(output);
}

TEST(JournalPoints, ExportMatchesGoColumnsAndOwnsEveryLiteral) {
    const ws::test::TempDir dir;
    const std::string tsv = ws::format_journal_points();
    ASSERT_EQ(tsv, go_journal_points(dir));
    ASSERT_FALSE(tsv.empty());
    ASSERT_EQ(tsv.back(), '\n');

    const std::string env = ws::journal_point_kill_env();
    const std::string store = ws::journal_point_store_kill_env();
#if defined(WS_TESTHOOKS)
    EXPECT_EQ(env, "BUILD_SNAPSHOTTER_TEST_KILL_AT");
    EXPECT_EQ(store, "BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT");
#else
    EXPECT_EQ(env, "none-in-release");
    EXPECT_EQ(store, "none-in-release");
#endif

    struct Exported {
        std::string point;
        std::string env;
    };
    std::vector<std::string> points;
    std::vector<Exported> exported;
    std::stringstream lines(tsv);
    std::string line;
    while (std::getline(lines, line)) {
        std::vector<std::string> fields;
        std::size_t i = 0;
        while (i <= line.size()) {
            const std::size_t tab = line.find('\t', i);
            if (tab == std::string::npos) {
                fields.push_back(line.substr(i));
                break;
            }
            fields.push_back(line.substr(i, tab - i));
            i = tab + 1;
        }
        ASSERT_EQ(fields.size(), 4u) << line;
        for (const std::string &field : fields) {
            EXPECT_FALSE(field.empty()) << line;
        }
        EXPECT_TRUE(fields[2] == store || fields[2] == env);
        points.push_back(fields[1]);
        exported.push_back(Exported{fields[1], fields[2]});
    }

    const auto on_channel = [&](const std::string &lit, const std::string &channel) {
        return std::find_if(exported.begin(), exported.end(), [&](const Exported &row) {
                   return row.point == lit && row.env == channel;
               }) != exported.end();
    };

    int literals = 0;
    int store_literals = 0;
    for (const std::string &file : cpp_files()) {
        const std::string text = ws::test::read_file(file);
        for (const std::string &lit : call_literals(text, "WS_KILL_POINT")) {
            ++literals;
            EXPECT_TRUE(on_channel(lit, env))
                << file << " has a KILL_AT point " << lit
                << " that is not exported with the KILL_AT env column";
        }
        for (const std::string &lit : call_literals(text, "die_store")) {
            ++store_literals;
            EXPECT_TRUE(on_channel(lit, store))
                << file << " has a store-channel point " << lit
                << " that is not exported with the STORE env column";
        }
    }
    EXPECT_GT(literals, 0) << "the scanner found no WS_KILL_POINT literal; it is not looking at cpp/";
    EXPECT_GT(store_literals, 0) << "the scanner found no die_store literal; a stale store point would pass";
}

} // namespace

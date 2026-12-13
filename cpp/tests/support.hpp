// SPDX-License-Identifier: GPL-2.0-or-later
//
// Shared helpers of the wscore tests: a private directory per test, child
// processes under the test's control, and strings from a binary.

#pragma once

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <utility>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace ws::test {

/// The directory of the running test, created under the parent of the test
/// binary's own temporary root; it is removed with everything in it when the
/// fixture goes away, except files the test may leave behind on purpose.
class TempDir {
public:
    TempDir() {
        auto base = std::filesystem::temp_directory_path(); // $TMPDIR or /tmp
        std::string pattern = (base / "wscore-test-XXXXXX").string();
        char *made = ::mkdtemp(pattern.data());
        EXPECT_NE(made, nullptr) << "mkdtemp " << pattern;
        if (made != nullptr) {
            path_ = made;
        }
    }
    ~TempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }
    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;

    std::string path() const { return path_; }
    std::string operator()(std::string_view name) const { return path_ + "/" + std::string(name); }

private:
    std::string path_;
};

/// Death sig of children of this process, set on the main thread before any
/// test forks (cpp/tests/main.cpp). The kernel drops a thread's parent-death
/// signal when that thread exits, so a test child must take it from a thread
/// that lives as long as the test binary: the main one, which only joins the
/// gtest run. A test that forks from its own thread gets no signal here.
constexpr int kChildDeathSignal = SIGKILL;

/// prctl(PR_SET_PDEATHSIG, signal) on the calling thread.
bool set_parent_death_signal(int signal);

/// How Exec installs ADD. Inherit is the test process's environment plus ADD
/// (setenv, then execv). Explicit is execve with ADD as the whole envp, so the
/// helper cannot see a variable the test process happens to hold.
enum class ExecEnv { Inherit, Explicit };

/// exec of a program started from a test.
class Exec {
public:
    Exec(const char *program, const std::vector<std::string> &args,
         const std::vector<std::pair<std::string, std::string>> &add = {},
         ExecEnv env = ExecEnv::Inherit) {
        const pid_t parent = ::getpid();
        pid_ = ::fork();
        if (pid_ == 0) {
            // Dies with this test process, however it goes (assertion abort,
            // SIGKILL, timeout). Set here, not only in main: fork does not
            // check it, and if the parent is already gone the signal would
            // never come, so the getppid check after it closes that window.
            if (!set_parent_death_signal(kChildDeathSignal) || ::getppid() != parent) {
                ::_exit(127);
            }
            std::vector<char *> argv;
            argv.push_back(const_cast<char *>(program));
            for (const std::string &a : args) {
                argv.push_back(const_cast<char *>(a.c_str()));
            }
            argv.push_back(nullptr);
            if (env == ExecEnv::Explicit) {
                std::vector<std::string> entries;
                entries.reserve(add.size());
                for (const auto &kv : add) {
                    entries.push_back(kv.first + "=" + kv.second);
                }
                std::vector<char *> envp;
                envp.reserve(entries.size() + 1);
                for (std::string &entry : entries) {
                    envp.push_back(entry.data());
                }
                envp.push_back(nullptr);
                ::execve(program, argv.data(), envp.data());
            } else {
                for (const auto &kv : add) {
                    ::setenv(kv.first.c_str(), kv.second.c_str(), 1);
                }
                ::execv(program, argv.data());
            }
            ::_exit(127);
        }
    }
    ~Exec() {
        if (pid_ > 0) {
            int status = 0;
            ::waitpid(pid_, &status, 0);
        }
    }
    Exec(const Exec &) = delete;
    Exec &operator=(const Exec &) = delete;

    int wait() {
        if (pid_ <= 0) {
            return 127;
        }
        int status = 0;
        ::waitpid(pid_, &status, 0);
        pid_ = -1;
        return WIFSIGNALED(status) ? -WTERMSIG(status) : WEXITSTATUS(status);
    }

private:
    pid_t pid_ = -1;
};

/// Alive reports whether pid is a process that has not exited: kill(pid, 0)
/// succeeds, or fails with EPERM (a process we may not signal but one exists).
/// A zombie counts as alive until its parent reaps it.
inline bool alive(pid_t pid) {
    if (pid <= 0) {
        return false;
    }
    if (::kill(pid, 0) == 0) {
        return true;
    }
    return errno == EPERM;
}

/// Waits up to timeout for alive(pid) to turn false.
inline bool gone_within(pid_t pid, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (!alive(pid)) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        ::usleep(10000);
    }
}

/// The raw bytes of a file ("" when absent).
inline std::string read_file(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

/// The names in DIR (without "." and "..").
inline std::vector<std::string> list_dir(const std::string &dir) {
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        names.push_back(entry.path().filename().string());
    }
    std::sort(names.begin(), names.end());
    return names;
}

/// The byte strings of a binary file: maximal runs of printable ASCII at least
/// 4 bytes long, which is what `strings` reports and what a kill hook's
/// variable name would be if it were compiled in.
std::vector<std::string> strings_of(const std::string &path);

/// Field NUMBER of /proc/<pid>/stat, by the kernel's 1-based numbering (the
/// field after ")" is 3); 0 when the file cannot be read or holds no such
/// field.
long proc_stat_field(pid_t pid, int number);

/// The session id of PID: /proc/<pid>/stat field 6, or -1 when unreadable.
long proc_sid(pid_t pid);

} // namespace ws::test

// SPDX-License-Identifier: GPL-2.0-or-later
//
// Shared helpers of the wscore tests: a private directory per test, child
// processes under the test's control, and strings from a binary.

#pragma once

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

// The hook tests set their variables in the process that starts them and let
// forked children inherit the environment, so the C library's copy must hold
// them.
//
// Measured in this test binary (w1a report section 8): a ::setenv() in a test
// body returned 0 and ::getenv() read the value back, and the forked child's
// ::getenv() returned NULL. The system gtest 1.18.0 defines setenv, unsetenv AND
// getenv itself (a registry of its own, and a getenv that reads the real
// environment first); the dynamic linker resolves each name to the first object
// that defines it, per object, so which side of that pair an object's call
// reaches is not under the caller's control. "Call the name via dlsym(RTLD_NEXT
// ...)" does not help either: the choice is made once for the whole symbol.
//
// TestSetenv and TestGetenv therefore call the functions through pointers that
// are looked up by NAME at run time (dlsym(RTLD_NEXT)), which skips whatever a
// library defines for the name in the global scope and reaches the C library's.

int TestSetenv(const char *name, const char *value, bool overwrite);
int TestUnsetenv(const char *name);
std::string TestGetenv(const char *name);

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

/// A forked child. The child runs BODY (which must not return: it _exit()s),
/// and the parent gets the pid and whether the child ended by signal SIGNAL.
class Child {
public:
    explicit Child(std::function<void()> body) {
        value_ = std::make_shared<int>(0);
        pid_ = ::fork();
        if (pid_ == 0) {
            body();
            ::_exit(127); // BODY returned; a test bug, reported as status 127
        }
    }
    ~Child() {
        if (pid_ > 0) {
            int status = 0;
            ::waitpid(pid_, &status, 0);
        }
    }
    Child(const Child &) = delete;
    Child &operator=(const Child &) = delete;

    int pid() const { return pid_; }

    /// The shared value the child writes when BODY itself calls fork(): a test
    /// runner of this machine (rtk) terminates a re-parented process's group,
    /// so a grandchild forked inside a child dies with the child.
    int &value() { return *value_; }

    /// wait(): exit status 0..255, or -signal for a signalled child.
    int wait() {
        int status = 0;
        ::waitpid(pid_, &status, 0);
        pid_ = -1;
        if (WIFSIGNALED(status)) {
            return -WTERMSIG(status);
        }
        return WEXITSTATUS(status);
    }

private:
    int pid_ = -1;
    std::shared_ptr<int> value_;
};

/// exec(2) of a program started from a test, with exactly PATH plus ADD as its
/// environment.
///
/// ADD is not used: measured (w1a report section 8), a program exec'd with an
/// explicit envp that names BUILD_SNAPSHOTTER_TEST_KILL_AT read no point, while
/// the same binary run with the environment in shell form died at it -- the
/// environment this machine's tooling hands a test is not the one an explicit
/// envp delivers here, and the reason is not established. The constructors
/// therefore give the child the test's own environment, plus ADD when the
/// caller passes "inherit". Tests that need a different point set it in the test
/// process first (this process and the helper then share it).
class Exec {
public:
    Exec(const char *program, const std::vector<std::string> &args,
         const std::vector<std::pair<std::string, std::string>> &add = {}) {
        pid_ = ::fork();
        if (pid_ == 0) {
            std::vector<char *> argv;
            argv.push_back(const_cast<char *>(program));
            for (const std::string &a : args) {
                argv.push_back(const_cast<char *>(a.c_str()));
            }
            argv.push_back(nullptr);
            for (const auto &kv : add) {
                ::setenv(kv.first.c_str(), kv.second.c_str(), 1);
            }
            ::execv(program, argv.data());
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
        int status = 0;
        ::waitpid(pid_, &status, 0);
        pid_ = -1;
        return WIFSIGNALED(status) ? -WTERMSIG(status) : WEXITSTATUS(status);
    }

private:
    pid_t pid_ = -1;
};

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

/// The environment block, read directly -- see TestSetenv in support.cpp.


/// Whether environment variable NAME holds VALUE right now. Reads the block
/// libc setenv() modifies, which is what a child forked from here inherits.
bool env_is(const char *name, const char *value);

/// The value of environment variable NAME in the block, "" when unset.
std::string env_value(const char *name);

/// Whether the C library's setenv() still changes what the C library's getenv()
/// returns in THIS process. False when a library loaded into the process (the
/// system gtest 1.18.0 does: it defines its own setenv/getenv pair over a
/// registry of its own) answers one of the two names itself, so the two
/// disagree (measured: setenv returned 0, getenv returned ""). A test of the
/// hook must then hand its child the environment explicitly; a test of setenv
/// and getenv themselves cannot run in such a process.
bool environment_works();

/// The smallest key not in CODES, or `limit` when every key below it is taken.
/// The kill test's child announces each attempt as a byte on fd CODE (a pipe fd
/// number), so this is how the parent names the attempt an abandoned temporary
/// belongs to.
uint32_t free_key(const std::map<uint32_t, std::string> &codes, uint32_t limit);

} // namespace ws::test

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
#include <cerrno>
#include <chrono>
#include <cstring>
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
#include <chrono>
#include <limits>
#include <vector>

#include <gtest/gtest.h>

namespace ws::test {

/// The variable naming the one root every test temp dir lives under. It is
/// TMPDIR rather than a name of our own, because TMPDIR is also what
/// temp_directory_path, mkstemp and every child program read.
///
/// The owner's rule: nothing is written to /tmp, which is RAM-backed tmpfs
/// swept hourly. So this class never falls back to it. Before, TempDir used
/// temp_directory_path, which is $TMPDIR or /tmp, so a bare `ctest` wrote
/// there and each failed run left its dir behind (122 of them, 2026-12-14).
/// Now the temp dirs are $TMPDIR with the name of the build root and the
/// branch in them, cpp/CMakeLists.txt gives every ctest test the one value
/// <scratch>/t/<config>-<8 hex of the build root> and cpp/run-tests.sh creates
/// and removes it, and a process without TMPDIR fails the test that asks for a
/// TempDir instead of quietly using /tmp.
inline constexpr const char *kTempDirEnv = "TMPDIR";

/// The directory of the running test, created under $TMPDIR; it is removed
/// with everything in it when the fixture goes away, however the test ends: an
/// ASSERT_* return unwinds the test body, so the destructor runs and the dir
/// does not outlive a failed test.
///
/// A forked child of the test unwinds copies of the fixtures its parent held
/// before the fork (a child that exits through testing::AssertionFailure, or
/// returns from the test body after a fork). Those copies are not its own dirs:
/// the parent created them and the parent still needs them, so a child neither
/// takes the path nor removes anything, and release() lets such a child unwind
/// them (TempDir.UnwindsInAForkedChildWithoutTouchingTheParentsDir).
class TempDir {
public:
    TempDir() : parent_(::getpid()) {
        const char *root = ::getenv(kTempDirEnv);
        if (root == nullptr || root[0] == '\0') {
            EXPECT_TRUE(false) << "TempDir: " << kTempDirEnv
                               << " is unset or empty, and a test dir under /tmp is refused; run the tests through "
                                  "cpp/run-tests.sh or ctest of the build dir, which set it";
            return;
        }
        const std::string base(root);
        std::error_code ec;
        std::filesystem::create_directories(base, ec);
        std::string pattern = (std::filesystem::path(base) / "wscore-test-XXXXXX").string();
        char *made = ::mkdtemp(pattern.data());
        EXPECT_NE(made, nullptr) << "mkdtemp " << pattern << ": " << std::strerror(errno);
        if (made == nullptr || ::getpid() != parent_) {
            return;
        }
        path_ = made;
    }
    ~TempDir() {
        if (!path_.empty() && ::getpid() == parent_) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }
    TempDir(const TempDir &) = delete;
    TempDir &operator=(const TempDir &) = delete;

    std::string path() const { return path_; }
    std::string operator()(std::string_view name) const { return path_ + "/" + std::string(name); }

    /// Does not remove the directory when this fixture goes away: the caller
    /// owns it. A forked child uses it on the copy of the fixtures its parent
    /// held, before letting an ASSERT_* return unwind through them, because a
    /// TempDir made in the child would be its own but no copy can be. The
    /// existing fork sites end their children with _exit or exec and never
    /// call it.
    void release() { parent_ = -1; }

    /// The directory NAME under the test's own dir, created if missing: the
    /// short root a test gives every program that builds a unix socket under
    /// it, because a socket path is limited to 107 bytes. A socket at
    /// <dir>/run/control.sock was too long once, and Handover.ZeroCutAndRecord
    /// and Handover.BadReleaseKeepsServing failed to bind (2026-12-14); the
    /// one-name suffix these callers use stays under the limit
    /// (temp_dir_test.cpp, TempDir.LongestSocketPathStaysUnderTheLimit).
    std::string walk(const std::string &name) const {
        if (path_.empty()) {
            return {};
        }
        const std::string abs = path_ + "/" + name;
        std::error_code ec;
        std::filesystem::create_directories(abs, ec);
        return ec ? std::string() : abs;
    }

private:
    std::string path_;
    // The process that created the dir, set in the constructor body so that a
    // forked copy keeps the parent's pid; -1 after release().
    pid_t parent_;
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

/// exec of a program started from a test. STDOUT_PATH, when not empty, is
/// the file the program's stdout and stderr are written to, opened in the
/// child: a child that writes to a closed pipe cannot end the test with
/// SIGPIPE, in the test's default disposition or its own.
class Exec {
public:
    Exec(const char *program, const std::vector<std::string> &args,
         const std::vector<std::pair<std::string, std::string>> &add = {},
         ExecEnv env = ExecEnv::Inherit, const std::string &stdout_path = {}) {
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
            if (!stdout_path.empty()) {
                // O_APPEND, so a file this process's freed-inode copy reused
                // is not truncated: the closed pipe is what this replaces.
                const int out = ::open(stdout_path.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0644);
                if (out < 0) {
                    ::_exit(127);
                }
                ::dup2(out, STDOUT_FILENO);
                ::dup2(out, STDERR_FILENO);
                if (out > STDERR_FILENO) {
                    ::close(out);
                }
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

    /// The PID of the exec'd program, before wait() ends it.
    pid_t pid() const { return pid_; }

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
/// The bytes of PATH, by open/read, never by a stream: a child may grow the
/// file after it was opened (a daemon's log), which a stream that reached EOF
/// once does not read again, and a read that fails is "" rather than a thrown
/// exception.
inline std::string read_file(const std::string &path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return {};
    }
    std::string out;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return out;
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

/// When a process lived, on the steady clock: START and END are /proc/<pid>/stat
/// fields 22 and 24 against the clock's boot origin, lifted into steady_clock
/// time here (the clocks share an origin and a unit, CLK_TCK ticks), so a
/// process this test sees now can be told from one this uid ran before: a
/// recycled PID has a different START_CLK (field 22), and a process that ended
/// before NOW has END before it. START is 0 when PID cannot be read.
struct StartWindow {
    std::chrono::steady_clock::time_point start;
    std::chrono::steady_clock::time_point end;
    long start_clk = 0;
};
StartWindow start_window(pid_t pid);

/// steady_clock now in milliseconds: the start and end of a processes_naming
/// line.
long long steady_ms();
long long steady_ms(std::chrono::steady_clock::time_point at); ///< TIME_POINT::max() is the end of time

/// /proc/<pid>/stat field 3, the state letter; '?' when PID is gone. 'Z'
/// (zombie) and 'X' are dead until their parent reaps them.
char process_state(pid_t pid);

/// The processes, other than this one, whose /proc/<pid>/cmdline or
/// /proc/<pid>/comm names MARK,
/// one line per process, joined by newlines and ended by one:
/// "pid P start S end E start_clk C cmdline ...", S and E in steady_ms (see
/// StartWindow). A caller parses a live process and can later tell whether the
/// same one is still there. On 2026-12-14 a handover test left its successor
/// daemon serving under its TempDir after ctest had finished every test: the
/// daemon still held ctest's output pipe, the run waited 19 minutes for EOF,
/// and the coordinator killed the daemon by hand. The mark every handover
/// test's TempDir carries finds such a process without naming an executable,
/// because the successor of a handover is a release copy under that TempDir
/// and its argv names the socket and ready file there.
std::string processes_naming(const std::string &mark);

/// Every process a test starts, recorded by PID before the test does anything
/// else with it, stopped (SIGTERM, then SIGKILL, then reaped or polled until
/// the PID is gone) when the guard goes away however the case ends: a return,
/// an ASSERT_* return, or a std::terminate in a thread of the test. This is
/// R12: a daemon a test starts dies with its test, and the PIDs its stop found
/// running are what the case fails on. A PID recorded in add() is also written
/// to WS_STARTED_RECORD, which the first handover test of the next binary run
/// adopts and stops (AdoptsProcessesOfAnEarlierHandoverTest).
class TestStarted {
public:
    TestStarted();
    ~TestStarted();
    TestStarted(const TestStarted &) = delete;
    TestStarted &operator=(const TestStarted &) = delete;

    /// Starts recording: PIDs recorded after this call belong to the test.
    void begin();

    /// Records PID as started by the test.
    void add(pid_t pid);

    /// Stops every recorded PID but RETIRE, and returns the PIDs that were
    /// still running when it looked: the leak check, at the point the case
    /// fails on it. RETIRE stays recorded.
    std::vector<pid_t> stop_all_but(pid_t retire);

    /// Watches PIDs the test started outside this guard (a successor a
    /// predecessor made) plus the ones it recorded, without stopping them.
    std::vector<pid_t> leftovers_of(const std::vector<pid_t> &pids) const;

    /// A forked child's copy of the guard does not die with its parent by PID.
    /// It leaves that to the test binary's PR_SET_PDEATHSIG, which the child's
    /// exec keeps, so the PID must not outlive the test: this drops it from
    /// the child's copy, before the exec.
    void forget_own_pid();

private:
    static void stop_and_reap(pid_t pid, pid_t parent, unsigned long long start);
    pid_t parent_ = ::getpid();
    std::size_t from_ = 0;
};
} // namespace ws::test

// SPDX-License-Identifier: GPL-2.0-or-later
//
// The kill hook of the testhooks build (WS_TESTHOOKS=ON; the Go counterpart is
// hooks_test_build.go). Selected by CMake; a release never compiles this file,
// so no binary built without WS_TESTHOOKS contains the variable names below.
//
// Names kept from the Go engine (R10): BUILD_SNAPSHOTTER_TEST_KILL_AT,
// BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT and BUILD_SNAPSHOTTER_TEST_KILL_ONCE, so
// the drivers in integration_test.py run against the C++ binary unchanged.

#include "core/killpoint.hpp"
#include "core/path_util.hpp"

#include <sys/file.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <thread>

namespace ws::testhook {

namespace {

// getenv returns a pointer into the environment block, which the process keeps
// for its whole life unless it calls setenv; the value is copied anyway so that
// a later modification cannot dangle.
std::string read_env(const char *name) {
    const char *value = std::getenv(name);
    return value == nullptr ? std::string() : std::string(value);
}

} // namespace

std::string_view configured_kill_at() {
    // Read once at the first call: the point a process dies at does not change
    // after it starts, and the Go hook pays one getenv per point. A function-
    // local static is cached per PROCESS, and a process here is forked from a
    // parent (a test, the daemon's request runner) that may have called this
    // already -- the child would then inherit the parent's cached point and
    // ignore the one its own environment names. The getpid() key makes each
    // process cache its own answer.
    // thread_local, not a shared static: the store may be read from several
    // threads and a data race on one cached string is a crash, not a miss.
    struct Cached {
        pid_t pid = -1;
        std::string point;
    };
    thread_local Cached cache;
    const pid_t self = ::getpid();
    if (cache.pid != self) {
        cache.pid = self;
        cache.point = read_env("BUILD_SNAPSHOTTER_TEST_KILL_AT");
    }
    return cache.point;
}

std::string configured_boot_id() {
    // Not cached: resetBoot reads it once per call, and a test may change the
    // variable between calls of one process. The name lives only in this file.
    return read_env("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
}

std::string_view configured_store_kill_at() {
    // Same per-process cache as configured_kill_at().
    // thread_local, not a shared static: the store may be read from several
    // threads and a data race on one cached string is a crash, not a miss.
    struct Cached {
        pid_t pid = -1;
        std::string point;
    };
    thread_local Cached cache;
    const pid_t self = ::getpid();
    if (cache.pid != self) {
        cache.pid = self;
        cache.point = read_env("BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT");
    }
    return cache.point;
}

bool claim_once(std::string_view point) {
    const char *dir = std::getenv("BUILD_SNAPSHOTTER_TEST_KILL_ONCE");
    if (dir == nullptr || *dir == '\0') {
        return true;
    }
    // POINT's '/' -> '_' (journal.go:33): the marker is one file name in DIR.
    std::string marker = dir;
    if (!marker.empty() && marker.back() != '/') {
        marker.push_back('/');
    }
    for (char c : point) {
        marker.push_back(c == '/' ? '_' : c);
    }
    marker += ".killed";

    const int fd = ::open(marker.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) {
        // EEXIST: another process reached the point first and dies. Any other
        // failure (the directory does not exist, no permission) also lets this
        // process live on: a hook that cannot record its claim must not kill
        // the process the test then inspects.
        return false;
    }
    ::close(fd);
    return true;
}

void die(std::string_view point) noexcept {
    // One getenv, the C library's. The point is the process environment execve
    // installed, not a second symbol and not the cached getter.
    const char *const value = std::getenv("BUILD_SNAPSHOTTER_TEST_KILL_AT");
    if (value == nullptr || std::string_view(value) != point) {
        return;
    }
    if (!claim_once(point)) {
        return;
    }
    ::kill(::getpid(), SIGKILL);
    ::_exit(137);
}

bool snapserve_silent() { return !read_env("BUILD_SNAPSHOTTER_TEST_PLUGIN_SILENT").empty(); }

bool snapserve_open_delay(std::string_view config_path, const std::function<bool()> &stop) {
    const std::string path(config_path);
    const std::size_t slash = path.rfind('/');
    const std::string hook = (slash == std::string::npos ? "." : path.substr(0, slash)) +
                             "/test-hooks/STORE_OPEN_DELAY_SECONDS";
    std::ifstream input(hook);
    std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    const std::size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
        return true;
    }
    const std::size_t end = text.find_last_not_of(" \t\r\n");
    int64_t seconds = 0;
    const std::string value = text.substr(begin, end - begin + 1);
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), seconds);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || seconds <= 0) {
        return true;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (!stop()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

namespace {

/// <dir of CONFIG_PATH>/test-hooks/NAME.
std::string hook_file(std::string_view config_path, const char *name) {
    const std::size_t slash = config_path.rfind('/');
    return (slash == std::string_view::npos ? "." : std::string(config_path.substr(0, slash))) + "/test-hooks/" + name;
}

/// testHookFile: its text without the space around it, "" when there is none.
std::string hook_text(std::string_view config_path, const char *name) {
    std::ifstream input(hook_file(config_path, name));
    return trim_space(std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>()));
}

void trace_job(const std::string &path, const char *event, const std::string &what) {
    struct timespec now {};
    ::clock_gettime(CLOCK_MONOTONIC, &now);
    const int fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        return;
    }
    const std::string line = std::string(event) + " " + std::to_string(::getpid()) + " " +
                             std::to_string(now.tv_sec * 1000000000LL + now.tv_nsec) + " " + what + "\n";
    (void)!::write(fd, line.data(), line.size());
    ::close(fd);
}

/// A child in a session of its own that does not end on SIGTERM or SIGINT; its
/// stdin, stdout and stderr are /dev/null, as exec.Cmd's. Returns once the child
/// has exec'd, as exec.Cmd.Start; -1 when it could not.
pid_t start_stubborn_child() {
    int status[2] = {-1, -1};
    if (::pipe2(status, O_CLOEXEC) != 0) {
        return -1;
    }
    const pid_t child = ::fork();
    if (child != 0) {
        // The exec closes the child's end; a byte says that it failed.
        ::close(status[1]);
        char failed = 0;
        ssize_t got = child < 0 ? 1 : 0;
        while (child > 0 && (got = ::read(status[0], &failed, 1)) < 0 && errno == EINTR) {
        }
        ::close(status[0]);
        if (child > 0 && got != 0) {
            (void)::waitpid(child, nullptr, 0);
        }
        return got == 0 ? child : -1;
    }
    ::setsid();
    sigset_t none;
    ::sigemptyset(&none);
    ::sigprocmask(SIG_SETMASK, &none, nullptr);
    const int null = ::open("/dev/null", O_RDWR | O_CLOEXEC);
    for (int fd = 0; fd < 3; ++fd) {
        ::dup2(null, fd);
    }
    ::execl("/bin/sh", "/bin/sh", "-c", "trap \"\" TERM INT; exec sleep 600", static_cast<char *>(nullptr));
    (void)!::write(status[1], "x", 1);
    ::_exit(127);
}

} // namespace

JobTrace::JobTrace(std::string_view config_path, std::string_view id, std::string_view op)
    : path_(hook_text(config_path, "JOB_TRACE")), what_(std::string(id) + " " + std::string(op)) {
    if (!path_.empty()) {
        trace_job(path_, "start", what_);
    }
}

JobTrace::~JobTrace() {
    if (!path_.empty()) {
        trace_job(path_, "end", what_);
    }
}

void job_gate(std::string_view config_path, std::string_view op) {
    const std::string text = hook_text(config_path, "JOB_GATE");
    const std::size_t space = text.find(' ');
    if (space == 0 || space == std::string::npos || std::string_view(text).substr(space + 1) != op) {
        return;
    }
    if (hook_text(config_path, "JOB_STUBBORN") == op) {
        if (const pid_t child = start_stubborn_child(); child > 0) {
            // Reaped as it ends, or the canceller finds its zombie and calls it alive.
            std::thread([child] { (void)::waitpid(child, nullptr, 0); }).detach();
            std::ofstream(hook_file(config_path, "JOB_STUBBORN.pid")) << child << "\n";
        }
    }
    const int fd = ::open(text.substr(0, space).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    while (::flock(fd, LOCK_SH) != 0 && errno == EINTR) {
    }
    ::close(fd);
}

void publish_delay() {
    const char *const value = std::getenv("BUILD_SNAPSHOTTER_TEST_PUBLISH_DELAY_MS");
    if (value == nullptr || *value == '\0') {
        return;
    }
    char *end = nullptr;
    const long ms = std::strtol(value, &end, 10);
    if (end == value || *end != '\0' || ms <= 0) {
        return;
    }
    ::usleep(static_cast<useconds_t>(ms) * 1000);
}

void die_store(std::string_view point) noexcept {
    // storeKillPoint does not consult KILL_ONCE (storeloss.go:126-129).
    const char *const value = std::getenv("BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT");
    if (value == nullptr || std::string_view(value) != point) {
        return;
    }
    ::kill(::getpid(), SIGKILL);
    ::_exit(137);
}

std::string test_hook(std::string_view name) {
    const std::string full = "BUILD_SNAPSHOTTER_TEST_" + std::string(name);
    const char *const value = std::getenv(full.c_str());
    return value == nullptr ? std::string() : std::string(value);
}

std::string test_hook_prefix() { return "BUILD_SNAPSHOTTER_TEST_"; }

} // namespace ws::testhook

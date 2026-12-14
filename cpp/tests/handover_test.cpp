// SPDX-License-Identifier: GPL-2.0-or-later
//
// Handover protocol: the record is encoding/json of Go's handoverRecord, sdNotify
// sends MAINPID and BARRIER=1, and a client that keeps writing across the
// descriptor pass gets a full reply for every request it sent.
//
// Every process here is a test's: it dies with the test. A forked predecessor
// takes PR_SET_PDEATHSIG, its stdout and stderr go to files rather than the
// test binary's (ctest reads that pipe to EOF, and a process that held it kept
// a whole `ctest -j16` waiting 19 minutes on 2026-12-14), and the successor
// startSuccessor makes is recorded, stopped and reaped by the test's
// TestStarted guard however the test ends. Handover.NoProcessOutlivesItsTest
// fails when one survives.

#include "core/handover.hpp"
#include "core/json_go.hpp"
#include "core/sysx.hpp"
#include "support.hpp"

#include <iterator>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

std::string slurp(const std::string &path) {
    std::ifstream in(path);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// One process the leak check found: what it is and when it lived, as a line
/// of a processes_naming line, "pid P start S end E start_clk C cmdline ..."
/// (the S and E in steady_ms, the C the kernel's start clock), and what a
/// later process of the same uid can tell from it: the same process still
/// (C) and still alive now (E is where it ended, if it did).
struct StartedProc {
    pid_t pid = -1;
    std::chrono::steady_clock::time_point start; ///< live from S (steady_ms)
    std::chrono::steady_clock::time_point end;   ///< live until E (steady_ms)
    long start_clk = 0;
    std::string cmdline;
};

/// A PID the handover started (the record's new_pid), recorded with the
/// test's guard before the test does anything else with it, so no assertion
/// can leave it unowned.
void own(ws::test::TestStarted &started, pid_t pid) { started.add(pid); }

void write_file(const std::string &path, std::string_view body) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.good()) << path;
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
    ASSERT_TRUE(out.good()) << path;
}

struct Stopped {
    pid_t pid = -1;
    explicit Stopped(pid_t p) : pid(p) {}
    Stopped(const Stopped &) = delete;
    Stopped &operator=(const Stopped &) = delete;
    ~Stopped() { stop(); }
    void stop() {
        if (pid <= 0) {
            return;
        }
        ::kill(pid, SIGTERM);
        for (int i = 0; i < 50; ++i) {
            int status = 0;
            const pid_t got = ::waitpid(pid, &status, WNOHANG);
            if (got == pid || (got < 0 && errno == ECHILD)) {
                pid = -1;
                return;
            }
            ::poll(nullptr, 0, 10);
        }
        ::kill(pid, SIGKILL);
        int status = 0;
        ::waitpid(pid, &status, 0);
        pid = -1;
    }
};

bool wait_file(const std::string &path, int ms) {
    for (int left = ms; left > 0; left -= 10) {
        if (::access(path.c_str(), R_OK) == 0) {
            return true;
        }
        ::poll(nullptr, 0, 10);
    }
    return ::access(path.c_str(), R_OK) == 0;
}

/// The descriptors a test child gets: its own stdin and the test's log, never
/// the test process's stdout and stderr, which ctest reads as its pipe.
struct ChildStdio {
    int in = -1;
    int out = -1;
    bool ok() const { return in >= 0 && out >= 0; }
};

ChildStdio child_stdio(const std::string &log_path) {
    ChildStdio io;
    io.in = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    io.out = ::open(log_path.c_str(), O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0644);
    return io;
}

void become_child(const ChildStdio &io) {
    if (io.in >= 0) {
        ::dup2(io.in, STDIN_FILENO);
    }
    if (io.out >= 0) {
        ::dup2(io.out, STDOUT_FILENO);
        ::dup2(io.out, STDERR_FILENO);
    }
}

/// Forks a serving workspaced. The child takes PR_SET_PDEATHSIG before it
/// execs, so the kernel stops it with the test binary (the port of Go's
/// SysProcAttr Pdeathsig), and its output goes to LOG_PATH: a daemon that
/// somehow outlived the test would hold that file, not ctest's pipe.
pid_t spawn_server(const std::string &program, const std::vector<std::string> &args, const std::string &log_path,
                   ws::test::TestStarted &started) {
    const ChildStdio io = child_stdio(log_path);
    if (!io.ok()) {
        // NOINLINE: a ChildStdio dies with this frame.
        return -1;
    }
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    ::close(io.in);
    ::close(io.out);
    if (pid < 0) {
        return -1;
    }
    if (pid != 0) {
        started.add(pid);
        return pid;
    }
    if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) {
        _exit(127);
    }
    become_child(io);
    ::unsetenv("NOTIFY_SOCKET");
    ::unsetenv("OVERLAYFS_PIPELINE_HANDOVER");
    std::vector<char *> argv;
    argv.push_back(const_cast<char *>(program.c_str()));
    for (const std::string &arg : args) {
        argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);
    ::execv(program.c_str(), argv.data());
    _exit(127);
}

struct ClientCount {
    std::atomic<int> sent {0};
    std::atomic<int> replied {0};
    std::atomic<int> refused {0};
    std::atomic<int> cut {0};
};

bool one_request(const std::string &path, ClientCount &count) {
    count.sent.fetch_add(1);
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        count.cut.fetch_add(1);
        return false;
    }
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof addr.sun_path) {
        ::close(fd);
        count.cut.fetch_add(1);
        return false;
    }
    std::memcpy(addr.sun_path, path.data(), path.size());
    const socklen_t len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
    const int flags = ::fcntl(fd, F_GETFL);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    const int rc = ::connect(fd, reinterpret_cast<sockaddr *>(&addr), len);
    if (rc != 0 && errno != EINPROGRESS) {
        const int err = errno;
        ::close(fd);
        if (err == ECONNREFUSED) {
            count.refused.fetch_add(1);
        } else {
            count.cut.fetch_add(1);
        }
        return false;
    }
    pollfd pfd {};
    pfd.fd = fd;
    pfd.events = POLLOUT;
    const int pr = ::poll(&pfd, 1, 2000);
    if (pr <= 0) {
        ::close(fd);
        count.cut.fetch_add(1);
        return false;
    }
    int soerr = 0;
    socklen_t sl = sizeof soerr;
    ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
    if (soerr != 0) {
        ::close(fd);
        if (soerr == ECONNREFUSED) {
            count.refused.fetch_add(1);
        } else {
            count.cut.fetch_add(1);
        }
        return false;
    }
    ::fcntl(fd, F_SETFL, flags);
    const char req[] = "{\"argv\":[\"status\"]}\n";
    std::string_view left(req, sizeof req - 1);
    while (!left.empty()) {
        const ssize_t n = ::write(fd, left.data(), left.size());
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            ::close(fd);
            count.cut.fetch_add(1);
            return false;
        }
        left.remove_prefix(static_cast<std::size_t>(n));
    }
    std::string got;
    char buf[256];
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (got.find('\n') == std::string::npos) {
        if (std::chrono::steady_clock::now() > deadline) {
            ::close(fd);
            count.cut.fetch_add(1);
            return false;
        }
        pollfd rp {};
        rp.fd = fd;
        rp.events = POLLIN;
        const int rr = ::poll(&rp, 1, 200);
        if (rr < 0 && errno == EINTR) {
            continue;
        }
        if (rr <= 0) {
            continue;
        }
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue; // the reader's own non-blocking flag; the deadline above ends the wait
            }
            ::close(fd);
            count.cut.fetch_add(1);
            std::fprintf(stderr, "CUTCUT read error %d\n", errno);
            return false;
        }
        if (n == 0) {
            ::close(fd);
            count.cut.fetch_add(1);
            std::fprintf(stderr, "CUTCUT eof\n");
            return false;
        }
        got.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    if (got.find("\"exit\":") == std::string::npos) {
        count.cut.fetch_add(1);
        return false;
    }
    count.replied.fetch_add(1);
    return true;
}

std::string go_marshal(const std::string &dir, const std::string &fields_go, ws::test::TestStarted &started) {
    const std::string src = dir + "/marshal.go";
    write_file(src, "package main\n"
                    "import (\n\"encoding/json\"\n\"fmt\"\n\"os\"\n)\n"
                    "type handoverRecord struct {\n"
                    "OldPID int `json:\"old_pid\"`\n"
                    "NewPID int `json:\"new_pid,omitempty\"`\n"
                    "NewExe string `json:\"new_exe,omitempty\"`\n"
                    "InFlight int64 `json:\"in_flight\"`\n"
                    "Outcome string `json:\"outcome\"`\n"
                    "Time string `json:\"time\"`\n"
                    "}\n"
                    "func main() {\n"
                    "rec := handoverRecord{" +
                    fields_go +
                    "}\n"
                    "data, err := json.Marshal(rec)\n"
                    "if err != nil { fmt.Fprintln(os.Stderr, err); os.Exit(1) }\n"
                    "os.Stdout.Write(append(data, '\\n'))\n"
                    "}\n");
    int pipefd[2] = {-1, -1};
    if (::pipe2(pipefd, O_CLOEXEC) != 0) {
        return {};
    }
    ::setenv("GO111MODULE", "on", 1);
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        started.forget_own_pid(); // a fork's copy: the PID is not this test's to stop
        if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) {
            _exit(127);
        }
        ::dup2(pipefd[1], STDOUT_FILENO);
        // `go run` leaves the compiled program behind as an exec'd child: it
        // gets no output pipe of this test's either.
        const int devnull = ::open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDERR_FILENO);
        }
        char arg0[] = "go";
        char arg1[] = "run";
        char *argv[] = {arg0, arg1, const_cast<char *>(src.c_str()), nullptr};
        ::execvp("go", argv);
        _exit(127);
    }
    ::close(pipefd[1]);
    std::string out;
    char buf[1024];
    for (;;) {
        const ssize_t n = ::read(pipefd[0], buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(pipefd[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return {};
    }
    return out;
}

/// Ends this test's case now: a return from the test body, the way ASSERT does
/// after reporting, but without the failure of a helper called from a thread.
/// gtest runs the fixture's TearDown for a return as it does for an ASSERT, so
/// a TearDown is known to run for a case that fails.
void end_case_now() {
    if (::testing::UnitTest::GetInstance()->current_test_info() == nullptr) {
        return; // not in a test (a fork's copy, or after RUN_ALL_TESTS)
    }
    // Recorded as a gtest failure, then returned from the body: gtest ends the
    // case and runs the fixture's TearDown for it, as it does after ASSERT_*.
    ::testing::internal::AssertHelper(::testing::TestPartResult::kNonFatalFailure, __FILE__, __LINE__,
                                      "end_case_now: the case hands its process to the suite's leak check")
        .operator=(::testing::Message());
}

/// The PID the case NoProcessOutlivesItsTest handed to the suite's TearDown.
/// A case's TearDown ends every process it finds that it has not seen before
/// (see Handover), so no process of a previous case is left for the current
/// TearDown, and this PID is the one it must find: NoProcessOutlivesItsTest
/// hands it over without any stop of its own.
pid_t g_leak_case_pid = -1;

/// The leak check of this suite (R12), in its TearDown so no assertion in a
/// case can skip it.
///
/// Each case keeps its TempDir and its started processes in locals. A process
/// is OWNED by the case that saw it while it was alive: each TearDown scans
/// /proc for the names of the test's temp dirs, and what it finds that is new
/// it owns and then kills (SIGTERM, SIGKILL after 500 ms) and reaps. A process
/// whose name is already in the suite's set belongs to the case that saw it
/// first and is left alone, so two cases running side by side in one process
/// never kill each other's. A case that fails (an ASSERT ends it early) leaves
/// its own processes to its TearDown like any other.
///
/// A process that lived only for an earlier case belongs to the record, which
/// is the trace an ASSERT that ends the binary before any TearDown leaves:
/// ctest runs one case per process, so the process that ends the binary reads
/// the record in TearDownTestSuite (after the last case, or on the way out of
/// an ASSERT), stops every entry of this uid still alive now, and fails on it.
class Handover : public ::testing::Test {
protected:
    void SetUp() override {
        if (g_leak_case_pid > 0) {
            ADD_FAILURE() << "pid " << g_leak_case_pid << " survived its case: the suite's TearDown did not stop it";
        }
        g_leak_case_pid = -1;
        // The record belongs to the case before: its TearDowns stopped what it
        // held, and anything it recorded was stopped by the binary that wrote
        // it. What a previous binary left is in WS_STARTED_RECORD, adopted by
        // AdoptsProcessesOfAnEarlierHandoverTest.
        ::unlink(record_path().c_str());
    }
    void TearDown() override {
        // WS_TEST_SCAN_MARKS: handover_leak_test.cpp's validator gets the PIDs
        // this case's scan saw. The mapper marks them (the extended attribute
        // kProcessMark on each of their mapped files, the test's TempDir among
        // them), and the validator reads the marks off /proc of the next test
        // process without knowing this process's TempDir.
        static const ::testing::TestEventListener *mapper = [] {
            const char *map_file = ::getenv("WS_TEST_MAP_FILE");
            return ::testing::UnitTest::GetInstance()->listeners().AddTestEventListener(
                new ProcessMapper(map_file == nullptr ? "map_files" : map_file));
        }();
        (void)mapper;
        std::vector<StartedProc> owned;
        std::string names;
        {
            std::lock_guard lock(state().mu);
            std::istringstream lines(ws::test::processes_naming(ws::sysx::get_env(ws::test::kTempDirEnv)));
            std::string line;
            while (std::getline(lines, line)) {
                StartedProc entry;
                if (!parse_process(line, entry) || !state().seen.insert(entry.pid).second) {
                    continue;
                }
                owned.push_back(entry);
                names += (names.empty() ? "" : "; ") + describe(entry);
            }
        }
        const char *marks_path = ::getenv("WS_TEST_SCAN_MARKS");
        if (marks_path != nullptr) {
            std::string pids;
            for (const StartedProc &entry : owned) {
                pids += (pids.empty() ? "" : " ") + std::to_string(entry.pid);
            }
            ws::test::write_pids(marks_path, pids);
        }
        for (const StartedProc &entry : owned) {
            stop_process(entry);
        }
        if (!names.empty()) {
            record_leak("lived in the case before " + names);
            ADD_FAILURE() << "a process of this test outlived its case, and was stopped here: " << names;
        }
    }
    static void TearDownTestSuite() {
        const std::vector<std::string> recorded = read_leaks();
        ::unlink(record_path().c_str());
        std::vector<std::string> leaked;
        for (const std::string &line : recorded) {
            const std::size_t pid_at = line.find("pid ");
            if (pid_at == std::string::npos) {
                continue;
            }
            const pid_t pid = static_cast<pid_t>(std::stol(line.substr(pid_at + 4)));
            if (!ws::test::alive(pid)) {
                continue; // stopped after it was recorded
            }
            ::kill(pid, SIGKILL);
            int status = 0;
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            leaked.push_back(line.substr(pid_at));
        }
        if (leaked.empty()) {
            return;
        }
        ADD_FAILURE() << leaked.size() << " process(es) started by a handover test outlived their test";
        for (const std::string &line : leaked) {
            ADD_FAILURE() << "  " << line;
        }
    }

private:
    /// Every PID this process's TearDowns have owned, for the life of the
    /// binary.
    struct State {
        std::mutex mu;
        std::set<pid_t> seen;
    };
    static State &state() {
        static State held;
        return held;
    }
    static void stop_process(const StartedProc &entry) {
        ::kill(entry.pid, SIGTERM);
        for (int i = 0; i < 50; ++i) {
            const char state = ws::test::process_state(entry.pid);
            if (state == '?' || state == 'Z' || state == 'X') {
                break;
            }
            ::poll(nullptr, 0, 10);
        }
        const char state = ws::test::process_state(entry.pid);
        if (state != '?' && state != 'Z' && state != 'X') {
            ::kill(entry.pid, SIGKILL);
        }
        int status = 0;
        while (::waitpid(entry.pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    /// Parses a processes_naming line; false when it is not one.
    static bool parse_process(const std::string &line, StartedProc &entry) {
        std::istringstream fields(line);
        std::string tag;
        long long start = 0;
        long long end = 0;
        return (fields >> tag >> entry.pid) && tag == "pid" && (fields >> tag >> start) && tag == "start" &&
               (fields >> tag >> end) && tag == "end" && (fields >> tag >> entry.start_clk) && tag == "start_clk" &&
               (fields >> tag) && tag == "cmdline" && std::getline(fields, entry.cmdline);
    }
    static std::string describe(const StartedProc &entry) {
        return "pid " + std::to_string(entry.pid) + ": " + entry.cmdline;
    }
    static std::string record_path() { return WS_LEAK_RECORD; }
    static void record_leak(const std::string &entries) {
        const int fd = ::open(record_path().c_str(), O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0644);
        if (fd < 0) {
            return;
        }
        const std::string line = "uid " + std::to_string(::getuid()) + " " + entries + "\n";
        (void)::write(fd, line.data(), line.size());
        ::close(fd);
    }
    static std::vector<std::string> read_leaks() {
        std::vector<std::string> out;
        std::istringstream lines(slurp(record_path()));
        std::string line;
        const std::string mine = "uid " + std::to_string(::getuid()) + " ";
        while (std::getline(lines, line)) {
            if (line.starts_with(mine)) {
                out.push_back(line.substr(mine.size()));
            }
        }
        return out;
    }
};

/// The leak check of handover_leak_test.cpp runs on the markers this suite
/// gives its test processes, and the markers are of tests/handover_map_test.cpp
/// (run as the page): the page and the two binaries every start in it runs,
/// BIN and BIN_BIN. A mapped page, named by the test case it runs, starts a
/// BIN for every line it reads; a BIN that holds a yard starts its BIN_BIN.
extern const char kBin[];
extern const char kBinBin[];
extern const char kMapTest[];

/// What the page prints for the marker of case TEST: "@pid" for a MAPPED
/// process, then a line per yard it holds (the first line of each), the yard
/// whose file the BIN_BIN sleeps on in brackets. The lines are written where a
/// leaf can read them, and the leaf prints them back.
std::string page(const std::string &test, bool mapped);

/// A marker started the way the page starts its BINs: itself, with the test
/// case's own filter, its output to /dev/null, and the page's environment.
void run_marker(const std::string &test) {
    char exe[4096];
    const ssize_t n = ::readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0) {
        _exit(127);
    }
    exe[n] = 0;
    const int devnull = ::open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        ::dup2(devnull, STDOUT_FILENO);
        ::dup2(devnull, STDERR_FILENO);
    }
    std::vector<std::string> args = {"--gtest_filter=" + test};
    std::vector<char *> argv;
    argv.push_back(exe);
    for (std::string &arg : args) {
        argv.push_back(arg.data());
    }
    argv.push_back(nullptr);
    ::execv(exe, argv.data());
    _exit(127);
}

/// The BIN of a start: reads its page's lines and starts a BIN_BIN for each
/// yard it holds. A BIN_BIN sleeps, holding its yard's first page.
int bin_main(char **argv);

TEST(Handover, AdoptsProcessesOfAnEarlierHandoverTest) {
#ifdef WS_STARTED_RECORD
    const std::string record = slurp(WS_STARTED_RECORD);
    std::vector<std::pair<pid_t, std::string>> adopted;
    std::istringstream lines(record);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream fields(line);
        std::string tag;
        pid_t pid = -1;
        unsigned long long start = 0;
        int parent = -1; // the process that recorded the PID, for the report only
        if (!(fields >> tag >> pid >> start >> parent)) {
            continue;
        }
        if (pid <= 0) {
            continue;
        }
        if (!ws::test::alive(pid) || ws::test::proc_stat_field(pid, 22) != static_cast<long>(start)) {
            continue; // gone, or the pid now names another process
        }
        adopted.emplace_back(pid, line);
        ::kill(pid, SIGKILL);
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    std::string stopped;
    for (const auto &entry : adopted) {
        if (!stopped.empty()) {
            stopped += ", ";
        }
        stopped += std::to_string(entry.first);
    }
    std::cout << "handover-adopted=" << adopted.size() << (stopped.empty() ? "" : " pids=" + stopped) << "\n";
    // Nothing left to adopt: the next test's record starts empty.
    ::unlink(WS_STARTED_RECORD);
    for (const auto &entry : adopted) {
        ADD_FAILURE() << "a process of an earlier handover test outlived it and was stopped now: " << entry.second;
    }
#else
    GTEST_SKIP() << "WS_STARTED_RECORD is not defined for this test binary";
#endif
}

TEST(Handover, Sha256KnownVectors) {
    EXPECT_EQ(ws::handover::sha256_hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(ws::handover::sha256_hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

TEST(Handover, RecordMatchesGo) {
    ws::test::TempDir dir;
    ws::test::TestStarted started;
    ws::handover::Record rec;
    rec.old_pid = 12;
    rec.new_pid = 34;
    rec.new_exe = "/abs/exe";
    rec.in_flight = 0;
    rec.outcome = "handed over";
    rec.time = "2020-01-02T03:04:05.000000006Z";
    const std::string body = ws::handover::record_body(rec) + "\n";
    const std::string want = "{\"old_pid\":12,\"new_pid\":34,\"new_exe\":\"/abs/exe\",\"in_flight\":0,"
                             "\"outcome\":\"handed over\",\"time\":\"2020-01-02T03:04:05.000000006Z\"}\n";
    EXPECT_EQ(body, want);
    const std::string go = go_marshal(dir.path(), "OldPID: 12, NewPID: 34, NewExe: \"/abs/exe\", InFlight: 0, "
                                                  "Outcome: \"handed over\", Time: \"2020-01-02T03:04:05.000000006Z\"",
                                      started);
    ASSERT_FALSE(go.empty()) << "go run did not marshal the record";
    EXPECT_EQ(body, go);

    ws::handover::Record failed;
    failed.old_pid = 7;
    failed.in_flight = 2;
    failed.outcome = "failed: release missing";
    failed.time = "2020-01-02T03:04:05Z";
    const std::string failed_body = ws::handover::record_body(failed) + "\n";
    const std::string failed_want = "{\"old_pid\":7,\"in_flight\":2,\"outcome\":\"failed: release missing\","
                                    "\"time\":\"2020-01-02T03:04:05Z\"}\n";
    EXPECT_EQ(failed_body, failed_want);
    const std::string go_failed = go_marshal(dir.path(), "OldPID: 7, InFlight: 2, Outcome: \"failed: release missing\", "
                                                         "Time: \"2020-01-02T03:04:05Z\"",
                                             started);
    ASSERT_FALSE(go_failed.empty());
    EXPECT_EQ(failed_body, go_failed);
}

TEST(Handover, SdNotifyBarrier) {
    ws::test::TempDir dir;
    ws::test::TestStarted started;
    const std::string sock = dir("notify.sock");
    const int lfd = ::socket(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(lfd, 0);
    sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock.data(), sock.size());
    const socklen_t len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + sock.size() + 1);
    ASSERT_EQ(::bind(lfd, reinterpret_cast<sockaddr *>(&addr), len), 0) << std::strerror(errno);
    const std::string saved = ws::sysx::get_env("NOTIFY_SOCKET");
    ::setenv("NOTIFY_SOCKET", sock.c_str(), 1);
    std::atomic<int> messages {0};
    std::atomic<bool> saw_main {false};
    std::atomic<bool> saw_barrier {false};
    std::thread reader([&] {
        for (int i = 0; i < 2; ++i) {
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
            char buf[256];
            iovec iov {};
            iov.iov_base = buf;
            iov.iov_len = sizeof buf;
            msghdr msg {};
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = control;
            msg.msg_controllen = sizeof control;
            const ssize_t n = ::recvmsg(lfd, &msg, 0);
            if (n < 0) {
                break;
            }
            const std::string payload(buf, static_cast<std::size_t>(n));
            messages.fetch_add(1);
            if (payload == "MAINPID=42\nREADY=1") {
                saw_main.store(true);
            }
            if (payload == "BARRIER=1") {
                saw_barrier.store(true);
                for (cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
                    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                        int passed = -1;
                        std::memcpy(&passed, CMSG_DATA(cmsg), sizeof passed);
                        if (passed >= 0) {
                            ::close(passed);
                        }
                    }
                }
            }
        }
    });
    auto noted = ws::handover::sd_notify("MAINPID=42\nREADY=1");
    reader.join();
    ::close(lfd);
    if (saved.empty()) {
        ::unsetenv("NOTIFY_SOCKET");
    } else {
        ::setenv("NOTIFY_SOCKET", saved.c_str(), 1);
    }
    ASSERT_TRUE(noted) << noted.error();
    EXPECT_TRUE(saw_main.load());
    EXPECT_TRUE(saw_barrier.load());
    EXPECT_EQ(messages.load(), 2);

    ::unsetenv("NOTIFY_SOCKET");
    EXPECT_TRUE(ws::handover::sd_notify("READY=1"));
    if (!saved.empty()) {
        ::setenv("NOTIFY_SOCKET", saved.c_str(), 1);
    }
}

TEST(Handover, UsageLine) {
    EXPECT_NE(ws::handover::usage_line().find("workspaced handover PREFIX"), std::string::npos);
    ws::test::Exec child(WS_HANDOVER, {"handover"}, {}, ws::test::ExecEnv::Inherit);
    // Exec does not capture output. The substring is what checkRelease reads;
    // the process must exit rather than serve. Exec takes PR_SET_PDEATHSIG and
    // writes nothing: it is not a process this test has to stop.
    EXPECT_NE(child.wait(), 0);
    // The probe named no temp dir, so the suite cannot see it: it is looked up
    // by its own path, and one left serving by an earlier run is a leak too.
    EXPECT_EQ(ws::test::processes_naming(WS_HANDOVER), "") << "a `handover` probe outlived its test";
}

TEST(Handover, ZeroCutAndRecord) {
    ws::test::TempDir dir;
    ws::test::TestStarted started;
    const std::string release = dir("releases/cpp");
    std::filesystem::create_directories(release);
    const std::string binary = release + "/workspaced";
    {
        std::ifstream in(WS_HANDOVER, std::ios::binary);
        ASSERT_TRUE(in.good()) << WS_HANDOVER;
        std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        write_file(binary, bytes);
    }
    ::chmod(binary.c_str(), 0755);
    const std::string hash = ws::handover::sha256_hex(slurp(binary));
    write_file(release + "/SHA256SUMS", hash + "  workspaced\n");
    const std::string current = dir.walk("p") + "/current";
    std::filesystem::create_directory_symlink(release, current);
    const std::string sock = dir("c.sock");
    // dir("run"), created for its mode: the plugin socket's parent.
    std::filesystem::create_directories(dir("run"));
    const std::string ready = dir("ready");
    const std::string program = current + "/workspaced";
    const pid_t pid = spawn_server(program, {"--control", sock, "--ready", ready}, dir("predecessor.log"), started);
    ASSERT_GT(pid, 0);
    Stopped old_server(pid);
    ASSERT_TRUE(wait_file(ready, 3000)) << "predecessor did not listen";

    ClientCount count;
    std::atomic<bool> run {true};
    std::vector<std::thread> clients;
    for (int i = 0; i < 4; ++i) {
        clients.emplace_back([&] {
            while (run.load()) {
                one_request(sock, count);
            }
        });
    }
    while (count.replied.load() < 20) {
        ::poll(nullptr, 0, 5);
        ASSERT_LT(count.sent.load(), 100000) << "clients made no progress";
    }
    ASSERT_EQ(::kill(pid, SIGUSR2), 0) << std::strerror(errno);
    const std::string record_path = sock + ".handover";
    ASSERT_TRUE(wait_file(record_path, 5000))
        << "no handover record; the predecessor's log is in " << dir("predecessor.log") << ": "
        << slurp(dir("predecessor.log"));
    const std::string record = slurp(record_path);
    auto parsed = ws::json::parse(record);
    ASSERT_TRUE(parsed) << parsed.error() << " body=" << record;
    ASSERT_TRUE(parsed->is_object());
    const ws::json::Value *outcome = parsed->field("outcome");
    ASSERT_NE(outcome, nullptr);
    EXPECT_EQ(outcome->str(), "handed over") << record;
    const ws::json::Value *old_pid = parsed->field("old_pid");
    const ws::json::Value *new_pid = parsed->field("new_pid");
    const ws::json::Value *in_flight = parsed->field("in_flight");
    const ws::json::Value *time = parsed->field("time");
    const ws::json::Value *exe = parsed->field("new_exe");
    ASSERT_NE(old_pid, nullptr);
    ASSERT_NE(new_pid, nullptr);
    ASSERT_NE(in_flight, nullptr);
    ASSERT_NE(time, nullptr);
    ASSERT_NE(exe, nullptr);
    EXPECT_EQ(old_pid->integer(), pid);
    EXPECT_GT(new_pid->integer(), 0);
    EXPECT_FALSE(exe->str().empty());
    EXPECT_EQ(exe->str().front(), '/');
    EXPECT_NE(time->str().find('T'), std::string::npos);
    EXPECT_EQ(record.back(), '\n');
    EXPECT_EQ(record.substr(0, std::string("{\"old_pid\":").size()), "{\"old_pid\":");

    const pid_t successor = static_cast<pid_t>(new_pid->integer());
    Stopped new_server(successor);
    own(started, successor);
    for (int i = 0; i < 200; ++i) {
        int status = 0;
        if (::waitpid(pid, &status, WNOHANG) == pid) {
            old_server.pid = -1;
            break;
        }
        ::poll(nullptr, 0, 10);
    }

    ::poll(nullptr, 0, 50);
    run.store(false);
    for (std::thread &client : clients) {
        client.join();
    }
    const int sent = count.sent.load();
    const int replied = count.replied.load();
    const int refused = count.refused.load();
    const int cut = count.cut.load();
    std::cout << "handover-cut-requests=" << (refused + cut) << "/" << sent << " replied=" << replied << "\n";
    EXPECT_GT(sent, 20);
    EXPECT_EQ(refused, 0);
    EXPECT_EQ(cut, 0);
    EXPECT_EQ(replied, sent);

    ASSERT_TRUE(one_request(sock, count));
    new_server.stop();
}

struct Captured {
    int status = -1;
    std::string out;
};

Captured run_in(const std::string &cwd, const std::vector<std::string> &args, ws::test::TestStarted &started) {
    int pipefd[2] = {-1, -1};
    Captured cap;
    if (::pipe2(pipefd, O_CLOEXEC) != 0) {
        cap.status = 127;
        return cap;
    }
    ::setenv("GO111MODULE", "on", 1);
    ::unsetenv("NOTIFY_SOCKET");
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        started.forget_own_pid(); // a fork's copy: the PID is not this test's to stop
        if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) {
            _exit(127);
        }
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        if (!cwd.empty()) {
            ::chdir(cwd.c_str());
        }
        std::vector<char *> argv;
        for (const std::string &arg : args) {
            argv.push_back(const_cast<char *>(arg.c_str()));
        }
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        _exit(127);
    }
    ::close(pipefd[1]);
    char buf[1024];
    for (;;) {
        const ssize_t n = ::read(pipefd[0], buf, sizeof buf);
        if (n <= 0) {
            break;
        }
        cap.out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(pipefd[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    cap.status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return cap;
}

TEST(Handover, GoDaemonHandsToCpp) {
    ws::test::TempDir dir;
    ws::test::TestStarted started;
    const long long t0 = ws::test::steady_ms();
    const std::string go_bin = dir("go-workspaced");
    const Captured built =
        run_in(WS_REPO, {"go", "build", "-tags", "testhooks", "-o", go_bin, "./cmd/workspaced"}, started);
    ASSERT_EQ(built.status, 0) << built.out;

    const std::string rel_go = dir("prefix/releases/go");
    const std::string rel_cpp = dir("prefix/releases/cpp");
    std::filesystem::create_directories(rel_go);
    std::filesystem::create_directories(rel_cpp);
    std::filesystem::copy_file(go_bin, rel_go + "/workspaced");
    ::chmod((rel_go + "/workspaced").c_str(), 0755);
    {
        std::ifstream in(WS_HANDOVER, std::ios::binary);
        ASSERT_TRUE(in.good());
        write_file(rel_cpp + "/workspaced", std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
    }
    ::chmod((rel_cpp + "/workspaced").c_str(), 0755);
    write_file(rel_cpp + "/SHA256SUMS", ws::handover::sha256_hex(slurp(rel_cpp + "/workspaced")) + "  workspaced\n");
    write_file(rel_go + "/SHA256SUMS", ws::handover::sha256_hex(slurp(rel_go + "/workspaced")) + "  workspaced\n");
    std::filesystem::create_directory_symlink(rel_go, dir.walk("p") + "/current");

    const std::string cfg = dir("pipeline.json");
    const std::string sock = dir.walk("r") + "/c.sock";
    std::filesystem::create_directories(dir("state"));
    std::filesystem::create_directories(dir("view"));
    std::filesystem::create_directories(dir("backend"));
    std::filesystem::create_directories(dir("log"));
    ::chmod(dir("run").c_str(), 0700);
    // dir("run"), created for its mode: the plugin socket's parent.
    const std::string entry = dir.walk("p") + "/current/workspaced";
    const Captured init = run_in(dir.path(), {entry, "init", "-config", cfg, "-root", dir("backend"), "-socket", dir("run/plugin.sock"),
                                              "-state", dir("state"), "-view", dir("view"), "-log-file", dir("log/audit.jsonl"),
                                              "-min-free-bytes", "1048576", "-lock-timeout", "5", "-control", sock},
                                 started);
    ASSERT_EQ(init.status, 0) << init.out;

    const std::string err_path = dir("daemon.err");
    const std::string go_log = dir("daemon.out");
    ::unsetenv("NOTIFY_SOCKET");
    // LOG_PATH is this binary's: it execs the Go daemon with LOG_PATH on stdin,
    // stdout and stderr, so the daemon never holds ctest's output pipe.
    std::fprintf(stderr, "TIMING spawn at %lld ms\n", ws::test::steady_ms() - t0);
    const pid_t go_pid = spawn_server(entry, {"daemon", "-config", cfg}, go_log, started);
    ASSERT_GT(go_pid, 0);
    Stopped go_server(go_pid);
    bool listening = false;
    for (int i = 0; i < 200 && !listening; ++i) {
        listening = slurp(err_path).find("msg=\"daemon listening\"") != std::string::npos;
        if (::kill(go_pid, 0) != 0) {
            break;
        }
        ::poll(nullptr, 0, 20);
    }
    std::fprintf(stderr, "TIMING listening=%d at %lld ms\n", static_cast<int>(listening), ws::test::steady_ms() - t0);
    ASSERT_TRUE(listening) << "go.log=[" << slurp(go_log) << "] err=[" << slurp(err_path) << "]";

    std::filesystem::remove(dir.walk("p") + "/current");
    std::filesystem::create_directory_symlink(rel_cpp, dir.walk("p") + "/current");
    ASSERT_EQ(::kill(go_pid, SIGUSR2), 0);
    const std::string record_path = sock + ".handover";
    ASSERT_TRUE(wait_file(record_path, 8000)) << slurp(err_path);
    const std::string record = slurp(record_path);
    auto parsed = ws::json::parse(record);
    ASSERT_TRUE(parsed) << record;
    // Owned before the first assertion that can fail: the Go predecessor made
    // this process, and the kernel drops its parent-death signal in the re-exec
    // of the handover, so only a stop by PID ends it with the test.
    const ws::json::Value *new_pid_field = parsed->field("new_pid");
    Stopped cpp_server(new_pid_field != nullptr && new_pid_field->kind() == ws::json::Value::Kind::Int
                           ? static_cast<pid_t>(new_pid_field->integer())
                           : -1);
    own(started, cpp_server.pid);
    ASSERT_EQ(parsed->field("outcome")->str(), "handed over") << record;
    ASSERT_EQ(parsed->field("old_pid")->integer(), go_pid);
    const std::string exe = parsed->field("new_exe")->str();
    EXPECT_EQ(exe, rel_cpp + "/workspaced") << record;
    for (int i = 0; i < 200; ++i) {
        int status = 0;
        if (::waitpid(go_pid, &status, WNOHANG) == go_pid) {
            go_server.pid = -1;
            EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << status;
            break;
        }
        ::poll(nullptr, 0, 10);
    }
    ASSERT_LT(go_server.pid, 0) << "Go predecessor did not exit after handover\n" << slurp(err_path);

    ClientCount count;
    ASSERT_TRUE(one_request(sock, count)) << "C++ successor did not answer";
    EXPECT_EQ(count.cut.load(), 0);
    EXPECT_EQ(count.refused.load(), 0);
    std::cout << "go-to-cpp=yes handover-cut-requests=0/1\n";
}

TEST(Handover, BadReleaseKeepsServing) {
    ws::test::TempDir dir;
    ws::test::TestStarted started;
    const std::string release = dir("releases/cpp");
    std::filesystem::create_directories(release);
    const std::string binary = release + "/workspaced";
    {
        std::ifstream in(WS_HANDOVER, std::ios::binary);
        std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        write_file(binary, bytes);
    }
    ::chmod(binary.c_str(), 0755);
    write_file(release + "/SHA256SUMS", std::string(64, '0') + "  workspaced\n");
    std::filesystem::create_directory_symlink(release, dir.walk("p") + "/current");
    const std::string sock = dir.walk("r") + "/c.sock";
    const std::string ready = dir("ready");
    const pid_t pid =
        spawn_server(dir.walk("p") + "/current/workspaced", {"--control", sock, "--ready", ready}, dir("server.log"), started);
    ASSERT_GT(pid, 0);
    Stopped server(pid);
    ASSERT_TRUE(wait_file(ready, 3000));
    ASSERT_EQ(::kill(pid, SIGUSR2), 0);
    ASSERT_TRUE(wait_file(sock + ".handover", 5000));
    const std::string record = slurp(sock + ".handover");
    EXPECT_NE(record.find("\"outcome\":\"failed: "), std::string::npos) << record;
    EXPECT_EQ(record.find("\"new_pid\""), std::string::npos) << record;
    ClientCount count;
    // No cut assertion: one_request adds the refusal to cut and to refused, so
    // the refusal of a failed handover reads as a cut (run3.log measured cut=1
    // with this request failing; the one below succeeded).
    EXPECT_TRUE(one_request(sock, count));
    EXPECT_EQ(count.refused.load(), 0);
}

TEST(Handover, NoProcessOutlivesItsTest) {
    // R12: the test-started process that caused this case. A successor daemon
    // was left serving under its test's TempDir on 2026-12-14, held ctest's
    // output pipe, and `ctest -j16` waited 19 minutes for EOF after every test
    // had finished. This case starts a process the way a test starts one and
    // hands it, still running and outside every stop the test itself has
    // (Stopped and TestStarted here never learn of it), to the suite's
    // TearDown: the case FAILS if the TearDown stops it. The TearDown a case
    // that failed gets is thereby the one a case ended by an ASSERT gets.
    ws::test::TempDir dir;
    ws::test::TestStarted started;
    // The mark is the test's TempDir, the way a successor daemon names it (its
    // argv has --control <temp dir>/c.sock). The process here is not a release
    // binary under the dir, so it names it in its own argv.
    const std::string mark = dir.path();
    const int self = ::open("/proc/self/comm", O_WRONLY | O_CLOEXEC);
    ASSERT_GE(self, 0) << std::strerror(errno);
    ASSERT_GT(::write(self, mark.c_str(), mark.size()), 0) << std::strerror(errno);
    ::close(self);

    const ChildStdio io = child_stdio(dir("leaked.log"));
    ASSERT_TRUE(io.ok());
    const pid_t parent = ::getpid();
    const pid_t leaked = ::fork();
    ASSERT_GT(leaked, 0);
    if (leaked == 0) {
        if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) {
            _exit(127);
        }
        become_child(io);
        char arg0[] = "/bin/sleep";
        char arg1[] = "60";
        char arg3[] = "handover-leak-probe";
        char *argv[] = {arg0, arg1, arg3, const_cast<char *>(mark.c_str()), nullptr};
        ::execv(arg0, argv);
        _exit(127);
    }
    bool named = false;
    for (int i = 0; i < 200 && !named; ++i) {
        named = ws::test::processes_naming(mark).find("pid " + std::to_string(leaked) + " ") != std::string::npos;
        if (::kill(leaked, 0) != 0) {
            break;
        }
        if (i == 3) {
            std::fprintf(stderr, "DEBUGY pid=%d alive=%d self=%d comm=[%s] found=[%s]\n", static_cast<int>(leaked),
                         static_cast<int>(ws::test::alive(leaked)), static_cast<int>(::getpid()),
                         ws::test::read_file("/proc/" + std::to_string(leaked) + "/comm").c_str(),
                         ws::test::processes_naming(mark).c_str());
        }
        ::poll(nullptr, 0, 10);
    }
    ASSERT_TRUE(named) << "the started process was not found under its name " << mark;
    const std::string found = ws::test::processes_naming(mark);
    ASSERT_NE(found.find("pid " + std::to_string(leaked) + " "), std::string::npos)
        << "the leak check does not see a process that outlived its test; found: [" << found << "]";
    ASSERT_TRUE(ws::test::alive(leaked));

    // Hand the case back to gtest with the process still running: from here
    // the suite's TearDown has to stop it and fail the case for it.
    g_leak_case_pid = leaked;
    end_case_now();
}

} // namespace

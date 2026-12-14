// SPDX-License-Identifier: GPL-2.0-or-later
//
// The sweep command's output against the values Go on this host produced: the
// state format record and the config loader. Every "want" below is Go's own
// record as the recorder left it, with only the volatile values folded
// (time=<time>, invocation=<invocation>, pid=<pid>) and, for the state format,
// the release stamp: Go's sentence names the binary's release, this build's
// names WS_RELEASE_COMMIT, and the case checks that a release is named there.
//
// Where the records come from:
//   - the state format rows, /home/marcusmae/scratch/wst/w8ar/probe/s10.log
//     (s10.py: Go's own workspaced, the operator's form, no request named);
//   - the loader's rows, /home/marcusmae/scratch/wst/w8a5/goprobe/rows.log
//     and rows.py, which ran each row of ConfigRefusalsAreGoS's table through
//     Go's workspaced both as the operator's own call and at the top of a
//     daemon request ($BUILD_SNAPSHOTTER_REQUEST=0123456789ab). The two forms
//     differ: a refusal made before setupLogging (a flag, a config) writes no
//     id line, and its record carries no op/request/invocation/pid, in both
//     forms -- the rows below are the request form, which is the one the
//     request child reproduces;
//   - the number and syntax rows, /home/marcusmae/scratch/wst/w8a5/goprobe/
//     f1.log (f1_types.py: Go's own workspaced, the operator's form);
//   - the array-element row, /home/marcusmae/scratch/wst/w8ar/probe/
//     compare2.log (a request-form run of Go's workspaced).
//
// The recorder folded its own Go lines with fold() below; this test folds the
// child's lines with the same function, so a record is compared with Go's
// bytes and not with this build's.

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "support.hpp"

#ifndef WS_CONTROL
#error "WS_CONTROL: the path of the wscore_control binary, for its request child"
#endif
#ifndef WS_RELEASE_COMMIT
#error "WS_RELEASE_COMMIT: the release this build names (cpp/CMakeLists.txt)"
#endif

namespace {

struct ChildResult {
    int code = -1;
    std::string out;
    std::string err;
};

// The request variable of a child at the top of a daemon request: the daemon
// sets $BUILD_SNAPSHOTTER_REQUEST and passes it down (ops.go:88-89).
constexpr const char *kRequest = "0123456789ab";

// The request child: `<control> --request-stub sweep ...` with $BUILD_SNAPSHOTTER_
// REQUEST set as the daemon sets it (empty: none, the operator's own call).
// Every BUILD_SNAPSHOTTER_* variable this process holds is cleared first, so
// the test runner's own request context never reaches the child.
ChildResult request_child(const std::vector<std::string> &argv, const std::string &request = kRequest) {
    ChildResult run;
    ws::test::TempDir dir;
    const std::string out_path = dir("stdout");
    const std::string err_path = dir("stderr");
    const int out = ::open(out_path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    const int err = ::open(err_path.c_str(), O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600);
    const pid_t parent = ::getpid();
    const pid_t pid = ::fork();
    if (pid == 0) {
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() != parent) {
            ::_exit(127);
        }
        ::dup2(out, STDOUT_FILENO);
        ::dup2(err, STDERR_FILENO);
        ::clearenv();
        ::setenv("PATH", "/usr/bin:/bin", 1);
        if (!request.empty()) {
            ::setenv("BUILD_SNAPSHOTTER_REQUEST", request.c_str(), 1);
        }
        std::vector<char *> argv_p;
        argv_p.push_back(const_cast<char *>(WS_CONTROL));
        argv_p.push_back(const_cast<char *>("--request-stub"));
        for (const std::string &a : argv) {
            argv_p.push_back(const_cast<char *>(a.c_str()));
        }
        argv_p.push_back(nullptr);
        ::execv(WS_CONTROL, argv_p.data());
        ::_exit(127);
    }
    int status = 0;
    ::waitpid(pid, &status, 0);
    ::close(out);
    ::close(err);
    run.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    run.out = ws::test::read_file(out_path);
    run.err = ws::test::read_file(err_path);
    return run;
}

// One line with its volatile values folded, as the recorders folded their own
// Go lines: the record's time= token to time=<time>, invocation= to
// <invocation>, pid= to <pid>. Everything else stays the bytes written.
std::string fold(std::string line) {
    const auto fold_token = [&line](const std::string &key, const std::string &to) {
        for (std::size_t k = line.find(key); k != std::string::npos; k = line.find(key, k + to.size())) {
            const std::size_t stop = line.find(' ', k);
            line.replace(k, (stop == std::string::npos ? line.size() : stop) - k, to);
        }
    };
    fold_token("time=", "time=<time>");
    fold_token("invocation=", "invocation=<invocation>");
    fold_token("pid=", "pid=<pid>");
    return line;
}

// The RECORDS of stderr, folded: the slog lines. The id line
// `workspaced: request <id> (explain: ...)` is not a record, and these cases
// are refusals written before it (none is among them, which the count
// checks).
std::vector<std::string> records_of(const std::string &stderr) {
    std::vector<std::string> out;
    for (std::size_t at = 0; at < stderr.size();) {
        const std::size_t nl = stderr.find('\n', at);
        const std::size_t end = nl == std::string::npos ? stderr.size() : nl;
        std::string line = fold(stderr.substr(at, end - at));
        at = end + 1;
        if (line.starts_with("time=<time> level=")) {
            out.push_back(std::move(line));
        }
    }
    return out;
}

// The ONE record of stderr (every expected output here is one slog record);
// MORE than one, or none, is the child's whole stderr, so the failure shows
// what it wrote.
std::string the_record(const std::string &stderr) {
    std::vector<std::string> found = records_of(stderr);
    return found.size() == 1 ? found[0] : stderr;
}

// Writes the record's bytes to the format file of a fresh state, a Go-valid
// config beside it (the keys validate requires), and runs the command over it
// at the top of a daemon request, as the daemon's `sweep -config` does.
// The record's BYTES as WORDS: each a byte in decimal, so a caller writes
// exactly the bytes Go was given ("{[50, 0, 50]," is "2", NUL, "2").
void RunOne(const std::array<int, 40> &words, std::size_t length, int &code, std::string &out, std::string &err) {
    ws::test::TempDir dir;
    std::filesystem::create_directories(dir("state"));
    {
        std::ofstream file(dir("state/format_version"), std::ios::binary | std::ios::trunc);
        for (std::size_t i = 0; i < length; ++i) {
            file.put(static_cast<char>(words[i]));
        }
        file.close();
    }
    const std::string root = dir.path();
    const std::string config = dir("config.json");
    {
        std::ofstream file(config, std::ios::binary | std::ios::trunc);
        file << "{\"root\":\"" << root << "/root\",\"socket\":\"" << root << "/s/plugin.sock\",\"state\":\"" << root
             << "/state\",\"view\":\"" << root << "/view\",\"log_file\":\"" << root << "/audit.jsonl\",\"projects\":\""
             << root << "/projects\",\"project_paths\":[\"" << root << "/src\"],\"control\":\"" << root
             << "/s/control.sock\",\"lock_timeout_seconds\":600,\"sweep_timeout_seconds\":60,\"log_max_bytes\":4096,"
             << "\"log_keep\":1,\"checkpoint_depth\":2,\"user_quota\":\"off\",\"maintenance_every\":1,"
             << "\"publication_wait_seconds\":1,\"max_clients\":1,\"reap_interval_seconds\":1,"
             << "\"request_timeout_seconds\":5,\"cleanup_timeout_seconds\":2}\n";
    }
    const ChildResult run = request_child({"sweep", "-config", config});
    code = run.code;
    out = run.out;
    err = run.err;
}

std::string wanted(const char *message) {
    std::string want = message;
    if (const std::size_t at = want.find("RELEASE"); at != std::string::npos) {
        want.replace(at, 7, WS_RELEASE_COMMIT);
    }
    return want;
}

// A record's bytes: a fixed-size array, so the cases below can be static.
struct FormatCase {
    std::array<int, 40> record; // the bytes, the unused tail 0
    std::size_t length;
    int code;
    const char *message;
};

// Every case: the record's bytes are written, the command run, and Go's
// answer (with this build's release) compared to what it printed.
void RunCases(const FormatCase *cases, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        const FormatCase &c = cases[i];
        int code = -1;
        std::string out;
        std::string err;
        RunOne(c.record, c.length, code, out, err);
        EXPECT_EQ(code, c.code) << "record " << i << ": " << err;
        EXPECT_EQ(the_record(err), wanted(c.message)) << "record " << i;
        EXPECT_TRUE(out.empty()) << "record " << i << ": " << out;
    }
}

} // namespace

// The state format record (identity.go:74-113): a record that is not a
// positive number, or one this release does not read, is a refusal (exit 75)
// with Go's sentence, naming the trimmed record as strconv.Quote writes it.
// The trim is strings.TrimSpace's set (the ASCII six, U+0085, U+00A0 and the
// White_Space ranges); the quote is strconv's table, not encoding/json's
// (U+007F is \\x7f, an invalid byte \\xff, U+2028 \\u2028). Each row's record
// is its bytes in decimal, and its message is Go's own answer on this host
// (w8ar probe s10.py, s10.log: Go built from this tree).
//
// Measured again at the top of a daemon request (w8ar probe compare2.log,
// statefmt-2/-garbage/-future/-zero/-negative): the record is the same one,
// with op=sweep, request=, invocation= and pid= attached -- the check comes
// after setupLogging -- so the rows below carry them.
TEST(ControlSweepGoValues, StateFormatRefusalsAreGoS) {
    static const FormatCase kCases[] = {
        {{50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         1, 75, "time=<time> level=ERROR msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{103, 97, 114, 98, 97, 103, 101, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         7, 75, "time=<time> level=ERROR msg=\"state format \\\"garbage\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"garbage\\\"\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{48, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         1, 75, "time=<time> level=ERROR msg=\"state format \\\"0\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"0\\\"\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{45, 49, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         2, 75, "time=<time> level=ERROR msg=\"state format \\\"-1\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"-1\\\"\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{43, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         2, 75, "time=<time> level=ERROR msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{48, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         2, 75, "time=<time> level=ERROR msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{32, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         1, 75, "time=<time> level=ERROR msg=\"state format \\\"\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"\\\"\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{50, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         2, 75, "time=<time> level=ERROR msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{9, 50, 13, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         4, 75, "time=<time> level=ERROR msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{10, 32, 50, 32, 9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         5, 75, "time=<time> level=ERROR msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{194, 160, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         3, 75, "time=<time> level=ERROR msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{194, 133, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         3, 75, "time=<time> level=ERROR msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{226, 128, 131, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         4, 75, "time=<time> level=ERROR msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{226, 128, 168, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         4, 75, "time=<time> level=ERROR msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{50, 227, 128, 128, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         4, 75, "time=<time> level=ERROR msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{11, 50, 12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         3, 75, "time=<time> level=ERROR msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         20, 75, "time=<time> level=ERROR msg=\"state format \\\"99999999999999999999\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"99999999999999999999\\\"\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{50, 32, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         3, 75, "time=<time> level=ERROR msg=\"state format \\\"2 2\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"2 2\\\"\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{49, 101, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         3, 75, "time=<time> level=ERROR msg=\"state format \\\"1e2\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"1e2\\\"\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{48, 120, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         3, 75, "time=<time> level=ERROR msg=\"state format \\\"0x2\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"0x2\\\"\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{194, 133, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         2, 75, "time=<time> level=ERROR msg=\"state format \\\"\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"\\\"\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        // The scanner's quote is %q of a rune: single quotes. The rows below
        // are Go's answer to these bytes (s10.log, del-2 and ff-2).
        {{127, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         2, 75, "time=<time> level=ERROR msg=\"state format \\\"\\\\x7f2\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"\\\\x7f2\\\"\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
        {{255, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         2, 75, "time=<time> level=ERROR msg=\"state format \\\"\\\\xff2\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"\\\\xff2\\\"\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=75"},
    };
    RunCases(kCases, sizeof kCases / sizeof kCases[0]);
}

// The config loader's refusals (config.go:262-417): exit 1, as parseConfig's
// errors are, and Go's sentence with its rules joined in Go's order. Each row
// is a case measured with the w8a5 probe on this host (rows.py, run against
// Go's own workspaced; rows.log holds the records): a Go-valid baseline config
// (the keys validate requires, under <dir>) with SET applied, KEYS removed
// from it, APPENDED written after its last member, or -- SET "{}" with no
// KEYS -- nothing at all. "<D>" in a value and in a message is the case's
// directory. Statuses, records and the one stdout are Go's own output at the
// top of a daemon request ($BUILD_SNAPSHOTTER_REQUEST, the form this test
// runs): a config refusal is made before setupLogging, so no id line precedes
// it and the record has no op, request, invocation or pid.
//
// The typed-number rows below (negative and the uint64 maximum, a fraction,
// an exponent, a magnitude past the type) are Go's f1_types.py rows, the
// operator's form; the loader's refusal is the same in either form (f1_types
// ran the operator's, rows.py both and found the forms equal).
TEST(ControlSweepGoValues, ConfigRefusalsAreGoS) {
    struct Case {
        const char *name;
        const char *set;
        std::vector<const char *> keys;
        int code;
        const char *message;
        // Members written after the baseline's last one, no '}' closed
        // (a key twice, judged as encoding/json decodes it): nullptr when none.
        const char *appended;
        // The command's stdout as Go prints it: "" for every loader refusal
        // (Go refuses before any result line), and the result line for a
        // config the loader takes.
        const char *out = "";
    };
    static const Case kCases[] = {
        {"unknown-field", "{\"no_such_key\":1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: unknown field \\\"no_such_key\\\"\" component=workspaced exit=1", nullptr},
        {"string-for-number", "{\"lock_timeout_seconds\":\"600\"}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal string into Go struct field Config.lock_timeout_seconds of type int\" component=workspaced exit=1", nullptr},
        {"bool-for-number", "{\"log_keep\":true}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal bool into Go struct field Config.log_keep of type int\" component=workspaced exit=1", nullptr},
        {"number-for-string", "{\"root\":7}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number into Go struct field Config.root of type string\" component=workspaced exit=1", nullptr},
        {"list-for-string", "{\"root\":[\"x\"]}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal array into Go struct field Config.root of type string\" component=workspaced exit=1", nullptr},
        {"object-for-string", "{\"view\":{\"x\":1}}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal object into Go struct field Config.view of type string\" component=workspaced exit=1", nullptr},
        {"null-for-string", "{\"socket\":null}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: socket must be an absolute canonical path other than /, got \\\"\\\"\" component=workspaced exit=1", nullptr},
        {"string-for-list", "{\"project_paths\":\"src\"}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal string into Go struct field Config.project_paths of type []string\" component=workspaced exit=1", nullptr},
        {"number-for-list", "{\"protect\":5}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number into Go struct field Config.protect of type []string\" component=workspaced exit=1", nullptr},
        {"number-in-list", "{\"protect\":[5]}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number into Config.protect.0 of type string\" component=workspaced exit=1", nullptr},
        // An array inside the string list: the element's refusal names the
        // element and the type, not the struct (w8ar compare2.py,
        // cfg-nested-array).
        {"array-in-list", "{\"protect\":[[\"inner\"]]}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal array into Config.protect.0 of type string\" component=workspaced exit=1", nullptr},
        {"control-relative", "{\"control\":\"control.sock\"}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: control must be an absolute canonical path other than /, got \\\"control.sock\\\"\" component=workspaced exit=1", nullptr},
        {"control-root", "{\"control\":\"/\"}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: control must be an absolute canonical path other than /, got \\\"/\\\"\" component=workspaced exit=1", nullptr},
        {"projects-relative", "{\"projects\":\"relative-projects\"}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: projects must be absolute or empty, got \\\"relative-projects\\\"\" component=workspaced exit=1", nullptr},
        {"projects-inside-root", "{\"projects\":\"<D>/root/projects\"}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: projects \\\"<D>/root/projects\\\" must not be inside or equal to root \\\"<D>/root\\\"\" component=workspaced exit=1", nullptr},
        {"state-inside-root", "{\"state\":\"<D>/root/state\"}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: state \\\"<D>/root/state\\\" must not be inside or equal to root \\\"<D>/root\\\"\" component=workspaced exit=1", nullptr},
        {"view-equals-root", "{\"view\":\"<D>/root\"}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: root \\\"<D>/root\\\" must not be inside or equal to view \\\"<D>/root\\\"; view \\\"<D>/root\\\" must not be inside or equal to root \\\"<D>/root\\\"\" component=workspaced exit=1", nullptr},
        {"socket-inside-state", "{\"socket\":\"<D>/state/plugin.sock\"}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: socket \\\"<D>/state/plugin.sock\\\" must not be inside or equal to state \\\"<D>/state\\\"\" component=workspaced exit=1", nullptr},
        {"log-file-inside-view", "{\"log_file\":\"<D>/view/audit.jsonl\"}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: log_file \\\"<D>/view/audit.jsonl\\\" must not be inside or equal to view \\\"<D>/view\\\"\" component=workspaced exit=1", nullptr},
        {"control-inside-projects", "{\"control\":\"<D>/projects/control.sock\"}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: control \\\"<D>/projects/control.sock\\\" must not be inside or equal to projects \\\"<D>/projects\\\"\" component=workspaced exit=1", nullptr},
        {"log-max-low", "{\"log_max_bytes\":4095}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: log_max_bytes must be at least 4096\" component=workspaced exit=1", nullptr},
        {"log-keep-zero", "{\"log_keep\":0}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: log_keep must be at least 1\" component=workspaced exit=1", nullptr},
        {"checkpoint-depth-one", "{\"checkpoint_depth\":1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: checkpoint_depth must be at least 2\" component=workspaced exit=1", nullptr},
        {"user-quota-maybe", "{\"user_quota\":\"maybe\"}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: user_quota must be auto, required or off, got \\\"maybe\\\"\" component=workspaced exit=1", nullptr},
        {"maintenance-every-zero", "{\"maintenance_every\":0}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: maintenance_every must be at least 1\" component=workspaced exit=1", nullptr},
        {"publication-wait-zero", "{\"publication_wait_seconds\":0}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: publication_wait_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"max-clients-zero", "{\"max_clients\":0}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: max_clients must be at least 1\" component=workspaced exit=1", nullptr},
        {"reap-zero", "{\"reap_interval_seconds\":0}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: reap_interval_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"request-timeout-zero", "{\"request_timeout_seconds\":0}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: request_timeout_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"cleanup-timeout-zero", "{\"cleanup_timeout_seconds\":0}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: cleanup_timeout_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"sweep-timeout-zero", "{\"sweep_timeout_seconds\":0}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: sweep_timeout_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"lock-timeout-zero", "{\"lock_timeout_seconds\":0}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: lock_timeout_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"protect-empty-name", "{\"protect\":[\"\"]}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: protect must not contain empty names\" component=workspaced exit=1", nullptr},
        {"two-problems", "{\"control\":\"control.sock\",\"log_keep\":0}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: control must be an absolute canonical path other than /, got \\\"control.sock\\\"; log_keep must be at least 1\" component=workspaced exit=1", nullptr},
        {"all-zero", "{}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: root must be an absolute canonical path other than /, got \\\"\\\"; socket must be an absolute canonical path other than /, got \\\"\\\"; state must be an absolute canonical path other than /, got \\\"\\\"; view must be an absolute canonical path other than /, got \\\"\\\"; control must be an absolute canonical path other than /, got \\\"\\\"; log_max_bytes must be at least 4096; log_keep must be at least 1; checkpoint_depth must be at least 2; user_quota must be auto, required or off, got \\\"\\\"; maintenance_every must be at least 1; lock_timeout_seconds must be at least 1; publication_wait_seconds must be at least 1; max_clients must be at least 1; sweep_timeout_seconds must be at least 1; reap_interval_seconds must be at least 1; request_timeout_seconds must be at least 1; cleanup_timeout_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"all-missing", "{}", {"root", "socket", "state", "view", "log_file", "projects", "project_paths", "lock_timeout_seconds", "sweep_timeout_seconds"}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: root must be an absolute canonical path other than /, got \\\"\\\"; socket must be an absolute canonical path other than /, got \\\"\\\"; state must be an absolute canonical path other than /, got \\\"\\\"; view must be an absolute canonical path other than /, got \\\"\\\"; lock_timeout_seconds must be at least 1; sweep_timeout_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        // The unknown key first, then the badly typed member: Go reports the
        // member it meets first, so APPENDED carries the second one and the
        // SET member is the first.
        {"unknown-before-badtype", "{\"zzz\":1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: unknown field \\\"zzz\\\"\" component=workspaced exit=1", ",\"log_keep\":\"x\""},
        {"badtype-before-unknown", "{\"log_keep\":\"x\"}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal string into Go struct field Config.log_keep of type int\" component=workspaced exit=1", ",\"zzz\":1"},
        {"dup-two-unknown", "{}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: unknown field \\\"bbb\\\"\" component=workspaced exit=1", ",\"bbb\":1,\"aaa\":2"},
        {"dup-key-bad", "{}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number into Go struct field Config.protect of type []string\" component=workspaced exit=1", ",\"protect\":1"},
        {"dup-unknown-key", "{}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: unknown field \\\"zzz\\\"\" component=workspaced exit=1", ",\"zzz\":1"},
        // A key twice: Go keeps the LAST value (encoding/json decodes member by
        // member), so a good second one outranks a bad first and the config is
        // taken; a bad one last is the refusal.
        //
        // The good-last row is the taken config's FIRST refusal, and Go's and
        // this port's differ there (w8a5 probe rows.log, request-dup-key-last-wins,
        // against the row this test records): Go's `sweep` calls dial(cfg)
        // before the sweep (main.go:530-536), so with no `serve` it stops at
        // "plugin socket ... missing or not a socket". This port's sweep goes to
        // the store directly (no dial), so it reaches the plan's no-roots
        // refusal with the result line. The row records this port's answer, not
        // Go's: what it pins is that the config was TAKEN (the loader is past
        // its last value, at the command) and the exit, and the difference is
        // named rather than hidden.
        {"dup-key-last-wins", "{}", {}, 1,
         "time=<time> level=ERROR msg=\"sweep has no roots (no head, no config protect, no project generation, no arguments); refusing to reclaim every unleased snapshot without -everything\" component=workspaced op=sweep request=0123456789ab invocation=<invocation> pid=<pid> exit=1",
         ",\"checkpoint_depth\":1,\"checkpoint_depth\":2",
         // this port's result line: its no-roots refusal comes after the
         // plan, as Go's does after its own (which it never reaches here)
         "kept=0 eligible=0 removed=0 failed=0 left=0 leases_removed=0 apply=false\n"},
        {"dup-key-last-bad", "{}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: checkpoint_depth must be at least 2\" component=workspaced exit=1", ",\"checkpoint_depth\":2,\"checkpoint_depth\":1"},
        // The number fields as Go types them: five uint64 (min_free_bytes,
        // max_backend_bytes, quota_bytes, default_reservation_bytes,
        // default_worktree_reservation_bytes), three int64 (log_max_bytes,
        // service_memory_max_bytes, migrations_log_max_bytes) and the rest int.
        // A negative into a uint64 field is strconv.ParseUint's refusal, and
        // the uint64 maximum is a value Go takes (f1_types.py:
        // min-free-uint64-max: the loader passes and the command goes on to
        // the plugin socket). A fraction or an exponent is refused by every
        // number field with the number's own text in the sentence.
        {"min-free-negative", "{\"min_free_bytes\":-1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number -1 into Go struct field Config.min_free_bytes of type uint64\" component=workspaced exit=1", nullptr},
        {"max-backend-negative", "{\"max_backend_bytes\":-5}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number -5 into Go struct field Config.max_backend_bytes of type uint64\" component=workspaced exit=1", nullptr},
        {"quota-negative", "{\"quota_bytes\":-1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number -1 into Go struct field Config.quota_bytes of type uint64\" component=workspaced exit=1", nullptr},
        {"default-reservation-negative", "{\"default_reservation_bytes\":-1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number -1 into Go struct field Config.default_reservation_bytes of type uint64\" component=workspaced exit=1", nullptr},
        {"default-worktree-reservation-negative", "{\"default_worktree_reservation_bytes\":-1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number -1 into Go struct field Config.default_worktree_reservation_bytes of type uint64\" component=workspaced exit=1", nullptr},
        {"min-free-negative-zero", "{\"min_free_bytes\":-0}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number -0 into Go struct field Config.min_free_bytes of type uint64\" component=workspaced exit=1", nullptr},
        {"min-free-uint64-over", "{\"min_free_bytes\":18446744073709551616}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number 18446744073709551616 into Go struct field Config.min_free_bytes of type uint64\" component=workspaced exit=1", nullptr},
        {"max-backend-uint64-over", "{\"max_backend_bytes\":18446744073709551616}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number 18446744073709551616 into Go struct field Config.max_backend_bytes of type uint64\" component=workspaced exit=1", nullptr},
        {"min-free-fraction", "{\"min_free_bytes\":1.5}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number 1.5 into Go struct field Config.min_free_bytes of type uint64\" component=workspaced exit=1", nullptr},
        {"min-free-double-usage", "{\"min_free_bytes\":1.0}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number 1.0 into Go struct field Config.min_free_bytes of type uint64\" component=workspaced exit=1", nullptr},
        {"quota-fraction", "{\"quota_bytes\":1.5}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number 1.5 into Go struct field Config.quota_bytes of type uint64\" component=workspaced exit=1", nullptr},
        {"min-free-exponent", "{\"min_free_bytes\":1e2}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number 1e2 into Go struct field Config.min_free_bytes of type uint64\" component=workspaced exit=1", nullptr},
        {"log-max-fraction", "{\"log_max_bytes\":1.5}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number 1.5 into Go struct field Config.log_max_bytes of type int64\" component=workspaced exit=1", nullptr},
        {"log-max-min-int64", "{\"log_max_bytes\":-9223372036854775808}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: log_max_bytes must be at least 4096\" component=workspaced exit=1", nullptr},
        {"log-max-over-int64", "{\"log_max_bytes\":9223372036854775808}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number 9223372036854775808 into Go struct field Config.log_max_bytes of type int64\" component=workspaced exit=1", nullptr},
        {"log-keep-fraction", "{\"log_keep\":1.5}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number 1.5 into Go struct field Config.log_keep of type int\" component=workspaced exit=1", nullptr},
        {"log-keep-exponent", "{\"log_keep\":1e2}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number 1e2 into Go struct field Config.log_keep of type int\" component=workspaced exit=1", nullptr},
        {"log-keep-int64-min", "{\"log_keep\":-9223372036854775808}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: log_keep must be at least 1\" component=workspaced exit=1", nullptr},
        {"log-keep-int64-under", "{\"log_keep\":-9223372036854775809}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number -9223372036854775809 into Go struct field Config.log_keep of type int\" component=workspaced exit=1", nullptr},
        {"log-keep-int64-over", "{\"log_keep\":9223372036854775808}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number 9223372036854775808 into Go struct field Config.log_keep of type int\" component=workspaced exit=1", nullptr},
        // The rules that refuse a negative without the type's name.
        {"service-memory-negative", "{\"service_memory_max_bytes\":-1073741824}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: service_memory_max_bytes must be at least 1 GiB (0: 16 GiB)\" component=workspaced exit=1", nullptr},
        {"line-max-negative", "{\"line_max_bytes\":-1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: line_max_bytes must not be negative (0: default, 1 MiB)\" component=workspaced exit=1", nullptr},
        {"migrations-log-negative", "{\"migrations_log_max_bytes\":-1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: migrations_log_max_bytes must not be negative (0: default)\" component=workspaced exit=1", nullptr},
        {"maintenance-interval-negative", "{\"maintenance_interval_seconds\":-1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: maintenance_interval_seconds must not be negative (0: the default, 300)\" component=workspaced exit=1", nullptr},
        {"maintenance-min-interval-negative", "{\"maintenance_min_interval_seconds\":-1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: maintenance_min_interval_seconds must not be negative\" component=workspaced exit=1", nullptr},
        {"max-clients-per-uid-negative", "{\"max_clients_per_uid\":-1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: max_clients_per_uid and read_only_clients must not be negative\" component=workspaced exit=1", nullptr},
        {"read-only-clients-negative", "{\"read_only_clients\":-1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: max_clients_per_uid and read_only_clients must not be negative\" component=workspaced exit=1", nullptr},
        {"readonly-plugin-timeout-negative", "{\"readonly_plugin_timeout_seconds\":-1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: readonly_plugin_timeout_seconds must not be negative (0 means 10)\" component=workspaced exit=1", nullptr},
        {"restore-timeout-negative", "{\"restore_timeout_seconds\":-1}", {}, 1, "time=<time> level=ERROR msg=\"config loader: <D>/config.json: restore_timeout_seconds must not be negative (0 means 1800)\" component=workspaced exit=1", nullptr},
        // The document a number the scanner cannot finish leaves behind: Go's
        // scanner's own sentence, before any field is judged (f1_types.py:
        // log-max-zero-leading, min-free-exponent-bad). APPENDED is how the
        // bytes reach the file without a JSON writer rejecting them.
        {"log-max-zero-leading", "{}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: invalid character '1' after object key:value pair\" component=workspaced exit=1", ",\"log_max_bytes\":01"},
        {"min-free-exponent-bad", "{}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: invalid character '}' in numeric literal\" component=workspaced exit=1", ",\"min_free_bytes\":1e"},
        {"max-backend-exponent-bad", "{}", {}, 1, "time=<time> level=ERROR msg=\"config loader: parse <D>/config.json: invalid character '}' in numeric literal\" component=workspaced exit=1", ",\"max_backend_bytes\":1e"},
    };
    // The end of the JSON value that starts at FROM: a string to its closing
    // quote, an array or an object to its balancing bracket, a literal or a
    // number to the next ',' or '}'.
    const auto value_end = [](const std::string &t, std::size_t from) {
        std::size_t i = from;
        if (i < t.size() && t[i] == '"') {
            for (++i; i < t.size(); ++i) {
                if (t[i] == '\\') {
                    ++i;
                } else if (t[i] == '"') {
                    return i + 1;
                }
            }
            return i;
        }
        if (i < t.size() && (t[i] == '[' || t[i] == '{')) {
            int depth = 0;
            bool in_string = false;
            for (; i < t.size(); ++i) {
                const char ch = t[i];
                if (in_string) {
                    if (ch == '\\') {
                        ++i;
                    } else if (ch == '"') {
                        in_string = false;
                    }
                    continue;
                }
                if (ch == '"') {
                    in_string = true;
                } else if (ch == '[' || ch == '{') {
                    ++depth;
                } else if (ch == ']' || ch == '}') {
                    if (--depth == 0) {
                        return i + 1;
                    }
                }
            }
            return i;
        }
        while (i < t.size() && t[i] != ',' && t[i] != '}') {
            ++i;
        }
        return i;
    };
    // The position of KEY as a whole member of the object in TEXT (its quote
    // right after '{' or ','), or npos: never a word inside a string value.
    const auto member_at = [](const std::string &text, const std::string &key) -> std::size_t {
        const std::string at = "\"" + key + "\":";
        for (std::size_t pos = text.find(at); pos != std::string::npos; pos = text.find(at, pos + 1)) {
            const std::size_t begin = text.find_last_of("{,", pos);
            if (begin != std::string::npos && text.find_first_not_of(" \n", begin + 1) == pos) {
                return pos;
            }
        }
        return std::string::npos;
    };
    // The whole value of KEY as the text has it, replaced by VALUE; a key the
    // text does not have is appended. Whole values only (an array, an object,
    // a string, a number, a null), which is all the cases set.
    const auto set_field = [&value_end, &member_at](std::string text, const std::string &key, const std::string &value) {
        const std::size_t k = member_at(text, key);
        if (k == std::string::npos) {
            return text.substr(0, text.size() - 1) + ",\"" + key + "\":" + value + "}";
        }
        const std::size_t stop = value_end(text, k + key.size() + 3);
        return text.substr(0, k + key.size() + 3) + value + text.substr(stop);
    };
    // KEY's whole member removed with the comma that joins it to the next one.
    const auto erase_field = [&value_end, &member_at](std::string text, const std::string &key) {
        const std::size_t k = member_at(text, key);
        if (k == std::string::npos) {
            return text;
        }
        const std::size_t stop = value_end(text, k + key.size() + 3);
        std::size_t begin = k;
        std::size_t end = stop;
        if (k > 0 && text[k - 1] == ',') {
            --begin; // the member's leading comma
        } else {
            while (end < text.size() && text[end] == ',') {
                ++end; // the first member: its trailing comma
            }
        }
        return text.erase(begin, end - begin);
    };
    for (const Case &c : kCases) {
        ws::test::TempDir dir;
        const std::string d = dir.path();
        // The baseline, a JSON object whose values are the case's paths.
        std::string text =
            "{\"root\":\"<D>/root\",\"socket\":\"<D>/s/plugin.sock\",\"state\":\"<D>/state\",\"view\":\"<D>/view\","
            "\"log_file\":\"<D>/audit.jsonl\",\"projects\":\"<D>/projects\",\"project_paths\":[\"<D>/src\"],"
            "\"control\":\"<D>/s/control.sock\",\"lock_timeout_seconds\":600,\"sweep_timeout_seconds\":60,"
            "\"log_max_bytes\":4096,\"log_keep\":1,\"checkpoint_depth\":2,\"user_quota\":\"off\","
            "\"maintenance_every\":1,\"publication_wait_seconds\":1,\"max_clients\":1,\"reap_interval_seconds\":1,"
            "\"request_timeout_seconds\":5,\"cleanup_timeout_seconds\":2}";
        // The shapes the cases need: no keys at all, SET's members put over
        // the baseline (a null member is Go's null: it sets nothing, so a
        // baseline value it names stays), or APPENDED members written after
        // the baseline's last one.
        //
        // With both, SET's members are written first and APPENDED's after
        // them, each after the baseline's last member: the case's name says
        // which comes first in the file, and Go reports the member it meets
        // first ("unknown-before-badtype" writes the unknown key first).
        std::vector<std::pair<std::string, std::string>> members;
        const std::string set = c.set;
        if (set != "{}") {
            for (std::size_t at = 1; at < set.size();) {
                const std::size_t colon = set.find(':', at);
                if (colon == std::string::npos) {
                    break;
                }
                const std::string key = set.substr(at + 1, colon - at - 2);
                const std::size_t stop = value_end(set, colon + 1);
                const std::string value = set.substr(colon + 1, stop - colon - 1);
                if (value != "null") {
                    members.emplace_back(key, value);
                } else if (member_at(text, key) != std::string::npos) {
                    members.emplace_back(key, "null");
                }
                at = set.find(',', stop);
                if (at == std::string::npos) {
                    break;
                }
                ++at;
            }
        } else if (c.appended == nullptr && c.keys.empty()) {
            text = "{}";
        }
        for (const char *key : c.keys) {
            text = erase_field(text, key);
        }
        if (c.appended != nullptr) {
            // The order cases: every member lands after the baseline's last
            // one, so the file has no copy of the key before the case's own.
            for (const auto &[key, value] : members) {
                text = erase_field(text, key);
            }
            text.erase(text.size() - 1);
            for (const auto &[key, value] : members) {
                text += ",\"" + key + "\":" + value;
            }
            text.append(c.appended).append("}");
        } else {
            for (const auto &[key, value] : members) {
                text = set_field(text, key, value);
            }
        }
        for (std::size_t at = text.find("<D>"); at != std::string::npos; at = text.find("<D>", at)) {
            text.replace(at, 3, d);
        }
        const std::string path = dir("config.json");
        {
            std::ofstream file(path, std::ios::binary | std::ios::trunc);
            file << text << "\n";
        }
        const ChildResult run = request_child({"sweep", "-config", path});
        std::string want = c.message;
        for (std::size_t at = want.find("<D>"); at != std::string::npos; at = want.find("<D>", at)) {
            want.replace(at, 3, d);
        }
        // Every case runs whatever the others found: one mismatch must not
        // hide the next.
        EXPECT_EQ(run.code, c.code) << c.name << ": " << run.err;
        EXPECT_EQ(the_record(run.err), want) << c.name << " config " << text;
        // Every loader refusal is made before setupLogging, so no id line
        // precedes it. The one row past the loader (dup-key-last-wins, the
        // taken config) is the command's own refusal, after it.
        const bool past_loader = std::string(c.name) == "dup-key-last-wins";
        EXPECT_EQ(run.err.starts_with("workspaced: request"), past_loader) << c.name << ": " << run.err;
        EXPECT_EQ(run.out, std::string(c.out)) << c.name << " config " << text;
    }
}

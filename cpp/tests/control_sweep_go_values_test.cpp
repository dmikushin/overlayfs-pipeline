// SPDX-License-Identifier: GPL-2.0-or-later
//
// The sweep command's refusals against the values the w8a Go probe measured
// on this host: the state format (finding 2, s10_format_records.py) and the
// config loader (findings 3 and 4, s9_config.py). Every "want" below is Go's
// own output, trimmed of the volatile fields (time, invocation, pid) and of
// the release stamp: Go's sentence names the binary's release, this build's
// names WS_RELEASE_COMMIT, and the case checks that a release is named there.

#include <fcntl.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <array>
#include <fstream>
#include <string>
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

// The request child with ENV added: `<control> --request-stub sweep ...`.
ChildResult request_child(const std::vector<std::string> &argv, const std::string &request = "0123456789ab") {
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
        ::setenv("BUILD_SNAPSHOTTER_REQUEST", request.c_str(), 1);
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

// Go's slog record, reduced to what the probes recorded: "msg=<quoted> exit=N".
std::string error_line(const std::string &stderr) {
    const std::size_t at = stderr.find(" level=ERROR ");
    if (at == std::string::npos) {
        return {};
    }
    // The record up to " eq=" (the attribute slog adds for a bad value) or
    // the end: "exit=N" and the line's end, which is not part of the message.
    std::string out = stderr.substr(at + std::string(" level=ERROR ").size());
    while (!out.empty() && (out.back() == '\n' || out.back() == ' ')) {
        out.pop_back();
    }
    // Drop the volatile attributes: invocation, pid, and the request's op/request.
    for (const char *key : {" invocation=", " pid="}) {
        if (const std::size_t k = out.find(key); k != std::string::npos) {
            const std::size_t stop = out.find(' ', k + 1);
            out.erase(k, stop == std::string::npos ? std::string::npos : stop - k);
        }
    }
    const std::string drop = " op=sweep request=0123456789ab";
    if (const std::size_t k = out.find(drop); k != std::string::npos) {
        out.erase(k, drop.size());
    }
    return out;
}

// Writes the record's bytes to a fresh state, a Go-valid config beside it
// (the keys validate requires), and runs the command over it.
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
        EXPECT_EQ(error_line(err), wanted(c.message)) << "record " << i;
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
// (probe s10_format_records.py: Go built from this tree by go 1.27.1).
TEST(ControlSweepGoValues, StateFormatRefusalsAreGoS) {
    static const FormatCase kCases[] = {
        {{50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         1, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{103, 97, 114, 98, 97, 103, 101, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         7, 75, "msg=\"state format \\\"garbage\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"garbage\\\"\" component=workspaced exit=75"},
        {{48, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         1, 75, "msg=\"state format \\\"0\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"0\\\"\" component=workspaced exit=75"},
        {{45, 49, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         2, 75, "msg=\"state format \\\"-1\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"-1\\\"\" component=workspaced exit=75"},
        {{43, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         2, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{48, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         2, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{32, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         1, 75, "msg=\"state format \\\"\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"\\\"\" component=workspaced exit=75"},
        {{50, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         2, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{9, 50, 13, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         4, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{10, 32, 50, 32, 9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         5, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{194, 160, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         3, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{194, 133, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         3, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{226, 128, 131, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         4, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{226, 128, 168, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         4, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{50, 227, 128, 128, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         4, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{11, 50, 12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         3, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         20, 75, "msg=\"state format \\\"99999999999999999999\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"99999999999999999999\\\"\" component=workspaced exit=75"},
        {{50, 32, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         3, 75, "msg=\"state format \\\"2 2\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"2 2\\\"\" component=workspaced exit=75"},
        {{49, 101, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         3, 75, "msg=\"state format \\\"1e2\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"1e2\\\"\" component=workspaced exit=75"},
        {{48, 120, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         3, 75, "msg=\"state format \\\"0x2\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"0x2\\\"\" component=workspaced exit=75"},
        {{194, 133, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
         2, 75, "msg=\"state format \\\"\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"\\\"\" component=workspaced exit=75"},
    };
    RunCases(kCases, sizeof kCases / sizeof kCases[0]);
}

// The config loader's refusals (config.go:262-417): exit 1, as parseConfig's
// errors are, and Go's sentence with its rules joined in Go's order. Each row
// is a case measured with probe s9_config.py on this host: a Go-valid
// baseline config (the keys validate requires, under <dir>) with SET applied,
// KEYS removed from it, or -- SET "{}" with no KEYS -- nothing at all.
// "<D>" in a value and in a message is the case's directory. Statuses and
// messages are Go's own output.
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
        {"unknown-field", "{\"no_such_key\":1}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: unknown field \\\"no_such_key\\\"\" component=workspaced exit=1", nullptr},
        {"string-for-number", "{\"lock_timeout_seconds\":\"600\"}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal string into Go struct field Config.lock_timeout_seconds of type int\" component=workspaced exit=1", nullptr},
        {"bool-for-number", "{\"log_keep\":true}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal bool into Go struct field Config.log_keep of type int\" component=workspaced exit=1", nullptr},
        {"number-for-string", "{\"root\":7}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number into Go struct field Config.root of type string\" component=workspaced exit=1", nullptr},
        {"list-for-string", "{\"root\":[\"x\"]}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal array into Go struct field Config.root of type string\" component=workspaced exit=1", nullptr},
        {"object-for-string", "{\"view\":{\"x\":1}}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal object into Go struct field Config.view of type string\" component=workspaced exit=1", nullptr},
        {"null-for-string", "{\"socket\":null}", {}, 1, "msg=\"config loader: <D>/config.json: socket must be an absolute canonical path other than /, got \\\"\\\"\" component=workspaced exit=1", nullptr},
        {"string-for-list", "{\"project_paths\":\"src\"}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal string into Go struct field Config.project_paths of type []string\" component=workspaced exit=1", nullptr},
        {"number-for-list", "{\"protect\":5}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number into Go struct field Config.protect of type []string\" component=workspaced exit=1", nullptr},
        {"number-in-list", "{\"protect\":[5]}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number into Config.protect.0 of type string\" component=workspaced exit=1", nullptr},
        {"control-relative", "{\"control\":\"control.sock\"}", {}, 1, "msg=\"config loader: <D>/config.json: control must be an absolute canonical path other than /, got \\\"control.sock\\\"\" component=workspaced exit=1", nullptr},
        {"control-root", "{\"control\":\"/\"}", {}, 1, "msg=\"config loader: <D>/config.json: control must be an absolute canonical path other than /, got \\\"/\\\"\" component=workspaced exit=1", nullptr},
        {"projects-relative", "{\"projects\":\"relative-projects\"}", {}, 1, "msg=\"config loader: <D>/config.json: projects must be absolute or empty, got \\\"relative-projects\\\"\" component=workspaced exit=1", nullptr},
        {"projects-inside-root", "{\"projects\":\"<D>/root/projects\"}", {}, 1, "msg=\"config loader: <D>/config.json: projects \\\"<D>/root/projects\\\" must not be inside or equal to root \\\"<D>/root\\\"\" component=workspaced exit=1", nullptr},
        {"state-inside-root", "{\"state\":\"<D>/root/state\"}", {}, 1, "msg=\"config loader: <D>/config.json: state \\\"<D>/root/state\\\" must not be inside or equal to root \\\"<D>/root\\\"\" component=workspaced exit=1", nullptr},
        {"view-equals-root", "{\"view\":\"<D>/root\"}", {}, 1, "msg=\"config loader: <D>/config.json: root \\\"<D>/root\\\" must not be inside or equal to view \\\"<D>/root\\\"; view \\\"<D>/root\\\" must not be inside or equal to root \\\"<D>/root\\\"\" component=workspaced exit=1", nullptr},
        {"socket-inside-state", "{\"socket\":\"<D>/state/plugin.sock\"}", {}, 1, "msg=\"config loader: <D>/config.json: socket \\\"<D>/state/plugin.sock\\\" must not be inside or equal to state \\\"<D>/state\\\"\" component=workspaced exit=1", nullptr},
        {"log-file-inside-view", "{\"log_file\":\"<D>/view/audit.jsonl\"}", {}, 1, "msg=\"config loader: <D>/config.json: log_file \\\"<D>/view/audit.jsonl\\\" must not be inside or equal to view \\\"<D>/view\\\"\" component=workspaced exit=1", nullptr},
        {"control-inside-projects", "{\"control\":\"<D>/projects/control.sock\"}", {}, 1, "msg=\"config loader: <D>/config.json: control \\\"<D>/projects/control.sock\\\" must not be inside or equal to projects \\\"<D>/projects\\\"\" component=workspaced exit=1", nullptr},
        {"log-max-low", "{\"log_max_bytes\":4095}", {}, 1, "msg=\"config loader: <D>/config.json: log_max_bytes must be at least 4096\" component=workspaced exit=1", nullptr},
        {"log-keep-zero", "{\"log_keep\":0}", {}, 1, "msg=\"config loader: <D>/config.json: log_keep must be at least 1\" component=workspaced exit=1", nullptr},
        {"checkpoint-depth-one", "{\"checkpoint_depth\":1}", {}, 1, "msg=\"config loader: <D>/config.json: checkpoint_depth must be at least 2\" component=workspaced exit=1", nullptr},
        {"user-quota-maybe", "{\"user_quota\":\"maybe\"}", {}, 1, "msg=\"config loader: <D>/config.json: user_quota must be auto, required or off, got \\\"maybe\\\"\" component=workspaced exit=1", nullptr},
        {"maintenance-every-zero", "{\"maintenance_every\":0}", {}, 1, "msg=\"config loader: <D>/config.json: maintenance_every must be at least 1\" component=workspaced exit=1", nullptr},
        {"publication-wait-zero", "{\"publication_wait_seconds\":0}", {}, 1, "msg=\"config loader: <D>/config.json: publication_wait_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"max-clients-zero", "{\"max_clients\":0}", {}, 1, "msg=\"config loader: <D>/config.json: max_clients must be at least 1\" component=workspaced exit=1", nullptr},
        {"reap-zero", "{\"reap_interval_seconds\":0}", {}, 1, "msg=\"config loader: <D>/config.json: reap_interval_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"request-timeout-zero", "{\"request_timeout_seconds\":0}", {}, 1, "msg=\"config loader: <D>/config.json: request_timeout_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"cleanup-timeout-zero", "{\"cleanup_timeout_seconds\":0}", {}, 1, "msg=\"config loader: <D>/config.json: cleanup_timeout_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"sweep-timeout-zero", "{\"sweep_timeout_seconds\":0}", {}, 1, "msg=\"config loader: <D>/config.json: sweep_timeout_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"lock-timeout-zero", "{\"lock_timeout_seconds\":0}", {}, 1, "msg=\"config loader: <D>/config.json: lock_timeout_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"protect-empty-name", "{\"protect\":[\"\"]}", {}, 1, "msg=\"config loader: <D>/config.json: protect must not contain empty names\" component=workspaced exit=1", nullptr},
        {"two-problems", "{\"control\":\"control.sock\",\"log_keep\":0}", {}, 1, "msg=\"config loader: <D>/config.json: control must be an absolute canonical path other than /, got \\\"control.sock\\\"; log_keep must be at least 1\" component=workspaced exit=1", nullptr},
        {"all-zero", "{}", {}, 1, "msg=\"config loader: <D>/config.json: root must be an absolute canonical path other than /, got \\\"\\\"; socket must be an absolute canonical path other than /, got \\\"\\\"; state must be an absolute canonical path other than /, got \\\"\\\"; view must be an absolute canonical path other than /, got \\\"\\\"; control must be an absolute canonical path other than /, got \\\"\\\"; log_max_bytes must be at least 4096; log_keep must be at least 1; checkpoint_depth must be at least 2; user_quota must be auto, required or off, got \\\"\\\"; maintenance_every must be at least 1; lock_timeout_seconds must be at least 1; publication_wait_seconds must be at least 1; max_clients must be at least 1; sweep_timeout_seconds must be at least 1; reap_interval_seconds must be at least 1; request_timeout_seconds must be at least 1; cleanup_timeout_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        {"all-missing", "{}", {"root", "socket", "state", "view", "log_file", "projects", "project_paths", "lock_timeout_seconds", "sweep_timeout_seconds"}, 1, "msg=\"config loader: <D>/config.json: root must be an absolute canonical path other than /, got \\\"\\\"; socket must be an absolute canonical path other than /, got \\\"\\\"; state must be an absolute canonical path other than /, got \\\"\\\"; view must be an absolute canonical path other than /, got \\\"\\\"; lock_timeout_seconds must be at least 1; sweep_timeout_seconds must be at least 1\" component=workspaced exit=1", nullptr},
        // The unknown key first, then the badly typed member: Go reports the
        // member it meets first, so APPENDED carries the second one and the
        // SET member is the first.
        {"unknown-before-badtype", "{\"zzz\":1}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: unknown field \\\"zzz\\\"\" component=workspaced exit=1", ",\"log_keep\":\"x\""},
        {"badtype-before-unknown", "{\"log_keep\":\"x\"}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal string into Go struct field Config.log_keep of type int\" component=workspaced exit=1", ",\"zzz\":1"},
        {"dup-two-unknown", "{}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: unknown field \\\"bbb\\\"\" component=workspaced exit=1", ",\"bbb\":1,\"aaa\":2"},
        {"dup-key-bad", "{}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number into Go struct field Config.protect of type []string\" component=workspaced exit=1", ",\"protect\":1"},
        {"dup-unknown-key", "{}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: unknown field \\\"zzz\\\"\" component=workspaced exit=1", ",\"zzz\":1"},
        // A key twice: Go keeps the LAST value (encoding/json decodes member by
        // member), so a good second one outranks a bad first and the config is
        // taken; a bad one last is the refusal. Measured with Go on this host
        // (the pre-built workspaced-goprobe's `sweep`, and a program decoding a
        // key twice with encoding/json's Decoder, which reported the later
        // value): good-last over a listening plugin socket printed the result
        // line below and refused for having no roots, bad-last printed no
        // result line and "checkpoint_depth must be at least 2".
        {"dup-key-last-wins", "{}", {}, 1,
         "msg=\"sweep has no roots (no head, no config protect, no project generation, no arguments); refusing to reclaim every unleased snapshot without -everything\" component=workspaced exit=1",
         ",\"checkpoint_depth\":1,\"checkpoint_depth\":2",
         "kept=0 eligible=0 removed=0 failed=0 left=0 leases_removed=0 apply=false\n"},
        {"dup-key-last-bad", "{}", {}, 1, "msg=\"config loader: <D>/config.json: checkpoint_depth must be at least 2\" component=workspaced exit=1", ",\"checkpoint_depth\":2,\"checkpoint_depth\":1"},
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
        EXPECT_EQ(error_line(run.err), want) << c.name << " config " << text;
        EXPECT_EQ(run.out, std::string(c.out)) << c.name << " config " << text;
    }
}

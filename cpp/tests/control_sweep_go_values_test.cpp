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
void RunOne(const std::array<int, 20> &words, std::size_t length, int &code, std::string &out, std::string &err) {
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
    std::array<int, 20> record; // the bytes, the unused tail 0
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
// with Go's sentence, naming the record as strconv.Quote writes it. The trim
// is strings.TrimSpace's set (the ASCII six, U+0085, U+00A0 and the
// White_Space ranges; probe s10_format_records.py), the quote is
// strconv.Quote's, not encoding/json's (U+007F is \\x7f, an invalid byte
// \\xff, U+2028 \\u2028; probe S7). Every "want" is Go's own output for that
// record, with RELEASE standing for Go's release stamp.
// The state format record (identity.go:74-113): a record that is not a
// positive number, or one this release does not read, is a refusal (exit 75)
// with Go's sentence, naming the trimmed record as strconv.Quote writes it
// (U+007F is \\x7f, an invalid byte \\xff, U+2028 \\u2028: strconv's table,
// not encoding/json's). The trim is strings.TrimSpace's set: the ASCII six,
// U+0085, U+00A0 and the White_Space ranges. Every row is Go's own answer on
// this host (probe s10_format_records.py, Go from this tree at 1.27.1) for the
// bytes of its second field.
// The state format record (identity.go:74-113): a record that is not a
// positive number, or one this release does not read, is a refusal (exit 75)
// with Go's sentence, naming the trimmed record as strconv.Quote writes it.
// The trim is strings.TrimSpace's set (the ASCII six, U+0085, U+00A0 and the
// White_Space ranges); the quote is strconv's table, not encoding/json's
// (U+007F is \\x7f, an invalid byte \\xff, U+2028 \\u2028). Each row's record
// is its bytes in decimal, and its message is Go's own answer on this host
// (probe s10_format_records.py: Go built from this tree by go 1.27.1).
TEST(ControlSweep, StateFormatRefusalsAreGoS) {
    static const FormatCase kCases[] = {
        {{50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 1, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{103, 97, 114, 98, 97, 103, 101, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 7, 75, "msg=\"state format \\\"garbage\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"garbage\\\"\" component=workspaced exit=75"},
        {{48, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 1, 75, "msg=\"state format \\\"0\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"0\\\"\" component=workspaced exit=75"},
        {{45, 49, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 2, 75, "msg=\"state format \\\"-1\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"-1\\\"\" component=workspaced exit=75"},
        {{43, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 2, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{48, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 2, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{32, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 1, 75, "msg=\"state format \\\"\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"\\\"\" component=workspaced exit=75"},
        {{50, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 2, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{9, 50, 13, 10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 4, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{10, 32, 50, 32, 9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 5, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{194, 160, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 3, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{194, 133, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 3, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{226, 128, 131, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 4, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{226, 128, 168, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 4, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{50, 227, 128, 128, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 4, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{11, 50, 12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 3, 75, "msg=\"state format 2 is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format 2\" component=workspaced exit=75"},
        {{57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57, 57}, 20, 75, "msg=\"state format \\\"99999999999999999999\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"99999999999999999999\\\"\" component=workspaced exit=75"},
        {{50, 32, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 3, 75, "msg=\"state format \\\"2 2\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"2 2\\\"\" component=workspaced exit=75"},
        {{49, 101, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 3, 75, "msg=\"state format \\\"1e2\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"1e2\\\"\" component=workspaced exit=75"},
        {{48, 120, 50, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 3, 75, "msg=\"state format \\\"0x2\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"0x2\\\"\" component=workspaced exit=75"},
        {{194, 133, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, 2, 75, "msg=\"state format \\\"\\\" is not supported by this release (RELEASE reads format 1 and migrates older ones at the daemon's start): activate a release that supports format \\\"\\\"\" component=workspaced exit=75"},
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
TEST(ControlSweep, ConfigRefusalsAreGoS) {
    struct Case {
        const char *name;
        const char *set;
        std::vector<const char *> keys;
        int code;
        const char *message;
    };
    static const Case kCases[] = {
        {"unknown-field", "{\"no_such_key\":1}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: unknown field \\\"no_such_key\\\"\" component=workspaced exit=1"},
        {"string-for-number", "{\"lock_timeout_seconds\":\"600\"}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal string into Go struct field Config.lock_timeout_seconds of type int\" component=workspaced exit=1"},
        {"bool-for-number", "{\"log_keep\":true}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal bool into Go struct field Config.log_keep of type int\" component=workspaced exit=1"},
        {"number-for-string", "{\"root\":7}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number into Go struct field Config.root of type string\" component=workspaced exit=1"},
        {"list-for-string", "{\"root\":[\"x\"]}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal array into Go struct field Config.root of type string\" component=workspaced exit=1"},
        {"object-for-string", "{\"view\":{\"x\":1}}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal object into Go struct field Config.view of type string\" component=workspaced exit=1"},
        {"null-for-string", "{\"socket\":null}", {}, 1, "msg=\"config loader: <D>/config.json: socket must be an absolute canonical path other than /, got \\\"\\\"\" component=workspaced exit=1"},
        {"string-for-list", "{\"project_paths\":\"src\"}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal string into Go struct field Config.project_paths of type []string\" component=workspaced exit=1"},
        {"number-for-list", "{\"protect\":5}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number into Go struct field Config.protect of type []string\" component=workspaced exit=1"},
        {"number-in-list", "{\"protect\":[5]}", {}, 1, "msg=\"config loader: parse <D>/config.json: json: cannot unmarshal number into Config.protect.0 of type string\" component=workspaced exit=1"},
        {"control-relative", "{\"control\":\"control.sock\"}", {}, 1, "msg=\"config loader: <D>/config.json: control must be an absolute canonical path other than /, got \\\"control.sock\\\"\" component=workspaced exit=1"},
        {"control-root", "{\"control\":\"/\"}", {}, 1, "msg=\"config loader: <D>/config.json: control must be an absolute canonical path other than /, got \\\"/\\\"\" component=workspaced exit=1"},
        {"projects-relative", "{\"projects\":\"relative-projects\"}", {}, 1, "msg=\"config loader: <D>/config.json: projects must be absolute or empty, got \\\"relative-projects\\\"\" component=workspaced exit=1"},
        {"projects-inside-root", "{\"projects\":\"<D>/root/projects\"}", {}, 1, "msg=\"config loader: <D>/config.json: projects \\\"<D>/root/projects\\\" must not be inside or equal to root \\\"<D>/root\\\"\" component=workspaced exit=1"},
        {"state-inside-root", "{\"state\":\"<D>/root/state\"}", {}, 1, "msg=\"config loader: <D>/config.json: state \\\"<D>/root/state\\\" must not be inside or equal to root \\\"<D>/root\\\"\" component=workspaced exit=1"},
        {"view-equals-root", "{\"view\":\"<D>/root\"}", {}, 1, "msg=\"config loader: <D>/config.json: root \\\"<D>/root\\\" must not be inside or equal to view \\\"<D>/root\\\"; view \\\"<D>/root\\\" must not be inside or equal to root \\\"<D>/root\\\"\" component=workspaced exit=1"},
        {"socket-inside-state", "{\"socket\":\"<D>/state/plugin.sock\"}", {}, 1, "msg=\"config loader: <D>/config.json: socket \\\"<D>/state/plugin.sock\\\" must not be inside or equal to state \\\"<D>/state\\\"\" component=workspaced exit=1"},
        {"log-file-inside-view", "{\"log_file\":\"<D>/view/audit.jsonl\"}", {}, 1, "msg=\"config loader: <D>/config.json: log_file \\\"<D>/view/audit.jsonl\\\" must not be inside or equal to view \\\"<D>/view\\\"\" component=workspaced exit=1"},
        {"control-inside-projects", "{\"control\":\"<D>/projects/control.sock\"}", {}, 1, "msg=\"config loader: <D>/config.json: control \\\"<D>/projects/control.sock\\\" must not be inside or equal to projects \\\"<D>/projects\\\"\" component=workspaced exit=1"},
        {"log-max-low", "{\"log_max_bytes\":4095}", {}, 1, "msg=\"config loader: <D>/config.json: log_max_bytes must be at least 4096\" component=workspaced exit=1"},
        {"log-keep-zero", "{\"log_keep\":0}", {}, 1, "msg=\"config loader: <D>/config.json: log_keep must be at least 1\" component=workspaced exit=1"},
        {"checkpoint-depth-one", "{\"checkpoint_depth\":1}", {}, 1, "msg=\"config loader: <D>/config.json: checkpoint_depth must be at least 2\" component=workspaced exit=1"},
        {"user-quota-maybe", "{\"user_quota\":\"maybe\"}", {}, 1, "msg=\"config loader: <D>/config.json: user_quota must be auto, required or off, got \\\"maybe\\\"\" component=workspaced exit=1"},
        {"maintenance-every-zero", "{\"maintenance_every\":0}", {}, 1, "msg=\"config loader: <D>/config.json: maintenance_every must be at least 1\" component=workspaced exit=1"},
        {"publication-wait-zero", "{\"publication_wait_seconds\":0}", {}, 1, "msg=\"config loader: <D>/config.json: publication_wait_seconds must be at least 1\" component=workspaced exit=1"},
        {"max-clients-zero", "{\"max_clients\":0}", {}, 1, "msg=\"config loader: <D>/config.json: max_clients must be at least 1\" component=workspaced exit=1"},
        {"reap-zero", "{\"reap_interval_seconds\":0}", {}, 1, "msg=\"config loader: <D>/config.json: reap_interval_seconds must be at least 1\" component=workspaced exit=1"},
        {"request-timeout-zero", "{\"request_timeout_seconds\":0}", {}, 1, "msg=\"config loader: <D>/config.json: request_timeout_seconds must be at least 1\" component=workspaced exit=1"},
        {"cleanup-timeout-zero", "{\"cleanup_timeout_seconds\":0}", {}, 1, "msg=\"config loader: <D>/config.json: cleanup_timeout_seconds must be at least 1\" component=workspaced exit=1"},
        {"sweep-timeout-zero", "{\"sweep_timeout_seconds\":0}", {}, 1, "msg=\"config loader: <D>/config.json: sweep_timeout_seconds must be at least 1\" component=workspaced exit=1"},
        {"lock-timeout-zero", "{\"lock_timeout_seconds\":0}", {}, 1, "msg=\"config loader: <D>/config.json: lock_timeout_seconds must be at least 1\" component=workspaced exit=1"},
        {"protect-empty-name", "{\"protect\":[\"\"]}", {}, 1, "msg=\"config loader: <D>/config.json: protect must not contain empty names\" component=workspaced exit=1"},
        {"two-problems", "{\"control\":\"control.sock\",\"log_keep\":0}", {}, 1, "msg=\"config loader: <D>/config.json: control must be an absolute canonical path other than /, got \\\"control.sock\\\"; log_keep must be at least 1\" component=workspaced exit=1"},
        {"all-zero", "{}", {}, 1, "msg=\"config loader: <D>/config.json: root must be an absolute canonical path other than /, got \\\"\\\"; socket must be an absolute canonical path other than /, got \\\"\\\"; state must be an absolute canonical path other than /, got \\\"\\\"; view must be an absolute canonical path other than /, got \\\"\\\"; control must be an absolute canonical path other than /, got \\\"\\\"; log_max_bytes must be at least 4096; log_keep must be at least 1; checkpoint_depth must be at least 2; user_quota must be auto, required or off, got \\\"\\\"; maintenance_every must be at least 1; lock_timeout_seconds must be at least 1; publication_wait_seconds must be at least 1; max_clients must be at least 1; sweep_timeout_seconds must be at least 1; reap_interval_seconds must be at least 1; request_timeout_seconds must be at least 1; cleanup_timeout_seconds must be at least 1\" component=workspaced exit=1"},
        {"all-missing", "{}", {"root", "socket", "state", "view", "log_file", "projects", "project_paths", "lock_timeout_seconds", "sweep_timeout_seconds"}, 1, "msg=\"config loader: <D>/config.json: root must be an absolute canonical path other than /, got \\\"\\\"; socket must be an absolute canonical path other than /, got \\\"\\\"; state must be an absolute canonical path other than /, got \\\"\\\"; view must be an absolute canonical path other than /, got \\\"\\\"; lock_timeout_seconds must be at least 1; sweep_timeout_seconds must be at least 1\" component=workspaced exit=1"},
    };
    // The whole value of KEY as the text has it, replaced by VALUE; a key the
    // text does not have is appended. Whole values only (an array, an object,
    // a string, a number, a null), which is all the cases set.
    const auto set_field = [](std::string text, const std::string &key, const std::string &value) {
        const std::string at = "\"" + key + "\":";
        const std::size_t k = text.find(at);
        auto value_end = [](const std::string &s, std::size_t from) {
            std::size_t stop = from;
            int depth = 0;
            bool in_string = false;
            for (; stop < s.size(); ++stop) {
                const char ch = s[stop];
                if (in_string) {
                    in_string = ch != '"';
                    continue;
                }
                if (ch == '"') {
                    in_string = true;
                } else if (ch == '[' || ch == '{') {
                    ++depth;
                } else if (ch == ']' || ch == '}') {
                    if (depth == 0) {
                        break;
                    }
                    --depth;
                } else if (ch == ',' && depth == 0) {
                    break;
                }
            }
            return stop;
        };
        if (k == std::string::npos) {
            return text.substr(0, text.size() - 1) + ",\"" + key + "\":" + value + "}";
        }
        const std::size_t stop = value_end(text, k + at.size());
        return text.substr(0, k + at.size()) + value + text.substr(stop);
    };
    // KEY and its value removed together with the comma after it.
    const auto erase_field = [](std::string text, const std::string &key) {
        const std::string at = "\"" + key + "\":";
        const std::size_t k = text.find(at);
        if (k == std::string::npos) {
            return text;
        }
        std::size_t stop = k + at.size();
        if (text[stop] == '[') {
            stop = text.find(']', stop) + 1;
        } else if (text[stop] == '{') {
            stop = text.find('}', stop) + 1;
        } else if (text[stop] == '"') {
            stop = text.find('"', stop + 1) + 1;
        } else {
            while (stop < text.size() && text[stop] != ',' && text[stop] != '}') {
                ++stop;
            }
        }
        if (stop < text.size() && text[stop] == ',') {
            ++stop;
        }
        std::size_t begin = k;
        if (begin > 0 && text[begin - 1] == ',') {
            --begin;
        }
        return text.erase(begin, stop - begin);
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
        // The two shapes the cases need: no keys at all, or SET's keys taken
        // from its own literal and put over the baseline (a null member is
        // Go's null: it sets nothing and stays out).
        std::vector<std::pair<std::string, std::string>> members;
        const std::string set = c.set;
        if (set == "{}") {
            text = c.keys.empty() ? std::string("{}") : text;
        } else {
            for (std::size_t at = 1; at < set.size();) {
                const std::size_t colon = set.find(':', at);
                if (colon == std::string::npos) {
                    break;
                }
                const std::string key = set.substr(at + 1, colon - at - 2);
                std::size_t stop = colon + 1;
                if (set.compare(stop, 4, std::string("null")) == 0) {
                    stop += 4;
                } else if (set[stop] == '[') {
                    stop = set.find(']', stop) + 1;
                } else if (set[stop] == '{') {
                    int depth = 1;
                    for (++stop; stop < set.size() && depth > 0; ++stop) {
                        depth += set[stop] == '{' ? 1 : (set[stop] == '}' ? -1 : 0);
                    }
                } else if (set[stop] == '"') {
                    stop = set.find('"', stop + 1) + 1;
                } else {
                    while (stop < set.size() && set[stop] != ',' && set[stop] != '}') {
                        ++stop;
                    }
                }
                if (set.compare(colon + 1, 4, std::string("null")) != 0) {
                    members.emplace_back(key, set.substr(colon + 1, stop - colon - 1));
                }
                at = set.find(',', stop);
                if (at == std::string::npos) {
                    break;
                }
                ++at;
            }
        }
        for (const char *key : c.keys) {
            text = erase_field(text, key);
        }
        for (const auto &[key, value] : members) {
            text = set_field(text, key, value);
        }
        for (std::size_t at = text.find("<D>"); at != std::string::npos; at = text.find("<D>", at)) {
            text.replace(at, 3, d);
        }
        const std::string path = dir("config.json");
        {
            std::ofstream file(path, std::ios::binary | std::ios::trunc);
            file << text << "\n";
        }
        std::fprintf(stderr, "CASE %s TEXT %s\n", c.name, text.c_str());
        const ChildResult run = request_child({"sweep", "-config", path});
        std::string want = c.message;
        for (std::size_t at = want.find("<D>"); at != std::string::npos; at = want.find("<D>", at)) {
            want.replace(at, 3, d);
        }
        EXPECT_EQ(run.code, c.code) << c.name << ": " << run.err;
        EXPECT_EQ(error_line(run.err), want) << c.name << " config " << text;
        EXPECT_TRUE(run.out.empty()) << c.name << ": " << run.out;
    }
}

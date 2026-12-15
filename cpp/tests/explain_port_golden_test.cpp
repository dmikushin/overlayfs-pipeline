// SPDX-License-Identifier: GPL-2.0-or-later
//
// The fixtures W7D ports (config -project, logs of one request id over rotated
// files and a transcript, logs -project, logs -full-argv), recorded by the Go
// daemon (this tree's internal/engine, `go build -tags testhooks`) driven from
// one fixture directory, and diffed against this tree's request child over a
// copy of that directory. The expectations are Go's answers, not this port's.

#include "core/commands.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

/// The directory the Go daemon recorded the w7d goldens over (WS_W7D_FIXTURE_ROOT):
/// a fresh directory every recording names, so the fixture must not.
constexpr const char *kRecordedRoot = WS_W7D_FIXTURE_ROOT;

std::string read_text(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void write_text(const std::string &path, const std::string &text, mode_t mode) {
    const int fd = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, mode);
    if (fd < 0) {
        return;
    }
    (void)!::write(fd, text.data(), text.size());
    ::fchmod(fd, mode);
    ::close(fd);
}

void make_dirs(const std::string &path) {
    std::size_t at = 1;
    while (true) {
        const auto slash = path.find('/', at);
        if (slash == std::string::npos) {
            ::mkdir(path.c_str(), 0750);
            return;
        }
        ::mkdir(path.substr(0, slash).c_str(), 0750);
        at = slash + 1;
    }
}

struct Fixture {
    std::string root;
    std::string dir;  // <root>/f, the copy the child reads
    std::string src;  // the path the stored project file names
    bool unreadable_previous = false;
    bool legacy_ref = false;
    std::string variant;
    explicit Fixture(const std::string &tmp, std::string variant_in = {})
        : root(tmp), unreadable_previous(variant_in == "logs-previous-unreadable"),
          legacy_ref(variant_in == "logs-legacy-ref"), variant(std::move(variant_in)) {
        dir = root + "/f";
        src = root + "/src/alpha";
        make_dirs(dir + "/requests");
        make_dirs(dir + "/projects");
        make_dirs(src);
        write_text(dir + "/audit.jsonl.3",
                   R"({"time":"t-old","request":"0123456789ab","msg":"client request started","op":"daemon","argv":{"command":"exec","args":0,"ref":"000000000001"}})" "\n",
                   0640);
        // One line per selection rule of mentionsProject (git_source.go):
        // `project`, an old inline argv's -project pair, a snapshot prefix of
        // the project, and one record that names it by none of them.
        if (legacy_ref) {
            write_text(dir + "/audit.jsonl",
                       R"({"time":"t1","level":"INFO","msg":"ran echo s3cret now","request":"0123456789ab","argv":{"command":"exec","args":0,"ref":"000000000001"}})" "\n",
                       0640);
            write_text(dir + "/audit-argv.jsonl",
                       R"({"ref":"000000000001","argv":["exec","echo","s3cret","now"]})" "\n", 0640);
        } else {
            write_text(dir + "/audit.jsonl",
                       R"({"time":"t1","level":"INFO","msg":"picked by project","project":"alpha","request":"0123456789ab"})" "\n"
                       R"({"time":"t2","level":"INFO","msg":"picked by argv","argv":["down","-project","alpha"],"request":"0123456789ab"})" "\n"
                       R"({"time":"t3","level":"INFO","msg":"picked by snapshot","snapshot":"alpha.1.git-x","request":"0123456789ab"})" "\n"
                       R"({"time":"t4","level":"INFO","msg":"not picked: taskfile","train":"alphabet","request":"0123456789ab"})" "\n"
                       R"({"time":"t5","level":"ERROR","msg":"failed: echo s3cret","error":"exit 1 after echo s3cret","project":"alpha","snapshot":"alpha.1.git-x","request":"0123456789ab"})" "\n"
                       R"({"time":"t7","level":"INFO","msg":"client request started","request":"111111111111","peer_uid":"1000","peer_pid":"42","argv":{"command":"up","project":"alpha","args":2,"ref":"000000000002"},"invocation":"start","op":"up"})" "\n"
                       R"({"time":"t8","level":"INFO","msg":"snapshot committed","request":"111111111111","snapshot":"alpha.2.git-finished","invocation":"publish","op":"up"})" "\n"
                       R"({"time":"t9","level":"INFO","msg":"client request finished","request":"111111111111","exit":0,"invocation":"finish","op":"up"})" "\n"
                       R"({"time":"t10","level":"ERROR","msg":"client request refused: paused","error":"paused by operator","request":"222222222222","invocation":"refuse","op":"up"})" "\n"
                       "{not json\n"
                       R"({"time":"t6","level":"INFO","msg":"not picked: another project","project":"beta"})" "\n",
                       0640);
            write_text(dir + "/audit-argv.jsonl",
                       R"({"ref":"000000000002","argv":["up","-project","alpha","token-secret"]})" "\n", 0640);
            if (variant == "explain-missing-command") {
                write_text(dir + "/audit.jsonl",
                           R"({"time":"t11","request":"444444444444","argv":{"project":"alpha","args":2,"ref":"missing"}})" "\n", 0640);
            } else if (variant == "explain-missing-args") {
                write_text(dir + "/audit.jsonl",
                           R"({"time":"t12","request":"555555555555","argv":{"command":"up","project":"alpha","ref":"missing"}})" "\n", 0640);
            } else if (variant == "explain-empty-argv-redaction") {
                write_text(dir + "/audit.jsonl",
                           R"({"time":"t13","request":"666666666666","argv":[]})" "\n"
                           R"({"time":"t14","level":"ERROR","msg":"the secret s3cret leaked","request":"666666666666","argv":["exec","s3cret"]})" "\n", 0640);
            } else if (variant == "explain-full-unreadable") {
                ::chmod((dir + "/audit-argv.jsonl").c_str(), 0000);
            }
        }
        if (unreadable_previous) {
            write_text(dir + "/previous-audit.jsonl", "unreadable\n", 0000);
        }
        write_text(dir + "/requests/abababababab.log",
                   "time=2026-12-14T08:00:00Z level=INFO msg=\"started\" component=workspaced op=exec\n"
                   "the tool said echo s3cret twice, echo s3cret\n",
                   0640);
        write_text(dir + "/projects/alpha.json",
                   "{\"file\":\"version: 1\\nproject: alpha\\npath: " + src + "\\n\","
                   "\"epoch\":1,\"down\":false,\"owner\":1000,\"kind\":\"git\"}\n",
                   0600);
    }
};

struct ChildRun {
    int exit_code = -1;
    std::string out;
    std::string err;
};

/// request_child runs the request child on ARGV with F.dir's audit log and
/// projects and ID as the daemon's request id (BUILD_SNAPSHOTTER_REQUEST), as
/// the server starts it.
ChildRun request_child(const Fixture &f, const std::string &id, const std::vector<std::string> &argv) {
    ChildRun run;
    const std::string config = f.root + "/config.json";
    const std::string previous = f.unreadable_previous ? "  \"previous_log_file\": \"" + f.dir + "/previous-audit.jsonl\",\n" : "";
    write_text(config,
               "{\n"
               "  \"root\": \"" + f.root + "/root\",\n"
               "  \"socket\": \"" + f.root + "/s/plugin.sock\",\n"
               "  \"state\": \"" + f.root + "/state\",\n"
               "  \"view\": \"" + f.root + "/view\",\n"
               "  \"log_file\": \"" + f.dir + "/audit.jsonl\",\n" + previous +
               "  \"log_max_bytes\": 3000,\n"
               "  \"log_keep\": 4,\n"
               "  \"min_free_bytes\": 0,\n"
               "  \"max_backend_bytes\": 0,\n"
               "  \"user_quota\": \"off\",\n"
               "  \"projects\": \"" + f.dir + "/projects\",\n"
               "  \"control\": \"" + f.root + "/s/control.sock\",\n"
               "  \"project_paths\": [\n    \"" + f.root + "/src\"\n  ],\n"
               "  \"checkpoint_depth\": 2,\n"
               "  \"maintenance_every\": 1,\n"
               "  \"lock_timeout_seconds\": 1,\n"
               "  \"publication_wait_seconds\": 1,\n"
               "  \"sweep_timeout_seconds\": 1,\n"
               "  \"reap_interval_seconds\": 1,\n"
               "  \"cleanup_timeout_seconds\": 1,\n"
               "  \"max_clients\": 1,\n"
               "  \"max_clients_per_uid\": 1,\n"
               "  \"request_timeout_seconds\": 1\n"
               "}\n",
               0600);
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
        return run;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        return run;
    }
    if (pid == 0) {
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        ::setenv("BUILD_SNAPSHOTTER_CONFIG", config.c_str(), 1);
        ::setenv("BUILD_SNAPSHOTTER_REQUEST", id.c_str(), 1);
        ::unsetenv("BUILD_SNAPSHOTTER_REQUEST_QUIET");
        ::unsetenv("BUILD_SNAPSHOTTER_REQUEST_NESTED");
        std::vector<char *> args;
        args.push_back(const_cast<char *>(WS_CONTROL));
        args.push_back(const_cast<char *>("--request"));
        for (const std::string &a : argv) {
            args.push_back(const_cast<char *>(a.c_str()));
        }
        args.push_back(nullptr);
        ::execv(WS_CONTROL, args.data());
        ::_exit(127);
    }
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    auto drain = [](int fd) {
        std::string text;
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                break;
            }
            text.append(buf, static_cast<std::size_t>(n));
        }
        return text;
    };
    run.out = drain(out_pipe[0]);
    run.err = drain(err_pipe[0]);
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    run.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return run;
}

std::vector<std::string> split_lines(const std::string &text) {
    std::vector<std::string> lines;
    std::size_t begin = 0;
    while (begin < text.size()) {
        const auto nl = text.find('\n', begin);
        lines.push_back(text.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin));
        begin = nl == std::string::npos ? text.size() : nl + 1;
    }
    return lines;
}
/// The recording daemon's request id: the 12-hex value after "request=" in
/// the golden's stderr (every record of the request carries it).
std::string golden_request_id(const std::string &golden_in) {
    // The recording daemon's id: reply.request's value, which readAudit's
    // records and the banner both carry.
    for (const std::string &line : split_lines(golden_in)) {
        if (!line.starts_with("reply.request: ")) {
            continue;
        }
        const std::string id = line.substr(15);
        if (id.size() == 12 && std::all_of(id.begin(), id.end(), [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            })) {
            return id;
        }
    }
    return {};
}


/// The argv line of one golden, split on spaces.
std::vector<std::string> golden_argv(const std::string &golden) {
    std::vector<std::string> words;
    for (const std::string &line : split_lines(golden)) {
        if (!line.starts_with("argv: ")) {
            continue;
        }
        std::string word;
        for (std::size_t i = 6; i <= line.size(); ++i) {
            if (i == line.size() || line[i] == ' ') {
                if (!word.empty()) {
                    words.push_back(word);
                    word.clear();
                }
            } else {
                word.push_back(line[i]);
            }
        }
    }
    return words;
}

/// The stdout or stderr block of a golden as its lines (the block's two-space
/// indent removed). A one-line value is the same one line.
std::vector<std::string> golden_block(const std::string &golden, const std::string &key) {
    std::vector<std::string> out;
    bool in_block = false;
    for (const std::string &line : split_lines(golden)) {
        if (line.starts_with(key + ": ")) {
            const std::string value = line.substr(key.size() + 2);
            if (value != "|") {
                if (!value.empty()) {
                    out.push_back(value);
                }
                return out;
            }
            in_block = true;
            continue;
        }
        if (!in_block) {
            continue;
        }
        if (!line.starts_with("  ")) {
            break;
        }
        out.push_back(line.substr(2));
    }
    return out;
}

/// replace_volatile blanks a run's own values in one line the way the Go
/// corpus blanks them (protocol_corpus_test.go corpusNormalize): the temp
/// directory, the request id, and exactly `time`/`pid`/`invocation`
/// attributes and object fields.
std::string replace_volatile_line(std::string line, const std::string &dir, const std::string &request_id) {
    const auto replace_all = [&line](const std::string &from, const std::string &to) {
        if (from.empty()) {
            return;
        }
        for (std::size_t at = 0; (at = line.find(from, at)) != std::string::npos;) {
            line.replace(at, from.size(), to);
            at += to.size();
        }
    };
    replace_all(dir, "<tmpdir>");
    replace_all(request_id, "<request-id>");
    // The slog text record starts with its time: "time=<t> level=ERROR ...".
    if (line.starts_with("time=")) {
        const auto space = line.find(' ');
        if (space != std::string::npos) {
            line.replace(0, space, "time=<time>");
        }
    }
    for (const char *key : {"time", "pid", "invocation"}) {
        const std::string json_prefix = std::string("\"") + key + "\":";
        for (std::size_t at = 0; (at = line.find(json_prefix, at)) != std::string::npos;) {
            std::size_t stop = at + json_prefix.size();
            if (stop < line.size() && line[stop] == '"') {
                ++stop;
                while (stop < line.size() && line[stop] != '"') {
                    ++stop;
                }
                ++stop;
            } else {
                while (stop < line.size() && line[stop] != ',' && line[stop] != '}') {
                    ++stop;
                }
            }
            line.replace(at, stop - at, json_prefix + "\"<" + std::string(key) + ">\"");
            at += json_prefix.size() + std::string(key).size() + 4;
        }
        const std::string text_prefix = std::string(" ") + key + "=";
        for (std::size_t at = 0; (at = line.find(text_prefix, at)) != std::string::npos;) {
            std::size_t stop = at + text_prefix.size();
            if (stop < line.size() && line[stop] == '"') {
                ++stop;
                while (stop < line.size() && line[stop] != '"') {
                    ++stop;
                }
                ++stop;
            } else {
                while (stop < line.size() && line[stop] != ' ') {
                    ++stop;
                }
            }
            line.replace(at, stop - at, text_prefix + "<" + std::string(key) + ">");
            at += text_prefix.size() + std::string(key).size() + 2;
        }
    }
    return line;
}

std::vector<std::string> replace_volatile(const std::vector<std::string> &lines, const std::string &dir,
                                          const std::string &request_id) {
    std::vector<std::string> out;
    for (const std::string &line : lines) {
        out.push_back(replace_volatile_line(line, dir, request_id));
    }
    return out;
}

std::string joined(const std::vector<std::string> &got, const std::vector<std::string> &want) {
    std::string text;
    for (const std::string &line : got) {
        text += "got  " + line + "\n";
    }
    for (const std::string &line : want) {
        text += "want " + line + "\n";
    }
    return text;
}

// The Go daemon's answers over this fixture (tests/protocol/w7d, recorded from
// this tree's internal/engine with `go build -tags testhooks`), each run here
// by the request child over a copy of the fixture.
TEST(ExplainPort, MatchesTheGoDaemonOnTheSameFixture) {
    ws::test::TempDir tmp;
    ASSERT_FALSE(tmp.path().empty());
    const std::string harness = std::string(WS_PROTOCOL) + "/w7d/";
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"config-project", "aaaaaaaaaaaa"},        {"config-absent", "aaaaaaaaaaab"},
        {"config-empty", "aaaaaaaaaaac"},          {"config-project-stored", "aaaaaaaaaaad"},
        {"logs-missing", "aaaaaaaaaaae"},          {"logs-old", "aaaaaaaaaaaf"},
        {"logs-transcript", "aaaaaaaaaaa0"},       {"logs-full-argv", "aaaaaaaaaaa1"},
        {"logs-project", "aaaaaaaaaaa2"},          {"logs-previous-unreadable", "aaaaaaaaaaa3"},
        {"logs-legacy-ref", "aaaaaaaaaaa4"},        {"explain-finished", "aaaaaaaaaaa5"},
        {"explain-refused", "aaaaaaaaaaa6"},         {"explain-unknown", "aaaaaaaaaaa7"},
        {"explain-malformed", "aaaaaaaaaaa8"},       {"explain-full-argv", "aaaaaaaaaaa9"},
        {"explain-full-unknown", "aaaaaaaaaa16"},     {"explain-transcript", "aaaaaaaaaa10"},      {"explain-missing-command", "aaaaaaaaaa11"},
        {"explain-missing-args", "aaaaaaaaaa12"},    {"explain-empty-argv-redaction", "aaaaaaaaaa13"},
        {"explain-full-unreadable", "aaaaaaaaaa14"}, {"explain-full-malformed", "aaaaaaaaaa15"},
    };
    int equal = 0;
    for (const auto &[name, request_id] : cases) {
        // The recording's own root, as the goldens name it: the fixture bytes
        // are recorded with that root (kRecordedRoot), and every path read back
        // is this run's copy of it.
        std::string golden = read_text(harness + name + ".golden");
        for (std::size_t at = 0; (at = golden.find(kRecordedRoot)) != std::string::npos;) {
            golden.replace(at, std::string(kRecordedRoot).size(), tmp.path());
        }
        ASSERT_FALSE(golden.empty()) << "missing " << harness << name << ".golden";
        const std::vector<std::string> argv = golden_argv(golden);
        ASSERT_FALSE(argv.empty()) << name;
        const Fixture f(tmp.path(), name);
        const ChildRun run = request_child(f, request_id, argv);
        std::string exit = "-1";
        for (const std::string &line : split_lines(golden)) {
            if (line.starts_with("reply.exit: ")) {
                exit = line.substr(12);
            }
        }
        // The golden holds the recording daemon's own request id: blank it
        // too, or it survives beside this child's.
        const std::string golden_id = golden_request_id(golden);
        // The recording's id is the run's own value wherever it stands (this
        // fixture has one record id, 0123456789ab); the id a case looks up
        // (5f5f5f5f5f5f) is the request's argument and stays.
        std::string golden_text = golden;
        for (std::size_t at = 0; !golden_id.empty() && (at = golden_text.find(golden_id, at)) != std::string::npos;) {
            golden_text.replace(at, golden_id.size(), "<request-id>");
            at += 12;
        }
        // The golden is recorded over one directory; every path in it is this
        // run's copy of it: <tmpdir> (already the recording's own root) and
        // that root with its own name are both this run's.
        std::vector<std::string> want_out = golden_block(golden_text, "stdout");
        std::vector<std::string> want_err = golden_block(golden_text, "stderr");
        for (std::vector<std::string> *block : {&want_out, &want_err}) {
            for (std::string &line : *block) {
                for (std::size_t at = 0; (at = line.find("<tmpdir>")) != std::string::npos;) {
                    line.replace(at, 8, tmp.path());
                }
            }
        }
        const std::vector<std::string> out_want =
            replace_volatile(replace_volatile(want_out, f.dir, golden_id), f.dir, request_id);
        const std::vector<std::string> err_want =
            replace_volatile(replace_volatile(want_err, f.dir, golden_id), f.dir, request_id);
        const std::vector<std::string> out_got = replace_volatile(split_lines(run.out), f.dir, request_id);
        const std::vector<std::string> err_got = replace_volatile(split_lines(run.err), f.dir, request_id);
        const std::vector<std::string> audit_want = replace_volatile(golden_block(golden_text, "audit"), f.dir, request_id);
        const std::vector<std::string> audit_got = replace_volatile(split_lines(read_text(f.dir + "/audit.jsonl")), f.dir, request_id);
        const int want_exit = std::stoi(exit);
        EXPECT_EQ(run.exit_code, want_exit) << name;
        EXPECT_EQ(out_got, out_want) << name << " stdout\n" << joined(out_got, out_want);
        EXPECT_EQ(err_got, err_want) << name << " stderr\n" << joined(err_got, err_want);
        if (!audit_want.empty()) {
            EXPECT_EQ(audit_got, audit_want) << name << " audit\n" << joined(audit_got, audit_want);
        }
        if (run.exit_code == want_exit && out_got == out_want && err_got == err_want &&
            (audit_want.empty() || audit_got == audit_want)) {
            ++equal;
        }
    }
    EXPECT_EQ(equal, static_cast<int>(cases.size())) << "cases equal to the Go daemon";
}

} // namespace

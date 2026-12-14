// SPDX-License-Identifier: GPL-2.0-or-later
//
// See control_sweep.hpp. The order is main.go dispatch's:
//   - the command's own flags (main.go:333-355): -config, -apply,
//     -everything; a bad flag is exit 2 with Go's flag text and usage;
//   - the config (main.go:364-372) and the state format (main.go:390-404);
//   - the store (main.go:612-616): a store that does not open is Go's
//     "open snapshot store <root>: <err>";
//   - the sweep and the result line (main.go:537-546);
//   - the failure, logged on stderr before the exit status is chosen
//     (main.go:409-418, 185-200: usage 2, refusal 75, else 1).
//
// The sweep runs as the request child, which is the daemon's own process tree:
// it reaches the store and the state the daemon owns, exactly as Go's
// request-supervisor child does.

#include "core/control_sweep.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/control_config.hpp"
#include "core/control_protocol.hpp"
#include "core/gc_sweep.hpp"
#include "core/path_util.hpp"
#include "core/snapstore.hpp"
#include "core/sysx.hpp"
#include "sys/stdfs.hpp"

namespace ws {

namespace {

// The program name a service command reports (main.go:174-179): the request
// child is the daemon, so its lines say workspaced.
constexpr std::string_view kProgram = "workspaced";

// The state format this release reads (identity.go stateFormatVersion).
constexpr int kStateFormatVersion = 1;

// exitCode (main.go:185-200): usageError 2, refusal 75, else 1.
enum class ErrorKind { Usage, Refusal, Failure };

struct Fault {
    ErrorKind kind = ErrorKind::Failure;
    std::string text;
};

int exit_code_of(const Fault &fault) {
    switch (fault.kind) {
    case ErrorKind::Usage:
        return control::kExitUsage;
    case ErrorKind::Refusal:
        return control::kExitTempfail;
    case ErrorKind::Failure:
        break;
    }
    return control::kExitFailure;
}

// newID's 12-hex prefix (ops.go newID; setupLogging's invocation = newID()[:12]).
std::string new_invocation_id() {
    std::random_device device;
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (int i = 0; i < 6; ++i) {
        const unsigned value = static_cast<unsigned>(device()) & 0xff;
        out.push_back(kHex[value >> 4]);
        out.push_back(kHex[value & 0x0f]);
    }
    return out;
}

// The usage text a flag error ends with (flag.ContinueOnError prints it after
// the error; usageText names programName twice).
std::string usage_text() {
    std::string out = "usage: " + std::string(kProgram) + " COMMAND [flags] [arguments]\n";
    out += "run `" + std::string(kProgram) + " help` for the commands\n";
    return out;
}

// time.Now() as slog's TextHandler writes it: RFC 3339 with milliseconds in
// the host's zone (log/slog TextHandler's appendTime).
std::string slog_time() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    std::tm local {};
    ::localtime_r(&seconds, &local);
    char date[64];
    std::strftime(date, sizeof date, "%Y-%m-%dT%H:%M:%S", &local);
    char zone[16];
    std::strftime(zone, sizeof zone, "%z", &local);
    std::string offset(zone);
    if (offset.size() == 5) {
        offset.insert(3, ":"); // Go prints -07:00; strftime's %z is -0700
    }
    char out[96];
    std::snprintf(out, sizeof out, "%s.%03lld%s", date, static_cast<long long>(millis), offset.c_str());
    return out;
}

// slog.TextHandler's quoting (needsQuoting): a bare token when every
// byte is printable ASCII except space, '=', '"' and the escaping set; else
// strconv.Quote's text.
std::string slog_value(std::string_view value) {
    bool bare = !value.empty();
    for (unsigned char ch : value) {
        if (ch < 0x20 || ch >= 0x7f || ch == ' ' || ch == '=' || ch == '"' || ch == '\\') {
            bare = false;
            break;
        }
    }
    return bare ? std::string(value) : control::go_quote(value);
}

// One slog text record as this command writes it (ops.go:63-67 newLogger,
// ops.go:137 redactingHandler): time, level, msg, the logger's component/op/
// request, then invocation and pid, then the record's own attributes.
std::string slog_line(std::string_view level, const std::string &message, const std::string &request,
                      const std::string &invocation,
                      const std::vector<std::pair<std::string, std::string>> &attrs) {
    std::string out = "time=" + slog_time() + " level=" + std::string(level) + " msg=" + slog_value(message);
    out += " component=" + slog_value(kProgram);
    out += " op=" + slog_value("sweep");
    if (!request.empty()) {
        out += " request=" + slog_value(request);
    }
    out += " invocation=" + slog_value(invocation);
    out += " pid=" + std::to_string(static_cast<long>(::getpid()));
    for (const auto &[key, value] : attrs) {
        out += " " + key + "=" + slog_value(value);
    }
    out += "\n";
    return out;
}

// The flags `sweep` accepts (main.go:333-337): -config, -apply, -everything.
struct SweepFlags {
    std::string config;
    bool apply = false;
    bool everything = false;
    std::vector<std::string> positional;
};

// flag.FlagSet.Parse with ContinueOnError: what it prints before the usage
// (FLAG_STDERR) and the error it returns.
std::expected<SweepFlags, Fault> parse_sweep_flags(const std::vector<std::string> &args, std::string &flag_stderr) {
    SweepFlags out;
    bool positional_only = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (positional_only || arg.size() < 2 || arg[0] != '-') {
            out.positional.push_back(arg);
            continue;
        }
        if (arg == "--") {
            positional_only = true;
            continue;
        }
        std::string name = arg.substr(arg.starts_with("--") ? 2 : 1);
        std::string value;
        bool has_value = false;
        if (const auto eq = name.find('='); eq != std::string::npos) {
            value = name.substr(eq + 1);
            name = name.substr(0, eq);
            has_value = true;
        }
        if (name == "apply" || name == "everything") {
            if (has_value) {
                flag_stderr = "invalid boolean value " + control::go_quote(value) + " for -" + name +
                              ": parse error\n";
                return std::unexpected(Fault{ErrorKind::Usage, "sweep: invalid boolean value for -" + name});
            }
            (name == "apply" ? out.apply : out.everything) = true;
            continue;
        }
        if (name == "config") {
            if (!has_value) {
                if (i + 1 >= args.size()) {
                    flag_stderr = "flag needs an argument: -config\n";
                    return std::unexpected(Fault{ErrorKind::Usage, "sweep: flag needs an argument: -config"});
                }
                value = args[++i];
            }
            out.config = value;
            continue;
        }
        flag_stderr = "flag provided but not defined: -" + name + "\n";
        return std::unexpected(Fault{ErrorKind::Usage, "sweep: flag provided but not defined: -" + name});
    }
    return out;
}

// checkStateFormat (identity.go:83-113): <state>/format_version, a missing
// file being format 1, a version other than this release's a refusal.
std::expected<void, Fault> check_state_format(const ControlConfig &cfg) {
    const std::string path = join_path(cfg.state, "format_version");
    auto read = ovl::sys::stdfs::read_to_string(path);
    if (!read) {
        if (read.error() == ENOENT) {
            return {};
        }
        return std::unexpected(Fault{ErrorKind::Failure,
                                     "state format: read " + path + ": " + ovl::sys::stdfs::io_error_text(read.error())});
    }
    std::string text = *read;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ' || text.back() == '\t')) {
        text.pop_back();
    }
    char *end = nullptr;
    errno = 0;
    const long found = std::strtol(text.c_str(), &end, 10);
    if (end == text.c_str() || *end != '\0' || errno != 0 || found < 1) {
        return std::unexpected(Fault{ErrorKind::Failure,
                                     "state format: unsupported state format version " + control::go_quote(text) +
                                         "; this release reads " + std::to_string(kStateFormatVersion)});
    }
    if (found > kStateFormatVersion) {
        return std::unexpected(Fault{ErrorKind::Failure,
                                     "state format: unsupported state format version " + std::to_string(found) +
                                         "; this release reads " + std::to_string(kStateFormatVersion)});
    }
    if (found < kStateFormatVersion) {
        return std::unexpected(Fault{ErrorKind::Refusal, "state format " + std::to_string(found) +
                                                             " predates this release's format " +
                                                             std::to_string(kStateFormatVersion) +
                                                             ": the daemon migrates it at its start"});
    }
    return {};
}

} // namespace

ControlSweepRun control_sweep_run(const std::vector<std::string> &argv, long peer_uid) {
    ControlSweepRun run;
    (void)peer_uid; // check_request's allow-list is the uid check (daemon.go:133-139)
    std::vector<std::string> args(argv.size() > 1 ? std::vector<std::string>(argv.begin() + 1, argv.end())
                                                  : std::vector<std::string>());
    // The id line on stderr, unless the request is quiet (ops.go:99-107).
    const std::string request = sysx::get_env(control::kRequestEnv);
    if (!request.empty() && sysx::get_env(control::kRequestQuietEnv) != "1") {
        run.stderr_text += std::string(kProgram) + ": request " + request + " (explain: " + std::string(kProgram) +
                            " explain " + request + ")\n";
    }
    const std::string invocation = new_invocation_id();
    auto fail = [&](const Fault &fault) {
        const int code = exit_code_of(fault);
        run.stderr_text += slog_line("ERROR", fault.text, request, invocation,
                                     {{"exit", std::to_string(code)}});
        run.code = code;
        return run;
    };

    std::string flag_stderr;
    auto flags = parse_sweep_flags(args, flag_stderr);
    if (!flags) {
        run.stderr_text += flag_stderr;
        run.stderr_text += usage_text();
        return fail(flags.error());
    }
    // The config (main.go:364-372): a load failure is a usage error (Go's
    // loadConfig answers usageError).
    auto cfg = load_control_config(flags->config);
    if (!cfg) {
        return fail(Fault{ErrorKind::Usage, cfg.error()});
    }
    if (auto format = check_state_format(*cfg); !format) {
        return fail(format.error());
    }
    // The store (main.go:612-616): a store that does not open is a failure
    // before the sweep runs, and there is no result line.
    if (auto store = SnapshotStore::open_shared(cfg->root); !store) {
        return fail(Fault{ErrorKind::Failure,
                          "open snapshot store " + cfg->root + ": " + (store.error().text.empty() ? IoError{store.error().errno_value}.to_string() : store.error().text)});
    }
    // The sweep and the result line (main.go:540-546). A caller that does not
    // read its stdout cannot hold a lock: the names go out after the sweep
    // released the maintenance lock, which is also where Go prints them.
    GcSweepConfig sweep_cfg;
    sweep_cfg.root = cfg->root;
    sweep_cfg.state = cfg->state;
    sweep_cfg.projects = cfg->projects;
    sweep_cfg.protect = cfg->protect;
    const int timeout_s = cfg->sweep_timeout_seconds;
    const auto stop_at = std::chrono::system_clock::now() + std::chrono::seconds(timeout_s);
    const auto lock_timeout = std::chrono::milliseconds(static_cast<long long>(cfg->lock_timeout_seconds) * 1000);
    auto swept =
        gc_sweep(sweep_cfg, flags->positional, flags->apply, flags->everything, stop_at, timeout_s, lock_timeout);
    const GcSweepResult result = swept ? *swept : GcSweepResult{};
    char line[256];
    std::snprintf(line, sizeof line, "kept=%d eligible=%d removed=%d failed=%d left=%d leases_removed=%d apply=%s\n",
                  result.kept, result.eligible, result.removed, result.failed, result.left, result.leases_removed,
                  flags->apply ? "true" : "false");
    run.stdout_text += line;
    if (swept) {
        run.code = 0;
        return run;
    }
    // Past sweep_timeout_seconds the sweep is Go's refusal (exit 75); any
    // other failure is exit 1 (main.go:185-200).
    const ErrorKind kind =
        gc_sweep_timeout_seconds(swept.error().text) ? ErrorKind::Refusal : ErrorKind::Failure;
    return fail(Fault{kind, swept.error().to_string()});
}

} // namespace ws

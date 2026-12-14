// SPDX-License-Identifier: GPL-2.0-or-later
//
// The operator and client commands of main.go's dispatch this slice adds:
// pause, resume, generation, project, check-state, journal-points and init.
// Each is Go's own function ported literally:
//
//   pause/resume    main.go:493-507 over state/paused (writeAtomic, os.Remove),
//                   the "admission paused"/"admission resumed" records.
//   generation      main.go:445, project.go printGeneration: the snapshot of
//                   the nearest first-parent ancestor of the published line in
//                   the project's epoch (git_base.go generationOf, kindOf).
//   project         main.go:447, project.go projectCommand: one record's
//                   fields, or every stored project's name.
//   check-state     main.go:443, statefmt.go printCheckState.
//   journal-points  main.go:264, journalpoints.go printJournalPoints: the whole
//                   table of the Go release, in its order (core/journal_points).
//   init            config.go initPipeline, its Config.validate sentences, the
//                   directories it makes and its one JSON document.
//
// The flag words are read with Go's flag package statements (parseOne, failf,
// defaultUsage/PrintDefaults, strconv.Unquote for the value it quotes).

#include "core/commands.hpp"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/audit.hpp"
#include "core/control_sweep.hpp"
#include "core/git_source.hpp"
#include "core/identity.hpp"
#include "core/json_go.hpp"
#include "core/journal_points.hpp"
#include "core/path_util.hpp"
#include "core/project.hpp"
#include "core/project_claim.hpp"
#include "core/store_loss.hpp"
#include "core/sysx.hpp"
#include "sys/stdfs.hpp"

namespace ws::commands {
namespace {

constexpr int kExitUsage = 2;
constexpr int kExitFailure = 1;
constexpr std::string_view kConfigEnv = "BUILD_SNAPSHOTTER_CONFIG";
constexpr std::string_view kDefaultControl = "/run/overlayfs-pipeline/control.sock";

void write_fd(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        auto n = ovl::sys::write(fd, bytes);
        if (!n || *n == 0) {
            return;
        }
        bytes.remove_prefix(*n);
    }
}

// ---- Go's statements these commands keep -------------------------------------

/// strings.TrimSpace (Go's ASCII fast path and the White_Space set) and, as
/// the flag values are not trimmed, only the pause reason uses it.
std::string trimmed(std::string_view text) { return trim_space(text); }

/// filepath.IsAbs && filepath.Clean(path) == path && path != "/" (main.go
/// absolute). filepath.Clean is evaluated textually, as Go's is.
std::string go_clean(std::string_view path) {
    if (path.empty()) {
        return ".";
    }
    std::string rooted;
    std::string rest;
    if (path[0] == '/') {
        rooted = "/";
        rest = std::string(path.substr(1));
    } else {
        rest = std::string(path);
    }
    std::vector<std::string> parts;
    std::size_t at = 0;
    while (at <= rest.size()) {
        const auto slash = rest.find('/', at);
        const std::string elem = rest.substr(at, slash == std::string::npos ? std::string::npos : slash - at);
        if (elem == "..") {
            if (!parts.empty() && parts.back() != "..") {
                parts.pop_back();
            } else if (rooted.empty()) {
                parts.push_back(elem);
            }
        } else if (!elem.empty() && elem != ".") {
            parts.push_back(elem);
        }
        if (slash == std::string::npos) {
            break;
        }
        at = slash + 1;
    }
    std::string out = rooted;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) {
            out.push_back('/');
        }
        out += parts[i];
    }
    return out.empty() ? "." : out;
}

bool absolute_path(std::string_view path) {
    return !path.empty() && path[0] == '/' && go_clean(path) == path && path != "/";
}

/// filepath.Join(DIR, ELEM) for one element (path.Join's clean, as Go's
/// filepath.Join cleans).
std::string go_join(std::string_view dir, std::string_view elem) { return join_path(dir, elem); }

/// filepath.Base.
std::string base_of(std::string_view path) {
    if (path.empty()) {
        return ".";
    }
    std::string trimmed_path(path);
    while (trimmed_path.size() > 1 && trimmed_path.back() == '/') {
        trimmed_path.pop_back();
    }
    if (trimmed_path == "/") {
        return "/";
    }
    const auto slash = trimmed_path.rfind('/');
    return slash == std::string::npos ? trimmed_path : trimmed_path.substr(slash + 1);
}

/// filepath.Dir.
std::string dir_of(std::string_view path) {
    if (path.empty()) {
        return ".";
    }
    std::string trimmed_path(path);
    while (trimmed_path.size() > 1 && trimmed_path.back() == '/') {
        trimmed_path.pop_back();
    }
    const auto slash = trimmed_path.rfind('/');
    if (slash == std::string::npos) {
        return ".";
    }
    const std::string dir = trimmed_path.substr(0, slash + 1);
    return go_clean(dir);
}

// ---- Go's flag package -------------------------------------------------------

/// formatFlagUsage's " (default ...)": a non-zero default is named, a string
/// one quoted as %q, a number bare (flag.PrintDefaults).
enum class FlagType { String, Int, Int64, Uint64, List };

struct FlagSpec {
    std::string name;
    FlagType type = FlagType::String;
    std::string usage;
    std::string default_text;
    bool has_default = false;
    std::string *dest_string = nullptr;
    int64_t *dest_int = nullptr;
    uint64_t *dest_uint = nullptr;
    std::vector<std::string> *dest_list = nullptr;
};

struct FlagSet {
    std::string name;
    std::vector<FlagSpec> flags;
    std::vector<std::string> positional;

    FlagSpec &define(std::string flag_name, FlagType type, std::string usage) {
        flags.push_back(FlagSpec{std::move(flag_name), type, std::move(usage), {}, false, nullptr, nullptr, nullptr,
                                 nullptr});
        return flags.back();
    }

    std::string usage_text() const {
        std::vector<const FlagSpec *> sorted;
        for (const FlagSpec &f : flags) {
            sorted.push_back(&f);
        }
        std::stable_sort(sorted.begin(), sorted.end(),
                         [](const FlagSpec *a, const FlagSpec *b) { return a->name < b->name; });
        std::string out = name.empty() ? "Usage:\n" : "Usage of " + name + ":\n";
        for (const FlagSpec *f : sorted) {
            const char *type = "";
            switch (f->type) {
            case FlagType::String: type = "string"; break;
            case FlagType::Int:
            case FlagType::Int64: type = "int"; break;
            case FlagType::Uint64: type = "uint"; break;
            case FlagType::List: type = "value"; break;
            }
            std::string row = "  -" + f->name;
            if (type[0] != '\0') {
                row += " ";
                row += type;
            }
            if (row.size() <= 4) {
                row.push_back('\t');
            } else {
                row += "\n    \t";
            }
            std::string usage = f->usage;
            std::size_t at = 0;
            while ((at = usage.find('\n', at)) != std::string::npos) {
                usage.replace(at, 1, "\n    \t");
                at += 6;
            }
            row += usage;
            if (f->has_default) {
                row += " (default " + f->default_text + ")";
            }
            out += row + "\n";
        }
        return out;
    }

    std::string failf(const std::string &message) {
        write_fd(STDERR_FILENO, usage_text());
        return message;
    }

    /// strconv.ParseInt(base 10, 64): Go's flag package reports every failure
    /// as errParse ("parse error").
    static bool parse_int(std::string_view text, int64_t &out) {
        std::size_t at = 0;
        bool negative = false;
        if (!text.empty() && (text[0] == '+' || text[0] == '-')) {
            negative = text[0] == '-';
            at = 1;
        }
        if (at >= text.size()) {
            return false;
        }
        uint64_t acc = 0;
        for (; at < text.size(); ++at) {
            if (text[at] < '0' || text[at] > '9') {
                return false;
            }
            const uint64_t digit = static_cast<uint64_t>(text[at] - '0');
            if (acc > (UINT64_MAX - digit) / 10) {
                return false;
            }
            acc = acc * 10 + digit;
        }
        if (negative) {
            if (acc > static_cast<uint64_t>(INT64_MAX) + 1) {
                return false;
            }
            out = static_cast<int64_t>(0 - acc);
        } else {
            if (acc > static_cast<uint64_t>(INT64_MAX)) {
                return false;
            }
            out = static_cast<int64_t>(acc);
        }
        return true;
    }

    /// strconv.ParseUint(base 10, 64): a leading '-' is a syntax error, a
    /// leading '+' allowed.
    static bool parse_uint(std::string_view text, uint64_t &out) {
        std::size_t at = 0;
        if (!text.empty() && text[0] == '-') {
            return false;
        }
        if (!text.empty() && text[0] == '+') {
            at = 1;
        }
        if (at >= text.size()) {
            return false;
        }
        uint64_t acc = 0;
        for (; at < text.size(); ++at) {
            if (text[at] < '0' || text[at] > '9') {
                return false;
            }
            const uint64_t digit = static_cast<uint64_t>(text[at] - '0');
            if (acc > (UINT64_MAX - digit) / 10) {
                return false;
            }
            acc = acc * 10 + digit;
        }
        out = acc;
        return true;
    }

    /// Go's Value.Set on this flag: the failure text, "" on success.
    static std::string set_value(const FlagSpec &spec, const std::string &value) {
        switch (spec.type) {
        case FlagType::String:
            *spec.dest_string = value;
            return {};
        case FlagType::Int:
        case FlagType::Int64:
            return parse_int(value, *spec.dest_int) ? "" : "parse error";
        case FlagType::Uint64:
            return parse_uint(value, *spec.dest_uint) ? "" : "parse error";
        case FlagType::List:
            spec.dest_list->push_back(value);
            return {};
        }
        return {};
    }

    /// flag.FlagSet.Parse: the flags up to the first word that is not one; the
    /// rest are the positional arguments. A failure prints the failure line and
    /// the usage on stderr (failf) and returns its exit: a command states a
    /// usageError (2).
    std::optional<int> parse(const std::vector<std::string> &args) {
        std::size_t at = 0;
        while (at < args.size()) {
            const std::string &s = args[at];
            if (s.size() < 2 || s[0] != '-') {
                break;
            }
            std::size_t minuses = 1;
            if (s[1] == '-') {
                minuses = 2;
                if (s.size() == 2) { // "--" terminates the flags
                    ++at;
                    break;
                }
            }
            std::string flag_name = s.substr(minuses);
            if (flag_name.empty() || flag_name[0] == '-' || flag_name[0] == '=') {
                write_fd(STDERR_FILENO, failf("bad flag syntax: " + s) + "\n");
                return kExitUsage;
            }
            ++at;
            bool has_value = false;
            std::string value;
            for (std::size_t i = 1; i < flag_name.size(); ++i) { // '=' cannot be first
                if (flag_name[i] == '=') {
                    value = flag_name.substr(i + 1);
                    has_value = true;
                    flag_name = flag_name.substr(0, i);
                    break;
                }
            }
            const FlagSpec *spec = nullptr;
            for (const FlagSpec &f : flags) {
                if (f.name == flag_name) {
                    spec = &f;
                    break;
                }
            }
            if (spec == nullptr) {
                write_fd(STDERR_FILENO, failf("flag provided but not defined: -" + flag_name) + "\n");
                return kExitUsage;
            }
            if (!has_value && at < args.size()) {
                has_value = true;
                value = args[at];
                ++at;
            }
            if (!has_value) {
                write_fd(STDERR_FILENO, failf("flag needs an argument: -" + flag_name) + "\n");
                return kExitUsage;
            }
            if (const std::string err = set_value(*spec, value); !err.empty()) {
                write_fd(STDERR_FILENO,
                         failf("invalid value " + go_rune_quote(value) + " for flag -" + flag_name + ": " + err) +
                             "\n");
                return kExitUsage;
            }
        }
        positional.assign(args.begin() + static_cast<std::ptrdiff_t>(at), args.end());
        return std::nullopt;
    }
};

/// configFlag (config.go:234): the -config flag every command but init and
/// journal-points defines.
void config_flag(FlagSet &flags, std::string &value) {
    FlagSpec &spec = flags.define("config", FlagType::String, "pipeline config file (default $" + std::string(kConfigEnv) + ")");
    spec.dest_string = &value;
}

/// The configuration path main.go resolves (config.go loadConfig): -config, or
/// $BUILD_SNAPSHOTTER_CONFIG.
std::string config_path_of(const std::string &flag_value) {
    if (!flag_value.empty()) {
        return flag_value;
    }
    return sysx::get_env(kConfigEnv);
}

// ---- slog records main.go:134 writes -----------------------------------------

enum class ErrorKind { Usage, Refusal, Failure };

int exit_code_of(ErrorKind kind) {
    switch (kind) {
    case ErrorKind::Usage:
        return kExitUsage;
    case ErrorKind::Refusal:
        return 75;
    case ErrorKind::Failure:
        break;
    }
    return kExitFailure;
}

/// time.Now() as slog's TextHandler writes it: RFC 3339 with milliseconds in
/// the host's zone. The shape control_sweep.cpp's records use.
std::string slog_time_now() {
    const auto now = sysx::realtime_clock();
    std::tm local {};
    const time_t seconds = static_cast<time_t>(now.sec);
    ::localtime_r(&seconds, &local);
    char date[64];
    std::strftime(date, sizeof date, "%Y-%m-%dT%H:%M:%S", &local);
    char zone[16];
    std::strftime(zone, sizeof zone, "%z", &local);
    std::string offset(zone);
    if (offset.size() == 5) {
        offset.insert(3, ":");
    }
    char out[128];
    std::snprintf(out, sizeof out, "%s.%03lld%s", date, static_cast<long long>(now.nsec / 1000000), offset.c_str());
    return out;
}

/// needsQuoting (slog TextHandler): bare, or strconv.Quote's text.
std::string slog_value(std::string_view value) {
    bool bare = !value.empty();
    for (const char ch : value) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c >= 0x7f || c == ' ' || c == '=' || c == '"' || c == '\\') {
            bare = false;
            break;
        }
    }
    return bare ? std::string(value) : go_rune_quote(value);
}

/// newID()[:12] (ops.go setupLogging invocationID): 12 lowercase hex.
std::string new_invocation_id() { return new_id().substr(0, 12); }

/// One slog text record of a dispatched command after setupLogging (ops.go:137):
/// time, level, msg, component, op, request, invocation, pid, exit.
std::string command_record(std::string_view op, std::string_view message, const std::string &request,
                           const std::string &invocation) {
    std::string out = "time=" + slog_time_now() + " level=ERROR msg=" + slog_value(message);
    out += " component=" + slog_value(kProgramName);
    out += " op=" + slog_value(op);
    out += " request=" + slog_value(request.empty() ? invocation : request);
    out += " invocation=" + slog_value(invocation);
    out += " pid=" + std::to_string(static_cast<long>(::getpid()));
    return out;
}

/// The last sentence of a state path's error: Go's *PathError "%v" is "OP PATH:
/// ERR", and a sentence that names one is flung in as it is.
std::string stat_error_text(std::string_view op, std::string_view path, int err) {
    return std::string(op) + " " + std::string(path) + ": " + ovl::sys::stdfs::io_error_text(err);
}

/// The setupLogging the commands share (ops.go:82-148) after the config loaded:
/// the audit log (cfg.log_file) when one is named, the request line on stderr,
/// and the process's identity. Returns the failure a command writes, or an
/// empty optional on success. The audit log is not opened by this slice's
/// commands: Go's setupLogging opens it from the config, but the record of a
/// command that fails is the stderr line main.go:134 writes (measured with the
/// Go binary: `pause -reason ""` records the one line, no audit file).
struct CommandSession {
    std::string op;
    std::string invocation = new_invocation_id();
    std::string request = sysx::get_env(kRequestEnv);

    CommandSession() = default;
    explicit CommandSession(std::string name) : op(std::move(name)) {}

    void write_failure(std::string_view message, ErrorKind kind) {
        std::string line = command_record(op, message, request, invocation);
        line += " exit=" + std::to_string(exit_code_of(kind));
        line.push_back('\n');
        write_fd(STDERR_FILENO, line);
    }
};

/// The flag refusal Go writes before setupLogging runs: the package logger of
/// ops.go newLogger, a text handler with component= only, then main.go:134's
/// logger.Error("flag: ...", "exit", 2). Measured with `init -bogus`: the
/// usage block, then "level=ERROR msg=\"flag provided but not defined: -bogus\"
/// component=workspaced exit=2".
void write_flag_failure(std::string_view message) {
    std::string line = "time=" + slog_time_now() + " level=ERROR msg=" + slog_value(message);
    line += " component=" + slog_value(kProgramName);
    line += " exit=" + std::to_string(kExitUsage);
    line.push_back('\n');
    write_fd(STDERR_FILENO, line);
}

/// The config loader's refusal main.go:370 returns, as control_sweep.cpp
/// states it for every command: with a log file the record is the audit
/// session's, without one the early package logger names component only and
/// exit 1.
void write_load_failure(const std::string &error) {
    write_fd(STDERR_FILENO, config_refusal_text(error));
}

// ---- state format (identity.go readStateFormat, statefmt.go checkState) -----

struct StateFormat {
    int version = 1;
    bool recorded = false;
};

/// readStateFormat: the record's decimal, 1 when no record exists; a record
/// that is not a positive number is "@UNSUPPORTED" with its trimmed text, and
/// an unreadable record is an error sentence.
std::expected<StateFormat, std::string> read_state_format(const std::string &state) {
    const std::string path = go_join(state, "format_version");
    auto read = ovl::sys::stdfs::read(path);
    if (!read) {
        if (read.error() == ENOENT) {
            return StateFormat{1, false};
        }
        return std::unexpected("state format: read " + path + ": " + ovl::sys::stdfs::io_error_text(read.error()));
    }
    const std::string text = trim_space(std::string_view(reinterpret_cast<const char *>(read->data()), read->size()));
    int64_t value = 0;
    if (!atoi_go(text, value) || value < 1) {
        return std::unexpected("@UNSUPPORTED" + go_rune_quote(text));
    }
    if (value > INT32_MAX) {
        return std::unexpected("@UNSUPPORTED" + go_rune_quote(text));
    }
    return StateFormat{static_cast<int>(value), true};
}

/// unsupportedFormat (identity.go:74): a refusal, exit 75.
std::string unsupported_format(const std::string &found) {
    return "state format " + found + " is not supported by this release (" + release_id(WS_RELEASE_COMMIT) +
           " reads format " + std::to_string(kStateFormatVersion) +
           " and migrates older ones at the daemon's start): activate a release that supports format " + found;
}

/// checkStateFormat (identity.go:92): the state must be in this release's
/// format; an older one is a refusal the daemon migrates at its start.
struct FormatCheck {
    int version = 0;
    ErrorKind kind = ErrorKind::Failure;
    std::string error;
    bool ok() const { return error.empty(); }
};

FormatCheck check_state_format(std::string_view state) {
    FormatCheck out;
    auto format = read_state_format(std::string(state));
    if (!format) {
        if (format.error().starts_with("@UNSUPPORTED")) {
            out.kind = ErrorKind::Refusal;
            out.error = unsupported_format(format.error().substr(std::string_view("@UNSUPPORTED").size()));
            return out;
        }
        out.error = format.error();
        return out;
    }
    out.version = format->version;
    if (format->version > kStateFormatVersion) {
        out.kind = ErrorKind::Refusal;
        out.error = unsupported_format(std::to_string(format->version));
        return out;
    }
    if (format->version < kStateFormatVersion) {
        out.kind = ErrorKind::Refusal;
        out.error = "state format " + std::to_string(format->version) + " predates this release's format " +
                    std::to_string(kStateFormatVersion) + ": the daemon migrates it at its start";
        return out;
    }
    return out;
}

// ---- project names and records -----------------------------------------------

/// projectNames (project.go:945): every <projects>/*.json by name, Go's Glob
/// order (sorted).
std::expected<std::vector<std::string>, std::string> project_names(const EngineConfig &cfg) {
    std::vector<std::string> names;
    if (cfg.projects.empty()) {
        return names;
    }
    auto entries = ovl::sys::stdfs::read_dir(cfg.projects);
    if (!entries) {
        if (entries.error() == ENOENT) {
            return names;
        }
        return std::unexpected("lstat " + cfg.projects + ": " + ovl::sys::stdfs::io_error_text(entries.error()));
    }
    const std::string suffix = ".json";
    for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
        if (!entry.ok()) {
            continue;
        }
        if (entry.name.size() > suffix.size() &&
            entry.name.compare(entry.name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            names.push_back(entry.name.substr(0, entry.name.size() - suffix.size()));
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

ProjectConfig project_config_of(const EngineConfig &cfg) {
    ProjectConfig out;
    out.layout.root = cfg.root;
    out.layout.state = cfg.state;
    out.layout.projects = cfg.projects;
    out.layout.control = cfg.socket;
    out.project_paths = cfg.project_paths;
    out.view = cfg.view;
    out.socket = cfg.socket;
    out.log_file = cfg.log_file;
    out.config_path = cfg.path;
    return out;
}

std::string project_load_error_text(const IoError &err) {
    return err.text.empty() ? err.to_string() : err.text;
}

// ---- generation (git_base.go generationOf) -----------------------------------

/// The snapshot of the nearest first-parent ancestor of the published line that
/// the store holds as committed, in EPOCH; "" when nothing is published.
std::expected<std::string, std::string> generation_of(const std::string &repo, const std::string &name,
                                                      int64_t epoch,
                                                      const std::vector<std::pair<std::string, SnapKind>> &records) {
    auto verify = git_in_dir(repo, {"rev-parse", "--verify", "--quiet", std::string(kPublishedRef)});
    if (!verify) {
        return std::string{}; // nothing published
    }
    auto history =
        git_in_dir(repo, {"rev-list", "--first-parent", "--max-count=256", std::string(kPublishedRef), "--"});
    if (!history) {
        return std::unexpected("project " + name + ": list the history of " + std::string(kPublishedRef) + ": " +
                               verify.error().to_string());
    }
    const std::string prefix = name + "." + std::to_string(epoch) + ".git-";
    std::vector<std::string> oids;
    std::size_t at = 0;
    while (at < history->size()) {
        while (at < history->size() && (history->at(at) == ' ' || history->at(at) == '\t' || history->at(at) == '\n')) {
            ++at;
        }
        const std::size_t start = at;
        while (at < history->size() && history->at(at) != ' ' && history->at(at) != '\t' && history->at(at) != '\n') {
            ++at;
        }
        if (at == start) {
            break;
        }
        oids.push_back(history->substr(start, at - start));
    }
    for (const std::string &oid : oids) {
        const std::string snapshot = prefix + oid;
        for (const std::string &candidate : {snapshot, "flat-" + snapshot}) {
            for (const auto &[record_name, kind] : records) {
                if (record_name == candidate && kind == SnapKind::Committed) {
                    return snapshot;
                }
            }
        }
    }
    return std::string{};
}

// ---- the commands ------------------------------------------------------------

/// The config every command but init and journal-points loads (main.go:364):
/// -config or $BUILD_SNAPSHOTTER_CONFIG, the loader's own refusal when the
/// file does not read, and validate's sentence when the document does not
/// validate.
std::string load_command_config(const std::string &flag_value, EngineConfig &cfg) {
    const std::string path = config_path_of(flag_value);
    if (path.empty()) {
        return "no config: pass -config or set $" + std::string(kConfigEnv) + " (create one with `init`)";
    }
    auto config = load_config(path);
    if (!config) {
        return config.error();
    }
    if (!config->error.empty()) {
        return config->error;
    }
    cfg = std::move(*config);
    return {};
}

} // namespace

// ---- pause / resume ----------------------------------------------------------

namespace {

int run_pause_resume(bool pause, const std::vector<std::string> &args) {
    FlagSet flags;
    flags.name = pause ? "pause" : "resume";
    std::string config_flag_value;
    config_flag(flags, config_flag_value);
    std::string reason;
    if (pause) {
        FlagSpec &spec = flags.define("reason", FlagType::String, "why builds are paused (required)");
        spec.dest_string = &reason;
    }
    if (auto usage = flags.parse(args); usage) {
        return *usage;
    }
    const std::string op = pause ? "pause" : "resume";
    CommandSession session(op);
    EngineConfig cfg;
    if (const std::string error = load_command_config(config_flag_value, cfg); !error.empty()) {
        write_load_failure(error);
        return kExitFailure;
    }
    if (!flags.positional.empty()) {
        session.write_failure(op + " takes no positional arguments", ErrorKind::Usage);
        return kExitUsage;
    }
    if (pause) {
        if (trimmed(reason).empty()) {
            session.write_failure("pause requires -reason", ErrorKind::Usage);
            return kExitUsage;
        }
        const std::string path = go_join(cfg.state, "paused");
        if (auto wrote = atomic_write(path, reason + "\n"); !wrote) {
            session.write_failure("pause: " + wrote.error().to_string(), ErrorKind::Failure);
            return kExitFailure;
        }
        // logger.Info("admission paused", "reason", reason) -- recorded, and
        // written to the audit log when the config names one (see the note on
        // CommandSession: this slice's commands open none). The message is the
        // whole statement, so a failure after it says nothing more.
        return 0;
    }
    const std::string path = go_join(cfg.state, "paused");
    if (auto removed = ovl::sys::stdfs::remove_file(path); !removed && removed.error() != ENOENT) {
        session.write_failure("resume: " + ovl::sys::stdfs::io_error_text(removed.error()), ErrorKind::Failure);
        return kExitFailure;
    }
    return 0;
}

} // namespace

int run_pause(const std::vector<std::string> &args) { return run_pause_resume(true, args); }

int run_resume(const std::vector<std::string> &args) { return run_pause_resume(false, args); }

int run_check_state(const std::vector<std::string> &args) {
    FlagSet flags;
    flags.name = "check-state";
    std::string config_flag_value;
    config_flag(flags, config_flag_value);
    if (auto usage = flags.parse(args); usage) {
        return *usage;
    }
    CommandSession session("check-state");
    EngineConfig cfg;
    if (const std::string error = load_command_config(config_flag_value, cfg); !error.empty()) {
        write_load_failure(error);
        return kExitFailure;
    }
    if (!flags.positional.empty()) {
        session.write_failure("check-state takes no positional arguments", ErrorKind::Usage);
        return kExitUsage;
    }
    // checkState (statefmt.go:14): a state directory that is not there is an
    // error naming both paths, never a format.
    auto st = ovl::sys::stdfs::metadata(cfg.state);
    if (!st || !S_ISDIR(st->st_mode)) {
        std::string error = "check-state: no state found at " + cfg.state + " (config " + cfg.path +
                            "): nothing to check";
        session.write_failure(error, ErrorKind::Failure);
        return kExitFailure;
    }
    auto format = read_state_format(cfg.state);
    if (!format) {
        const std::string error =
            format.error().starts_with("@UNSUPPORTED")
                ? unsupported_format(format.error().substr(std::string_view("@UNSUPPORTED").size()))
                : format.error();
        session.write_failure(error, ErrorKind::Failure);
        return kExitFailure;
    }
    if (format->version > kStateFormatVersion) {
        session.write_failure(unsupported_format(std::to_string(format->version)), ErrorKind::Refusal);
        return 75;
    }
    write_fd(STDOUT_FILENO, "state " + cfg.state + " format " + std::to_string(format->version) +
                                " accepted (this release reads format " + std::to_string(kStateFormatVersion) +
                                " and migrates older ones)\n");
    return 0;
}

int run_project(const std::vector<std::string> &args) {
    FlagSet flags;
    flags.name = "project";
    std::string config_flag_value;
    config_flag(flags, config_flag_value);
    std::string project_flag;
    FlagSpec &project_spec = flags.define("project", FlagType::String, "project name");
    project_spec.dest_string = &project_flag;
    if (auto usage = flags.parse(args); usage) {
        return *usage;
    }
    CommandSession session("project");
    EngineConfig cfg;
    if (const std::string error = load_command_config(config_flag_value, cfg); !error.empty()) {
        write_load_failure(error);
        return kExitFailure;
    }
    if (!flags.positional.empty()) {
        session.write_failure("project takes no positional arguments", ErrorKind::Usage);
        return kExitUsage;
    }
    // projectCommand (project.go:564): no name lists every stored project.
    if (project_flag.empty()) {
        auto names = project_names(cfg);
        if (!names) {
            // The name error carries no "lstat ...": projectNames' Glob error
            // is the filepath.Match or ReadDir error, which reads "lstat DIR:
            // ERR".
            session.write_failure(names.error(), ErrorKind::Failure);
            return kExitFailure;
        }
        std::string text;
        for (const std::string &name : *names) {
            text += name + "\n";
        }
        write_fd(STDOUT_FILENO, text);
        return 0;
    }
    auto loaded = load_project(project_config_of(cfg), project_flag);
    if (!loaded) {
        const std::string error = project_load_error_text(loaded.error());
        session.write_failure(error, loaded.error().errno_value == EINVAL ? ErrorKind::Usage : ErrorKind::Failure);
        return loaded.error().errno_value == EINVAL ? kExitUsage : kExitFailure;
    }
    const ProjectRecord &record = *loaded;
    std::string text = "repo=" + record.repo + "\n";
    text += "ref=" + std::string(kPublishedRef) + "\n";
    text += "epoch=" + std::to_string(record.epoch) + "\n";
    text += std::string("down=") + (record.down ? "true" : "false") + "\n";
    text += "kind=" + record.kind + "\n";
    write_fd(STDOUT_FILENO, text);
    return 0;
}

int run_generation(const std::vector<std::string> &args) {
    FlagSet flags;
    flags.name = "generation";
    std::string config_flag_value;
    config_flag(flags, config_flag_value);
    std::string project_flag;
    FlagSpec &project_spec = flags.define("project", FlagType::String, "project name");
    project_spec.dest_string = &project_flag;
    if (auto usage = flags.parse(args); usage) {
        return *usage;
    }
    CommandSession session("generation");
    EngineConfig cfg;
    if (const std::string error = load_command_config(config_flag_value, cfg); !error.empty()) {
        write_load_failure(error);
        return kExitFailure;
    }
    if (!flags.positional.empty()) {
        session.write_failure("generation takes no positional arguments", ErrorKind::Usage);
        return kExitUsage;
    }
    auto loaded = load_project(project_config_of(cfg), project_flag);
    if (!loaded) {
        const std::string error = project_load_error_text(loaded.error());
        const ErrorKind kind = loaded.error().errno_value == EINVAL ? ErrorKind::Usage : ErrorKind::Failure;
        session.write_failure(error, kind);
        return exit_code_of(kind);
    }
    const ProjectRecord &record = *loaded;
    // kindOf (base_kind.go:41): a record without a kind is a git base.
    if (!record.kind.empty() && record.kind != "git" && record.kind != "overlay") {
        session.write_failure("project " + record.name + ": its record names kind " + go_rune_quote(clip_client(record.kind)) +
                                  ", and this release knows \"git\" and \"overlay\"",
                              ErrorKind::Failure);
        return kExitFailure;
    }
    // dial and walkRecords: the store must be readable even when the base has
    // nothing published.
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        session.write_failure(store.error().text, ErrorKind::Failure);
        return kExitFailure;
    }
    std::vector<std::pair<std::string, SnapKind>> records;
    auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        records.emplace_back(info.name, info.kind);
        return {};
    });
    if (!walked) {
        session.write_failure(walked.error().text, ErrorKind::Failure);
        return kExitFailure;
    }
    std::string generation;
    if (record.kind != "overlay") {
        auto computed = generation_of(record.repo, record.name, record.epoch, records);
        if (!computed) {
            session.write_failure(computed.error(), ErrorKind::Failure);
            return kExitFailure;
        }
        generation = std::move(*computed);
    }
    if (generation.empty()) {
        session.write_failure("project " + record.name + ": no snapshot of its published line in epoch " +
                                  std::to_string(record.epoch) + "; the service recorded it",
                              ErrorKind::Failure);
        return kExitFailure;
    }
    write_fd(STDOUT_FILENO, generation + "\n");
    return 0;
}

int run_journal_points(const std::vector<std::string> &args) {
    (void)args;
    write_fd(STDOUT_FILENO, format_journal_points());
    return 0;
}

} // namespace ws::commands

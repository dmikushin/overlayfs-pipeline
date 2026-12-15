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
// defaultUsage/PrintDefaults, strconv.Unquote for the value it quotes), and a
// failure with main.go's exitCode: a usage error is 2, a refusal (an
// unsupported state format) 75, anything else 1.

#include "core/commands.hpp"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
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
#include "core/snapstore.hpp"
#include "core/store_loss.hpp"
#include "core/sysx.hpp"
#include "sys/io.hpp"
#include "sys/stdfs.hpp"

namespace ws::commands {
namespace {
namespace commands_detail {

constexpr int kExitUsage = 2;
constexpr int kExitFailure = 1;
constexpr int kExitRefused = 75;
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

// ---- filepath --------------------------------------------------------------

/// filepath.Clean, textually as Go's Clean does it.
std::string clean_path(std::string_view path) {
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
    for (;;) {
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
    for (const std::string &part : parts) {
        if (!out.empty() && out.back() != '/') {
            out.push_back('/');
        }
        out += part;
    }
    return out.empty() ? "." : out;
}

/// main.go absolute: absolute, already canonical, and not "/".
bool absolute_path(std::string_view path) {
    return !path.empty() && path[0] == '/' && clean_path(path) == path && path != "/";
}

/// filepath.Dir: everything before the last '/', Clean'd.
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
    return clean_path(trimmed_path.substr(0, slash + 1));
}

namespace {

// ---- Go's flag package -------------------------------------------------------

enum class FlagType { String, Int, Int64, Uint64, List };

/// strconv.ParseInt(base 10, 64); Go's flag package reports any failure as
/// errParse ("parse error").
bool parse_go_int(std::string_view text, int64_t &out) {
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

/// strconv.ParseUint(base 10, 64): '-' is a syntax error, '+' allowed.
bool parse_go_uint(std::string_view text, uint64_t &out) {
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

class FlagSet;

/// One flag: its name, type word, usage, default, and where its value lives.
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
    /// A parsed int/uint flag's value lives here (the Go variable behind it).
    std::optional<int64_t> int_value;
    std::optional<uint64_t> uint_value;
};

/// Go's flag.FlagSet with this slice's flags, its parsing statements and its
/// usage text (defaultUsage/PrintDefaults/UnquoteUsage, flag.go:568-691).
class FlagSet {
public:
    std::string name;
    std::vector<FlagSpec> flags;
    std::vector<std::string> positional;
    /// The failure line of the last failed parse (Go's parseOne message, the
    /// usage not included): what main.go:134 logs when dispatch returns it.
    std::string failure_text;

    /// Each flag's index in `flags`, not a reference to it: push_back may
    /// reallocate, and a reference into the old block is where the ported
    /// commands' `FlagSpec &x = flags.int64_flag(...)` (even the one
    /// int64_flag itself held) went dangling (measured: init reported
    /// log_max_bytes 2338053640980493422 for a flag given 16777216).
    std::size_t string_flag(std::string flag_name, std::string usage, std::string *dest) {
        FlagSpec spec;
        spec.name = std::move(flag_name);
        spec.type = FlagType::String;
        spec.usage = std::move(usage);
        spec.dest_string = dest;
        // isZeroValue of a stringValue: the empty string; anything else prints
        // quoted (%q).
        spec.has_default = !dest->empty();
        spec.default_text = go_rune_quote(*dest);
        flags.push_back(std::move(spec));
        return flags.size() - 1;
    }
    std::size_t int_flag(std::string flag_name, std::string usage, int64_t dest) {
        FlagSpec spec;
        spec.name = std::move(flag_name);
        spec.type = FlagType::Int;
        spec.usage = std::move(usage);
        spec.has_default = dest != 0;
        spec.default_text = std::to_string(dest);
        spec.int_value = dest;
        flags.push_back(std::move(spec));
        return flags.size() - 1;
    }
    std::size_t int64_flag(std::string flag_name, std::string usage, int64_t dest) {
        const std::size_t at = int_flag(std::move(flag_name), std::move(usage), dest);
        flags[at].type = FlagType::Int64;
        return at;
    }
    std::size_t uint_flag(std::string flag_name, std::string usage, uint64_t dest) {
        FlagSpec spec;
        spec.name = std::move(flag_name);
        spec.type = FlagType::Uint64;
        spec.usage = std::move(usage);
        spec.has_default = dest != 0;
        spec.default_text = std::to_string(dest);
        spec.uint_value = dest;
        flags.push_back(std::move(spec));
        return flags.size() - 1;
    }
    std::size_t list_flag(std::string flag_name, std::string usage, std::vector<std::string> *dest) {
        FlagSpec spec;
        spec.name = std::move(flag_name);
        spec.type = FlagType::List;
        spec.usage = std::move(usage);
        spec.dest_list = dest;
        flags.push_back(std::move(spec));
        return flags.size() - 1;
    }

    /// The usage text PrintDefaults writes for this set: "Usage of NAME:" and
    /// one row per flag, sorted by name.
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
            if (row.size() <= 4) { // "  -x": the usage shares the line
                row.push_back('\t');
            } else {
                row += "\n    \t";
            }
            std::string usage = f->usage;
            for (std::size_t at = 0; (at = usage.find('\n', at)) != std::string::npos; at += 6) {
                usage.replace(at, 1, "\n    \t");
            }
            row += usage;
            if (f->has_default) {
                row += " (default " + f->default_text + ")";
            }
            out += row + "\n";
        }
        return out;
    }

    /// Go's Value.Set on SPEC: the failure text, "" on success.
    static std::string set_value(FlagSpec &spec, const std::string &value) {
        switch (spec.type) {
        case FlagType::String:
            *spec.dest_string = value;
            return {};
        case FlagType::Int:
        case FlagType::Int64: {
            int64_t parsed = 0;
            if (!parse_go_int(value, parsed)) {
                return "parse error";
            }
            spec.int_value = parsed;
            return {};
        }
        case FlagType::Uint64: {
            uint64_t parsed = 0;
            if (!parse_go_uint(value, parsed)) {
                return "parse error";
            }
            spec.uint_value = parsed;
            return {};
        }
        case FlagType::List:
            spec.dest_list->push_back(value);
            return {};
        }
        return {};
    }

    /// flag.FlagSet.Parse with ContinueOnError (flag.go:1075-1177). Returns the
    /// exit code a failure of the flags takes. Most commands return 0 for
    /// flag.ErrHelp; initPipeline wraps every Parse error in usageError.
    /// The failure line and usage are already on stderr. Nothing when the
    /// words parsed; positional holds what is left.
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
                return fail("bad flag syntax: " + s);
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
            FlagSpec *spec = nullptr;
            for (FlagSpec &f : flags) {
                if (f.name == flag_name) {
                    spec = &f;
                    break;
                }
            }
            if (spec == nullptr) {
                // "help"/"h": f.usage() and flag.ErrHelp; dispatch returns nil
                // on it (main.go:350-353), so the usage is printed and the
                // command succeeds. No set here has a bool flag, so the help
                // special case does not depend on the value.
                if (flag_name == "help" || flag_name == "h") {
                    write_fd(STDERR_FILENO, usage_text());
                    failure_text = "flag: help requested";
                    return 0;
                }
                return fail("flag provided but not defined: -" + flag_name);
            }
            if (!has_value && at < args.size()) {
                has_value = true;
                value = args[at];
                ++at;
            }
            if (!has_value) {
                return fail("flag needs an argument: -" + flag_name);
            }
            if (const std::string err = set_value(*spec, value); !err.empty()) {
                return fail("invalid value " + go_rune_quote(value) + " for flag -" + flag_name + ": " + err);
            }
        }
        positional.assign(args.begin() + static_cast<std::ptrdiff_t>(at), args.end());
        return std::nullopt;
    }

    int64_t int_of(const std::string &flag_name) const {
        for (const FlagSpec &f : flags) {
            if (f.name == flag_name) {
                return f.int_value.value_or(0);
            }
        }
        return 0;
    }
    uint64_t uint_of(const std::string &flag_name) const {
        for (const FlagSpec &f : flags) {
            if (f.name == flag_name) {
                return f.uint_value.value_or(0);
            }
        }
        return 0;
    }

private:
    /// Go's failf writes the parse sentence before invoking Usage; dispatch
    /// later records that same sentence through main's logger.
    std::optional<int> fail(const std::string &message) {
        write_fd(STDERR_FILENO, message + "\n");
        write_fd(STDERR_FILENO, usage_text());
        failure_text = message;
        return kExitUsage;
    }
};

/// configFlag (config.go:234): the -config every command but init and
/// journal-points defines.
void config_flag(FlagSet &flags, std::string &value) {
    flags.string_flag("config", "pipeline config file (default $" + std::string(kConfigEnv) + ")", &value);
}

// ---- main.go:134's records ---------------------------------------------------

/// time.Now() as slog's TextHandler writes it: RFC 3339 with milliseconds in
/// the host's zone (the shape control_sweep.cpp's records use).
std::string slog_time_now() {
    const auto now = sysx::realtime_clock();
    const time_t seconds = static_cast<time_t>(now.sec);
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
    char out[128];
    std::snprintf(out, sizeof out, "%s.%03lld%s", date, static_cast<long long>(now.nsec / 1000000), offset.c_str());
    return out;
}

/// needsQuoting (slog TextHandler): the bare token, or strconv.Quote's text.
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
std::string new_invocation_id() { return new_short_id(); }

/// What setupLogging gives a process: the op and the invocation id. The
/// request id is $BUILD_SNAPSHOTTER_REQUEST, or the invocation itself when the
/// process is its own request (ops.go:88-92).
struct Session {
    std::string op;
    std::string invocation = new_invocation_id();
    std::string request = sysx::get_env(kRequestEnv);

    explicit Session(std::string name) : op(std::move(name)) {}

    std::string request_id() const { return request.empty() ? invocation : request; }

    /// main.go:134's logger.Error(err.Error(), "exit", code), with the
    /// attributes setupLogging's .With chain attaches (ops.go:140).
    void failure(std::string_view message, int code) {
        std::string line = "time=" + slog_time_now() + " level=ERROR msg=" + slog_value(message);
        line += " component=" + slog_value(kProgramName);
        line += " op=" + slog_value(op);
        line += " request=" + slog_value(request_id());
        line += " invocation=" + slog_value(invocation);
        line += " pid=" + std::to_string(static_cast<long>(::getpid()));
        line += " exit=" + std::to_string(code);
        line.push_back('\n');
        write_fd(STDERR_FILENO, line);
    }

    /// A record at LEVEL with ATTRS after the identity (the INFO records
    /// pause and resume make).
    void record(std::string_view level, std::string_view message,
                const std::vector<std::pair<std::string, std::string>> &attrs) {
        std::string line = "time=" + slog_time_now() + " level=" + std::string(level) + " msg=" + slog_value(message);
        line += " component=" + slog_value(kProgramName);
        line += " op=" + slog_value(op);
        line += " request=" + slog_value(request_id());
        line += " invocation=" + slog_value(invocation);
        line += " pid=" + std::to_string(static_cast<long>(::getpid()));
        for (const auto &[key, value] : attrs) {
            line += " " + key + "=" + slog_value(value);
        }
        line.push_back('\n');
        write_fd(STDERR_FILENO, line);
    }
};

/// The package logger before setupLogging (ops.go newLogger: component only),
/// which is what a flag failure (main.go:350) and a config-loader failure
/// (main.go:370) are logged by; both run before main.go:386's setupLogging.
/// Measured with the Go binary: `project -x` and `project` without a config
/// print one record with component= and exit= only, no op, request, invocation
/// or pid.
void early_failure(std::string_view message, int code) {
    std::string line = "time=" + slog_time_now() + " level=ERROR msg=" + slog_value(message);
    line += " component=" + slog_value(kProgramName);
    line += " exit=" + std::to_string(code);
    line.push_back('\n');
    write_fd(STDERR_FILENO, line);
}

// ---- state format (identity.go readStateFormat, statefmt.go checkState) ---------

std::string go_path_error(std::string_view operation, const std::string &path, int error);

struct FormatRecord {
    int version = 1;
    bool recorded = false;
    /// The trimmed text when the record is not a positive number
    /// (fine-grained: an int32 the record cannot hold is this too).
    bool unsupported = false;
    std::string shown;
    /// The read failure, when the record could not be read at all.
    std::string error;
    bool ok() const { return error.empty() && !unsupported; }
};

FormatRecord read_state_format(const std::string &state) {
    FormatRecord out;
    const std::string path = join_path(state, "format_version");
    auto read = ovl::sys::stdfs::read(path);
    if (!read) {
        if (read.error() == ENOENT) {
            return out; // format 1, no record
        }
        // checkStateFormat wraps os.ReadFile's PathError, whose own text also
        // names the read and path.
        out.error = "state format: read " + path + ": " + go_path_error("read", path, read.error());
        return out;
    }
    const std::string text =
        trim_space(std::string_view(reinterpret_cast<const char *>(read->data()), read->size()));
    int64_t value = 0;
    if (!atoi_go(text, value) || value < 1) {
        out.unsupported = true;
        out.shown = text;
        return out;
    }
    if (value > INT32_MAX) {
        out.unsupported = true;
        out.shown = text;
        return out;
    }
    out.recorded = true;
    out.version = static_cast<int>(value);
    return out;
}

/// unsupportedFormat (identity.go:74): a refusal (exit 75).
std::string unsupported_format(const std::string &found) {
    return "state format " + found + " is not supported by this release (" + release_id(WS_RELEASE_COMMIT) +
           " reads format " + std::to_string(kStateFormatVersion) +
           " and migrates older ones at the daemon's start): activate a release that supports format " + found;
}

std::string go_path_error(std::string_view operation, const std::string &path, int error) {
    std::string text = std::strerror(error);
    if (!text.empty()) {
        text[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(text[0])));
    }
    return std::string(operation) + " " + path + ": " + text;
}

std::optional<std::string> check_state_format(const EngineConfig &cfg) {
    const FormatRecord format = read_state_format(cfg.state);
    if (!format.error.empty()) {
        return format.error;
    }
    if (format.unsupported) {
        return unsupported_format(go_rune_quote(format.shown));
    }
    if (format.version > kStateFormatVersion) {
        return unsupported_format(std::to_string(format.version));
    }
    if (format.version < kStateFormatVersion) {
        return "state format " + std::to_string(format.version) + " predates this release's format " +
               std::to_string(kStateFormatVersion) + ": the daemon migrates it at its start";
    }
    return std::nullopt;
}

// ---- project records -----------------------------------------------------------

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

/// exitCode (main.go:185) of loadProject's failure: its only usageError is the
/// name pattern (project.go:424-426).
int project_error_exit(const IoError &err) { return err.errno_value == EINVAL ? kExitUsage : kExitFailure; }

/// projectNames (project.go:945): every <projects>/*.json by name; a projects
/// directory that is not there reads as none (Go's Glob), one that cannot be
/// read is its error.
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
        return std::unexpected(ovl::sys::stdfs::io_error_text(entries.error()));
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

// ---- generation (git_base.go generationOf) ---------------------------------------

/// The snapshot of the nearest first-parent ancestor of the published line that
/// the store holds as committed, in EPOCH; "" when nothing is published.
std::expected<std::string, std::string>
generation_of(const std::string &repo, const std::string &name, int64_t epoch,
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
        const std::string snapshot = prefix + history->substr(start, at - start);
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

// ---- the shared dispatch tail ----------------------------------------------------

/// -config, or $BUILD_SNAPSHOTTER_CONFIG; an empty one is the loader's usage
/// sentence "no config: ...".
std::string load_command_config(const std::string &flag_value, EngineConfig &cfg) {
    std::string path = flag_value;
    if (path.empty()) {
        path = sysx::get_env(kConfigEnv);
    }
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

} // namespace commands_detail
} // namespace

// The shared helpers and types of commands_detail (above).
using commands_detail::FlagSet;
using commands_detail::Session;
using commands_detail::kExitUsage;
using commands_detail::kExitFailure;
using commands_detail::kExitRefused;
using commands_detail::write_fd;
using commands_detail::kDefaultControl;
using commands_detail::kConfigEnv;
using commands_detail::absolute_path;
using commands_detail::dir_of;
using commands_detail::config_flag;
using commands_detail::early_failure;
using commands_detail::load_command_config;
using commands_detail::project_config_of;
using commands_detail::project_error_exit;
using commands_detail::project_load_error_text;
using commands_detail::project_names;
using commands_detail::FormatRecord;
using commands_detail::read_state_format;
using commands_detail::unsupported_format;
using commands_detail::generation_of;
using commands_detail::go_path_error;
using commands_detail::check_state_format;

// ---- pause / resume --------------------------------------------------------------

int run_pause_resume(bool pause, const std::vector<std::string> &args) {
    FlagSet flags;
    flags.name = pause ? "pause" : "resume";
    std::string config_flag_value;
    config_flag(flags, config_flag_value);
    std::string reason;
    if (pause) {
        flags.string_flag("reason", "why builds are paused (required)", &reason);
    }
    const std::string op = pause ? "pause" : "resume";
    if (auto code = flags.parse(args); code) {
        // The flag package's messages are out; main.go:134 logs the parse
        // error through the logger setupLogging has not built yet
        // (main.go:350 runs before main.go:386), so the record carries
        // component and exit only: measured with `project -x`, one record,
        // component=workspaced exit=2, no op.
        if (*code != 0) {
            early_failure(flags.failure_text, *code);
        }
        return *code;
    }
    Session session(op);
    EngineConfig cfg;
    if (const std::string error = load_command_config(config_flag_value, cfg); !error.empty()) {
        early_failure(error, kExitFailure);
        return kExitFailure;
    }
    if (const auto format_error = check_state_format(cfg); format_error) {
        const int code = format_error->starts_with("state format: ") ? kExitFailure : kExitRefused;
        session.failure(*format_error, code);
        return code;
    }
    if (!flags.positional.empty()) {
        session.failure(op + " takes no positional arguments", kExitUsage);
        return kExitUsage;
    }
    if (pause) {
        if (trim_space(reason).empty()) {
            session.failure("pause requires -reason", kExitUsage);
            return kExitUsage;
        }
        const std::string path = join_path(cfg.state, "paused");
        if (auto wrote = atomic_write(path, reason + "\n"); !wrote) {
            const IoError &error = wrote.error();
            const std::string text = error.text.empty() ? error.to_string() : error.text;
            session.failure("pause: " + text, kExitFailure);
            return kExitFailure;
        }
        session.record("INFO", "admission paused", {{"reason", reason}});
        return 0;
    }
    const std::string path = join_path(cfg.state, "paused");
    // os.Remove unlinks files and removes an empty directory; unlink alone
    // reports EISDIR where Go resumes admission successfully.
    if (::remove(path.c_str()) != 0 && errno != ENOENT) {
        session.failure("resume: " + go_path_error("remove", path, errno), kExitFailure);
        return kExitFailure;
    }
    session.record("INFO", "admission resumed", {});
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
    if (auto code = flags.parse(args); code) {
        if (*code != 0) {
            early_failure(flags.failure_text, *code);
        }
        return *code;
    }
    Session session("check-state");
    EngineConfig cfg;
    if (const std::string error = load_command_config(config_flag_value, cfg); !error.empty()) {
        early_failure(error, kExitFailure);
        return kExitFailure;
    }
    if (!flags.positional.empty()) {
        session.failure("check-state takes no positional arguments", kExitUsage);
        return kExitUsage;
    }
    // checkState (statefmt.go:14): the state directory that is not there is an
    // error naming the config, never a format.
    auto st = ovl::sys::stdfs::metadata(cfg.state);
    if (!st || !S_ISDIR(st->st_mode)) {
        session.failure("check-state: no state found at " + cfg.state + " (config " + cfg.path + "): nothing to check",
                        kExitFailure);
        return kExitFailure;
    }
    const FormatRecord format = read_state_format(cfg.state);
    if (!format.error.empty()) {
        session.failure(format.error, kExitFailure);
        return kExitFailure;
    }
    if (format.unsupported) {
        session.failure(unsupported_format(go_rune_quote(format.shown)), kExitRefused);
        return kExitRefused;
    }
    if (format.version > kStateFormatVersion) {
        session.failure(unsupported_format(std::to_string(format.version)), kExitRefused);
        return kExitRefused;
    }
    write_fd(STDOUT_FILENO, "state " + cfg.state + " format " + std::to_string(format.version) +
                                " accepted (this release reads format " + std::to_string(kStateFormatVersion) +
                                " and migrates older ones)\n");
    return 0;
}

int run_project(const std::vector<std::string> &args) {
    const std::string config_env(kConfigEnv);
    bool config_supplied = std::getenv(config_env.c_str()) != nullptr && std::getenv(config_env.c_str())[0] != '\0';
    for (const std::string &arg : args) {
        if (arg == "--") {
            break;
        }
        const std::size_t first = arg.find_first_not_of('-');
        const std::string_view bare = first == std::string::npos ? std::string_view{} : std::string_view(arg).substr(first);
        config_supplied = config_supplied || (first != std::string::npos && first > 0 &&
                                              (bare == "config" || bare.starts_with("config=")));
    }
    if (!config_supplied) {
        early_failure("project is the workspace program's command: run `workspace project` as yourself, or set the service's config "
                      "(workspaced project -config FILE) to run it here as the service user",
                      kExitUsage);
        return kExitUsage;
    }
    FlagSet flags;
    flags.name = "project";
    std::string config_flag_value;
    config_flag(flags, config_flag_value);
    std::string project_flag;
    flags.string_flag("project", "project name", &project_flag);
    if (auto code = flags.parse(args); code) {
        if (*code != 0) {
            early_failure(flags.failure_text, *code);
        }
        return *code;
    }
    Session session("project");
    EngineConfig cfg;
    if (const std::string error = load_command_config(config_flag_value, cfg); !error.empty()) {
        early_failure(error, kExitFailure);
        return kExitFailure;
    }
    if (const auto format_error = check_state_format(cfg); format_error) {
        const int code = format_error->starts_with("state format: ") ? kExitFailure : kExitRefused;
        session.failure(*format_error, code);
        return code;
    }
    if (!flags.positional.empty()) {
        session.failure("project takes no positional arguments", kExitUsage);
        return kExitUsage;
    }
    // projectCommand (project.go:564): no name lists every stored project.
    if (project_flag.empty()) {
        auto names = project_names(cfg);
        if (!names) {
            session.failure(names.error(), kExitFailure);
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
        const int code = project_error_exit(loaded.error());
        session.failure(project_load_error_text(loaded.error()), code);
        return code;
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
    flags.string_flag("project", "project name", &project_flag);
    if (auto code = flags.parse(args); code) {
        if (*code != 0) {
            early_failure(flags.failure_text, *code);
        }
        return *code;
    }
    Session session("generation");
    EngineConfig cfg;
    if (const std::string error = load_command_config(config_flag_value, cfg); !error.empty()) {
        early_failure(error, kExitFailure);
        return kExitFailure;
    }
    if (const auto format_error = check_state_format(cfg); format_error) {
        const int code = format_error->starts_with("state format: ") ? kExitFailure : kExitRefused;
        session.failure(*format_error, code);
        return code;
    }
    if (!flags.positional.empty()) {
        session.failure("generation takes no positional arguments", kExitUsage);
        return kExitUsage;
    }
    auto loaded = load_project(project_config_of(cfg), project_flag);
    if (!loaded) {
        const int code = project_error_exit(loaded.error());
        session.failure(project_load_error_text(loaded.error()), code);
        return code;
    }
    const ProjectRecord &record = *loaded;
    // kindOf (base_kind.go:41): a record without a kind is a git base.
    if (!record.kind.empty() && record.kind != "git" && record.kind != "overlay") {
        session.failure("project " + record.name + ": its record names kind " + go_rune_quote(clip_client(record.kind)) +
                            ", and this release knows \"git\" and \"overlay\"",
                        kExitFailure);
        return kExitFailure;
    }
    // dial and walkRecords: the store must read even when the base has
    // nothing published (main.go's dial checks the plugin socket first; the
    // store open is the part of that check this reader can make).
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        session.failure(store.error().text, kExitFailure);
        return kExitFailure;
    }
    std::vector<std::pair<std::string, SnapKind>> records;
    auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        records.emplace_back(info.name, info.kind);
        return {};
    });
    if (!walked) {
        session.failure(walked.error().text, kExitFailure);
        return kExitFailure;
    }
    std::string generation;
    // The overlay kind's Generation is not this slice (base_kind.h): its line
    // is "" and the refusal below says so.
    if (record.kind != "overlay") {
        auto computed = generation_of(record.repo, record.name, record.epoch, records);
        if (!computed) {
            session.failure(computed.error(), kExitFailure);
            return kExitFailure;
        }
        generation = std::move(*computed);
    }
    if (generation.empty()) {
        session.failure("project " + record.name + ": no snapshot of its published line in epoch " +
                            std::to_string(record.epoch) + "; the service recorded it",
                        kExitFailure);
        return kExitFailure;
    }
    write_fd(STDOUT_FILENO, generation + "\n");
    return 0;
}


// ---- init (config.go initPipeline) ---------------------------------------------

namespace init_detail {

using commands_detail::FlagSet;
using commands_detail::FlagSpec;

/// The command's config as initPipeline builds it: every field of Go's Config
/// in declaration order, with the default its flag names.
struct InitConfig {
    std::string root;
    std::string socket;
    std::string state;
    std::string view;
    std::string log_file;
    int64_t log_max_bytes = 16LL << 20;
    int64_t log_keep = 4;
    int64_t migrations_log_max_bytes = 0;
    int64_t line_max_bytes = 0;
    int64_t checkpoint_depth = 24;
    uint64_t min_free_bytes = 1ULL << 30;
    uint64_t default_reservation_bytes = 1ULL << 30;
    uint64_t default_worktree_reservation_bytes = 256ULL << 20;
    uint64_t max_backend_bytes = 0;
    std::string user_quota = "auto";
    int64_t maintenance_every = 8;
    int64_t maintenance_min_interval_seconds = 60;
    int64_t maintenance_interval_seconds = 300;
    int64_t lock_timeout_seconds = 600;
    int64_t lock_wait_seconds = 3600;
    int64_t cleanup_timeout_seconds = 30;
    std::vector<std::string> protect;
    std::string projects;
    std::string control = std::string(kDefaultControl);
    std::vector<std::string> project_paths;
    int64_t max_clients = 256;
    int64_t max_clients_per_uid = 0;
    int64_t read_only_clients = 0;
    int64_t request_timeout_seconds = 10;
    int64_t reap_interval_seconds = 60;
    int64_t sweep_timeout_seconds = 60;
    int64_t readonly_plugin_timeout_seconds = 10;
    int64_t restore_timeout_seconds = 1800;
    uint64_t quota_bytes = 0;
};

/// Config.validate (config.go:275-417): every problem in Go's order, joined by
/// "; ". "" when the document is acceptable.
std::string validate(const InitConfig &c) {
    std::vector<std::string> problems;
    const auto add = [&problems](const std::string &text) { problems.push_back(text); };
    struct Named {
        const char *key;
        const std::string *value;
    };
    const Named paths[] = {{"root", &c.root}, {"socket", &c.socket}, {"state", &c.state}, {"view", &c.view}};
    for (const Named &p : paths) {
        if (!absolute_path(*p.value)) {
            add(std::string(p.key) + " must be an absolute canonical path other than /, got " + go_rune_quote(*p.value));
        }
    }
    if (!absolute_path(c.control)) {
        add("control must be an absolute canonical path other than /, got " + go_rune_quote(c.control));
    }
    for (const std::string &prefix : c.project_paths) {
        if (!absolute_path(prefix)) {
            add("project_paths entry " + go_rune_quote(prefix) + " must be an absolute canonical path other than /");
        }
    }
    if (!c.projects.empty() && !absolute_path(c.projects)) {
        add("projects must be absolute or empty, got " + go_rune_quote(c.projects));
    }
    if (!c.log_file.empty() && !absolute_path(c.log_file)) {
        add("log_file must be absolute or empty, got " + go_rune_quote(c.log_file));
    }
    // No configured path may lie inside (or equal) another configured
    // directory (config.go:330-350).
    struct Key {
        const char *name;
        const std::string *path;
    };
    const Key all[] = {{"root", &c.root},         {"state", &c.state},   {"view", &c.view},
                       {"projects", &c.projects}, {"log_file", &c.log_file}, {"socket", &c.socket},
                       {"control", &c.control}};
    const char *const dirs[] = {"root", "state", "view", "projects"};
    const char *const inners[] = {"root", "state", "view", "socket", "log_file", "projects", "control"};
    for (const char *inner : inners) {
        for (const char *outer : dirs) {
            if (std::string_view(inner) == outer) {
                continue;
            }
            const std::string *a = nullptr;
            const std::string *b = nullptr;
            for (const Key &k : all) {
                if (std::string_view(k.name) == inner) {
                    a = k.path;
                }
                if (std::string_view(k.name) == outer) {
                    b = k.path;
                }
            }
            if (a == nullptr || b == nullptr || a->empty() || b->empty()) {
                continue;
            }
            if (*a == *b || a->starts_with(*b + "/")) {
                add(std::string(inner) + " " + go_rune_quote(*a) + " must not be inside or equal to " + outer + " " +
                    go_rune_quote(*b));
            }
        }
    }
    if (c.log_max_bytes < 4096) {
        add("log_max_bytes must be at least 4096");
    }
    if (c.line_max_bytes < 0) {
        add("line_max_bytes must not be negative (0: default, 1 MiB)");
    }
    if (c.log_keep < 1) {
        add("log_keep must be at least 1");
    }
    if (c.migrations_log_max_bytes < 0) {
        add("migrations_log_max_bytes must not be negative (0: default)");
    }
    if (c.checkpoint_depth < 2) {
        add("checkpoint_depth must be at least 2");
    }
    if (c.user_quota != "auto" && c.user_quota != "required" && c.user_quota != "off") {
        add("user_quota must be auto, required or off, got " + go_rune_quote(c.user_quota));
    }
    if (c.maintenance_every < 1) {
        add("maintenance_every must be at least 1");
    }
    if (c.maintenance_interval_seconds < 0) {
        add("maintenance_interval_seconds must not be negative (0: the default, 300)");
    }
    if (c.maintenance_min_interval_seconds < 0) {
        add("maintenance_min_interval_seconds must not be negative");
    }
    if (c.lock_timeout_seconds < 1) {
        add("lock_timeout_seconds must be at least 1");
    }
    if (c.lock_wait_seconds < 1) {
        add("publication_wait_seconds must be at least 1");
    }
    if (c.max_clients < 1) {
        add("max_clients must be at least 1");
    }
    if (c.max_clients_per_uid < 0 || c.read_only_clients < 0) {
        add("max_clients_per_uid and read_only_clients must not be negative");
    }
    if (c.readonly_plugin_timeout_seconds < 0) {
        add("readonly_plugin_timeout_seconds must not be negative (0 means 10)");
    }
    if (c.sweep_timeout_seconds < 1) {
        add("sweep_timeout_seconds must be at least 1");
    }
    if (c.restore_timeout_seconds < 0) {
        add("restore_timeout_seconds must not be negative (0 means 1800)");
    }
    if (c.reap_interval_seconds < 1) {
        add("reap_interval_seconds must be at least 1");
    }
    if (c.request_timeout_seconds < 1) {
        add("request_timeout_seconds must be at least 1");
    }
    if (c.cleanup_timeout_seconds < 1) {
        add("cleanup_timeout_seconds must be at least 1");
    }
    for (const std::string &name : c.protect) {
        if (name.empty()) {
            add("protect must not contain empty names");
        }
    }
    std::string joined;
    for (std::size_t i = 0; i < problems.size(); ++i) {
        if (i > 0) {
            joined += "; ";
        }
        joined += problems[i];
    }
    return joined;
}

/// The JSON json.MarshalIndent(cfg, "", "  ") writes: Go's struct order, the
/// omitempty fields left out while zero, and null for an empty slice (Go's
/// nil slice: "protect": null, not []). encoding/json's escaping of a string.
std::string config_json(const InitConfig &c) {
    std::vector<std::pair<std::string, json::Value>> fields;
    const auto str = [&fields](const char *key, const std::string &value) {
        fields.emplace_back(key, json::Value::string(value));
    };
    const auto num = [&fields](const char *key, uint64_t value) {
        if (value > static_cast<uint64_t>(INT64_MAX)) {
            fields.emplace_back(key, json::Value::number(std::to_string(value)));
        } else {
            fields.emplace_back(key, json::Value::integer(static_cast<int64_t>(value)));
        }
    };
    const auto omit_zero = [](auto value) { return value != 0; };
    str("root", c.root);
    str("socket", c.socket);
    str("state", c.state);
    str("view", c.view);
    str("log_file", c.log_file);
    num("log_max_bytes", static_cast<uint64_t>(c.log_max_bytes));
    num("log_keep", static_cast<uint64_t>(c.log_keep));
    if (omit_zero(c.migrations_log_max_bytes)) {
        num("migrations_log_max_bytes", static_cast<uint64_t>(c.migrations_log_max_bytes));
    }
    if (omit_zero(c.line_max_bytes)) {
        num("line_max_bytes", static_cast<uint64_t>(c.line_max_bytes));
    }
    num("checkpoint_depth", static_cast<uint64_t>(c.checkpoint_depth));
    num("min_free_bytes", c.min_free_bytes);
    if (omit_zero(c.default_reservation_bytes)) {
        num("default_reservation_bytes", c.default_reservation_bytes);
    }
    if (omit_zero(c.default_worktree_reservation_bytes)) {
        num("default_worktree_reservation_bytes", c.default_worktree_reservation_bytes);
    }
    num("max_backend_bytes", c.max_backend_bytes);
    str("user_quota", c.user_quota);
    num("maintenance_every", static_cast<uint64_t>(c.maintenance_every));
    num("maintenance_min_interval_seconds", static_cast<uint64_t>(c.maintenance_min_interval_seconds));
    if (omit_zero(c.maintenance_interval_seconds)) {
        num("maintenance_interval_seconds", static_cast<uint64_t>(c.maintenance_interval_seconds));
    }
    num("lock_timeout_seconds", static_cast<uint64_t>(c.lock_timeout_seconds));
    num("publication_wait_seconds", static_cast<uint64_t>(c.lock_wait_seconds));
    num("cleanup_timeout_seconds", static_cast<uint64_t>(c.cleanup_timeout_seconds));
    if (c.protect.empty()) {
        fields.emplace_back("protect", json::Value::null());
    } else {
        fields.emplace_back("protect", json::Value::strings(c.protect));
    }
    if (!c.projects.empty()) {
        str("projects", c.projects);
    }
    str("control", c.control);
    if (!c.project_paths.empty()) {
        fields.emplace_back("project_paths", json::Value::strings(c.project_paths));
    }
    num("max_clients", static_cast<uint64_t>(c.max_clients));
    if (omit_zero(c.max_clients_per_uid)) {
        num("max_clients_per_uid", static_cast<uint64_t>(c.max_clients_per_uid));
    }
    if (omit_zero(c.read_only_clients)) {
        num("read_only_clients", static_cast<uint64_t>(c.read_only_clients));
    }
    num("request_timeout_seconds", static_cast<uint64_t>(c.request_timeout_seconds));
    num("reap_interval_seconds", static_cast<uint64_t>(c.reap_interval_seconds));
    num("sweep_timeout_seconds", static_cast<uint64_t>(c.sweep_timeout_seconds));
    num("readonly_plugin_timeout_seconds", static_cast<uint64_t>(c.readonly_plugin_timeout_seconds));
    num("restore_timeout_seconds", static_cast<uint64_t>(c.restore_timeout_seconds));
    if (omit_zero(c.quota_bytes)) {
        num("quota_bytes", c.quota_bytes);
    }
    return json::Value::object(std::move(fields)).dump_indent("", "  ");
}

/// os.MkdirAll(PATH, MODE) with any umask (the init command sets 0027, the
/// modes do not depend on the caller's), and the mode set on what it makes.
std::expected<void, std::string> mkdir_all_mode(const std::string &path, mode_t mode) {
    if (path.empty()) {
        return std::unexpected(ovl::sys::stdfs::io_error_text(ENOENT));
    }
    // os.MkdirAll first stats PATH itself. This matters when an ancestor is a
    // file: Go reports PATH as "not a directory", rather than reporting that
    // ancestor's mkdir EEXIST.
    struct stat target {};
    if (::stat(path.c_str(), &target) == 0) {
        if (S_ISDIR(target.st_mode)) {
            return {};
        }
        return std::unexpected(go_path_error("mkdir", path, ENOTDIR));
    }
    if (errno != ENOENT) {
        // os.MkdirAll's initial Stat sees ENOTDIR for an ancestor file, then
        // starts at the parent and returns the file component's mkdir error.
        std::string ancestor = path;
        while (true) {
            const std::size_t slash = ancestor.rfind('/');
            if (slash == std::string::npos || slash == 0) {
                break;
            }
            ancestor.resize(slash);
            if (::stat(ancestor.c_str(), &target) == 0 && !S_ISDIR(target.st_mode)) {
                return std::unexpected(go_path_error("mkdir", ancestor, ENOTDIR));
            }
        }
        return std::unexpected(go_path_error("mkdir", path, errno));
    }
    std::string partial;
    struct stat st {};
    std::size_t at = 0;
    while (at <= path.size()) {
        const auto slash = path.find('/', at);
        const std::string part = path.substr(at, slash == std::string::npos ? std::string::npos : slash - at);
        if (!part.empty()) {
            partial += (partial.empty() || partial.back() == '/' ? "" : "/") + part;
            if (::mkdir(partial.c_str(), mode) != 0) {
                const int err = errno;
                // stat, as Go's os.MkdirAll does on EEXIST: an existing
                // directory is success, anything else there is its own error.
                const bool exists = err == EEXIST && ::stat(partial.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
                if (!exists) {
                    return std::unexpected(go_path_error("mkdir", partial, err));
                }
            }
        } else if (at == 0) {
            partial = "/";
        }
        if (slash == std::string::npos) {
            break;
        }
        at = slash + 1;
    }
    return {};
}

int run_init(const std::vector<std::string> &args) {
    // The unit's UMask=0027 (main.go:249-255): init makes the service's
    // directories, so their modes do not depend on the caller's umask.
    (void)::umask(0027);
    FlagSet flags;
    flags.name = "init";
    InitConfig cfg;
    std::string out;
    flags.string_flag("config", "path of the config file to create (required)", &out);
    flags.string_flag("root", "backend directory (required)", &cfg.root);
    flags.string_flag("socket", "plugin socket path inside a private directory (required)", &cfg.socket);
    flags.string_flag("state", "publication/lease state directory (required)", &cfg.state);
    flags.string_flag("view", "stable build mount path (required)", &cfg.view);
    flags.string_flag("projects", "directory of canonical project repositories and settings (empty: none)", &cfg.projects);
    flags.string_flag("log-file", "JSON audit log path (empty: stderr only)", &cfg.log_file);
    const std::size_t log_max = flags.int64_flag("log-max-bytes", "rotate the audit log at this size", cfg.log_max_bytes);
    const std::size_t log_keep = flags.int_flag("log-keep", "rotated audit logs to keep", cfg.log_keep);
    const std::size_t migrations = flags.int64_flag("migrations-log-max-bytes",
                                            "bound of <state>/format_migrations.log (0: 1 MiB)", cfg.migrations_log_max_bytes);
    const std::size_t line_max = flags.int64_flag(
        "line-max-bytes", "bound of one pending output line held in memory while a child prints without newlines (0: 1 MiB)",
        cfg.line_max_bytes);
    const std::size_t checkpoint = flags.int_flag("checkpoint-depth", "flatten a parent chain of this many layers", cfg.checkpoint_depth);
    const std::size_t min_free = flags.uint_flag("min-free-bytes", "free bytes required to admit a build", cfg.min_free_bytes);
    const std::size_t default_reservation = flags.uint_flag(
        "default-reservation-bytes",
        "reservation floor of a ledger job kind other than worktree and folder (B3; none is admitted now)",
        cfg.default_reservation_bytes);
    const std::size_t default_worktree = flags.uint_flag(
        "default-worktree-reservation-bytes", "reservation of a worktree never measured for its project (B3)",
        cfg.default_worktree_reservation_bytes);
    const std::size_t max_backend = flags.uint_flag("max-backend-bytes", "cap on total snapshot usage; 0 disables", cfg.max_backend_bytes);
    const std::size_t maintenance_every = flags.int_flag("maintenance-every", "sweep on every Nth admission", cfg.maintenance_every);
    const std::size_t maintenance_min = flags.int_flag("maintenance-min-interval", "seconds between sweeps forced by low space",
                                               cfg.maintenance_min_interval_seconds);
    const std::size_t maintenance = flags.int_flag("maintenance-interval",
                                           "seconds between background sweeps of the serving process",
                                           cfg.maintenance_interval_seconds);
    const std::size_t lock_timeout = flags.int_flag("lock-timeout", "seconds to wait for the maintenance lock", cfg.lock_timeout_seconds);
    const std::size_t lock_wait =
        flags.int_flag("publication-wait", "seconds the long lock waits are bounded by", cfg.lock_wait_seconds);
    const std::size_t cleanup = flags.int_flag("cleanup-timeout", "seconds allowed for failure-path RPCs", cfg.cleanup_timeout_seconds);
    const std::size_t max_clients = flags.int_flag("max-clients", "client connections the daemon serves at once", cfg.max_clients);
    const std::size_t max_clients_per_uid = flags.int_flag(
        "max-clients-per-uid", "of max_clients, connections one peer uid holds at once (0: min(64, max_clients))",
        cfg.max_clients_per_uid);
    const std::size_t read_only_clients =
        flags.int_flag("read-only-clients", "connections kept beside max_clients for read-only commands (0: 16)",
                       cfg.read_only_clients);
    const std::size_t request_timeout =
        flags.int_flag("request-timeout", "seconds a client may take to send its request", cfg.request_timeout_seconds);
    const std::size_t readonly_plugin = flags.int_flag(
        "readonly-plugin-timeout",
        "seconds each plugin call of status, list and ps may take before it fails naming the operation",
        cfg.readonly_plugin_timeout_seconds);
    const std::size_t sweep_timeout = flags.int_flag(
        "sweep-timeout", "seconds one sweep may hold the maintenance lock before it stops removing (exit 75)",
        cfg.sweep_timeout_seconds);
    const std::size_t quota = flags.uint_flag("quota-bytes", "the service's configured user quota (0: none configured)", cfg.quota_bytes);
    const std::size_t restore = flags.int_flag(
        "restore-timeout",
        "seconds one project's restore (its seed) may run after a store loss before it is killed and retried later",
        cfg.restore_timeout_seconds);
    const std::size_t reap = flags.int_flag("reap-interval",
                                    "seconds between the daemon's removals of abandoned transient snapshots",
                                    cfg.reap_interval_seconds);
    std::vector<std::string> protect;
    flags.list_flag("protect", "snapshot name every sweep keeps (repeatable)", &protect);
    std::vector<std::string> project_paths;
    flags.list_flag("project-path", "directory under which project paths may lie (repeatable)", &project_paths);
    flags.string_flag("user-quota", "auto, required or off", &cfg.user_quota);
    flags.string_flag("control", "the daemon's control socket for clients", &cfg.control);
    if (auto code = flags.parse(args); code) {
        // initPipeline wraps flag.ErrHelp as usageError, unlike dispatch's
        // other command parsers.
        const std::string error = flags.failure_text.empty() ? "flag: help requested" : flags.failure_text;
        early_failure(error, kExitUsage);
        return kExitUsage;
    }
    // The flag values land in cfg through the spec's parsed int/uint values.
    cfg.log_max_bytes = flags.flags[log_max].int_value.value_or(cfg.log_max_bytes);
    cfg.log_keep = flags.flags[log_keep].int_value.value_or(cfg.log_keep);
    cfg.migrations_log_max_bytes = flags.flags[migrations].int_value.value_or(cfg.migrations_log_max_bytes);
    cfg.line_max_bytes = flags.flags[line_max].int_value.value_or(cfg.line_max_bytes);
    cfg.checkpoint_depth = flags.flags[checkpoint].int_value.value_or(cfg.checkpoint_depth);
    cfg.min_free_bytes = flags.flags[min_free].uint_value.value_or(cfg.min_free_bytes);
    cfg.default_reservation_bytes = flags.flags[default_reservation].uint_value.value_or(cfg.default_reservation_bytes);
    cfg.default_worktree_reservation_bytes =
        flags.flags[default_worktree].uint_value.value_or(cfg.default_worktree_reservation_bytes);
    cfg.max_backend_bytes = flags.flags[max_backend].uint_value.value_or(cfg.max_backend_bytes);
    cfg.maintenance_every = flags.flags[maintenance_every].int_value.value_or(cfg.maintenance_every);
    cfg.maintenance_min_interval_seconds =
        flags.flags[maintenance_min].int_value.value_or(cfg.maintenance_min_interval_seconds);
    cfg.maintenance_interval_seconds = flags.flags[maintenance].int_value.value_or(cfg.maintenance_interval_seconds);
    cfg.lock_timeout_seconds = flags.flags[lock_timeout].int_value.value_or(cfg.lock_timeout_seconds);
    cfg.lock_wait_seconds = flags.flags[lock_wait].int_value.value_or(cfg.lock_wait_seconds);
    cfg.cleanup_timeout_seconds = flags.flags[cleanup].int_value.value_or(cfg.cleanup_timeout_seconds);
    cfg.max_clients = flags.flags[max_clients].int_value.value_or(cfg.max_clients);
    cfg.max_clients_per_uid = flags.flags[max_clients_per_uid].int_value.value_or(cfg.max_clients_per_uid);
    cfg.read_only_clients = flags.flags[read_only_clients].int_value.value_or(cfg.read_only_clients);
    cfg.request_timeout_seconds = flags.flags[request_timeout].int_value.value_or(cfg.request_timeout_seconds);
    cfg.readonly_plugin_timeout_seconds = flags.flags[readonly_plugin].int_value.value_or(cfg.readonly_plugin_timeout_seconds);
    cfg.sweep_timeout_seconds = flags.flags[sweep_timeout].int_value.value_or(cfg.sweep_timeout_seconds);
    cfg.quota_bytes = flags.flags[quota].uint_value.value_or(cfg.quota_bytes);
    cfg.restore_timeout_seconds = flags.flags[restore].int_value.value_or(cfg.restore_timeout_seconds);
    cfg.reap_interval_seconds = flags.flags[reap].int_value.value_or(cfg.reap_interval_seconds);
    cfg.protect = protect;
    cfg.project_paths = project_paths;

    const auto usage_error = [](const std::string &message) {
        // initPipeline returns a usageError before setupLogging runs: the early
        // package logger's record, component=workspaced exit=2 (measured:
        // `init` with a relative -config prints exactly that line).
        early_failure(message, kExitUsage);
        return kExitUsage;
    };
    if (!flags.positional.empty() || !absolute_path(out)) {
        return usage_error("init requires an absolute -config path and no positional arguments");
    }
    if (const std::string problems = validate(cfg); !problems.empty()) {
        return usage_error(problems);
    }
    // The directories initPipeline makes, each with its own mode
    // (config.go:471-492).
    const auto state_dir = [&](const char *name) { return join_path(cfg.state, name); };
    const std::vector<std::pair<std::string, mode_t>> dirs = {
        {cfg.root, 0700},
        {dir_of(cfg.socket), 0700},
        {cfg.state, 0700},
        {state_dir("leases"), 0700},
        {state_dir("locks"), 0700},
        {state_dir("mnt"), 0700},
    };
    // The modes above are the final ones: Go's main.go set UMask=0027 for init
    // (main.go:249-255) and every directory it makes carries the mode its call
    // passes, so mkdir_all_mode applies the mode itself.
    for (const auto &[dir, mode] : dirs) {
        if (auto made = mkdir_all_mode(dir, mode); !made) {
            early_failure("init: create " + dir + ": " + made.error(), kExitFailure);
            return kExitFailure;
        }
    }
    if (!cfg.projects.empty()) {
        if (auto made = mkdir_all_mode(cfg.projects, 0750); !made) {
            early_failure("init: create projects " + made.error(), kExitFailure);
            return kExitFailure;
        }
    }
    if (auto made = mkdir_all_mode(cfg.view, 0755); !made) {
        early_failure("init: create view " + cfg.view + ": " + made.error(), kExitFailure);
        return kExitFailure;
    }
    {
        auto entries = ovl::sys::stdfs::read_dir(cfg.view);
        const std::string err_text = entries ? "<nil>" : ovl::sys::stdfs::io_error_text(entries.error());
        if (!entries || !entries->empty()) {
            early_failure("init: view " + cfg.view + " must be an empty directory (err=" + err_text + ")", kExitFailure);
            return kExitFailure;
        }
    }
    if (!cfg.log_file.empty()) {
        if (auto made = mkdir_all_mode(dir_of(cfg.log_file), 0750); !made) {
            early_failure("init: create log directory: " + made.error(), kExitFailure);
            return kExitFailure;
        }
    }
    // migrateState: a new state records this release's format. The migration
    // ladder is empty (the port reads one format), and a recorded format it
    // does not read is the refusal identity.go's unsupportedFormat states.
    Layout layout;
    layout.root = cfg.root;
    layout.state = cfg.state;
    layout.projects = cfg.projects;
    layout.control = cfg.control;
    {
        const FormatRecord format = read_state_format(cfg.state);
        std::string error;
        int code = kExitFailure;
        if (!format.error.empty()) {
            error = format.error;
        } else if (format.unsupported) {
            error = unsupported_format(go_rune_quote(format.shown));
            code = kExitRefused;
        } else if (format.version > kStateFormatVersion) {
            error = unsupported_format(std::to_string(format.version));
            code = kExitRefused;
        } else if (format.version < kStateFormatVersion) {
            error = unsupported_format(std::to_string(format.version));
            code = kExitRefused;
        }
        if (!error.empty()) {
            early_failure("init: " + error, code);
            return code;
        }
        if (!format.recorded || format.version != kStateFormatVersion) {
            if (auto wrote = write_format_version(layout, kStateFormatVersion); !wrote) {
                early_failure("init: state format migration: record format " + std::to_string(kStateFormatVersion) +
                                  ": " + wrote.error().to_string(),
                              kExitFailure);
                return kExitFailure;
            }
        }
    }
    // writeStoreID: the store's identity, compared by the daemon at every
    // start.
    if (auto wrote = write_store_id(layout); !wrote) {
        early_failure("init: " + wrote.error().to_string(), kExitFailure);
        return kExitFailure;
    }
    const std::string data = config_json(cfg);
    const int fd = ::open(out.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) {
        const int err = errno;
        early_failure("init: create config " + out + " (refusing to overwrite): " + go_path_error("open", out, err),
                      kExitFailure);
        return kExitFailure;
    }
    const std::string body = data + "\n";
    bool wrote_ok = true;
    std::string write_error;
    {
        std::string_view bytes(body);
        while (!bytes.empty()) {
            auto n = ovl::sys::write(fd, bytes);
            if (!n || *n == 0) {
                wrote_ok = false;
                write_error = ovl::sys::stdfs::io_error_text(n.error().err);
                break;
            }
            bytes.remove_prefix(*n);
        }
    }
    if (wrote_ok) {
        if (auto synced = ovl::sys::fsync(fd); !synced) {
            wrote_ok = false;
            write_error = ovl::sys::stdfs::io_error_text(synced.error().err);
        }
    }
    if (::close(fd) != 0 && wrote_ok) {
        wrote_ok = false;
        write_error = ovl::sys::stdfs::io_error_text(errno);
    }
    // (Go joins the write, sync and close errors; the first is the sentence.)
    if (!wrote_ok) {
        early_failure("init: write config " + out + ": " + write_error, kExitFailure);
        return kExitFailure;
    }
    write_fd(STDOUT_FILENO, out + "\n");
    return 0;
}

int run_journal_points_in(const std::vector<std::string> &args) {
    (void)args;
    write_fd(STDOUT_FILENO, format_journal_points());
    return 0;
}

} // namespace init_detail

int run_init(const std::vector<std::string> &args) { return init_detail::run_init(args); }
int run_journal_points(const std::vector<std::string> &args) { return init_detail::run_journal_points_in(args); }

} // namespace ws::commands

// SPDX-License-Identifier: GPL-2.0-or-later
//
// See request_updown.hpp. Every message and exit status below is Go's for the
// same request, named by the source it comes from:
//
//   - the request-id line and the identity of every record (ops.go
//     setupLogging:82-107, 140): `request=ID` (the invocation id when the
//     request has none), the line only in the request's first process and
//     only when the request is not quiet.
//   - the flag parse (the flag package, as main.go:349-355 calls it: Parse
//     prints the flags set up so far, then the error; dispatch returns
//     usageError{err}, so the error is also the main.go:129-135 record).
//   - the positional-argument refusal (main.go:421-424).
//   - the up and down commands (main.go:449-467) on the landed ports
//     (project.hpp project_up / project_down, overlay_base.hpp overlay_up).
//   - the final error: one ERROR record (main.go:129-135), then the exit
//     exitCode gives the error (main.go:185-200).
//
// stderr is Go's clientStderr (ops.go asyncWriter): segments are written by
// one thread, a line that reaches line_max and goes on continues after
// "[line truncated after N bytes]\n", and a full queue drops a segment
// (counted, with the decisive lines, at the end). stdout is Go's
// clientStdout (ops.go lockedBuffer): written once after the command, so a
// client that does not read it can neither block a command nor change its
// outcome.

#include "core/request_updown.hpp"

#include <fcntl.h>
#include <linux/memfd.h>
#include <poll.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/audit.hpp"
#include "core/control_protocol.hpp"
#include "core/json_go.hpp"
#include "core/overlay_base.hpp"
#include "core/overlay_seed.hpp"
#include "core/project.hpp"
#include "core/snapstore.hpp"
#include "core/sysx.hpp"
#include "sys/stdfs.hpp"

namespace ws::request {

namespace {

using commands::EngineConfig;

using control::kExitFailure;
using control::kExitTempfail;
using control::kExitUsage;
using control::kRequestEnv;
using control::kRequestQuietEnv;

/// requestTopEnv (ops.go): set in the request's first process.
constexpr std::string_view kRequestTopEnv = "BUILD_SNAPSHOTTER_REQUEST_TOP";
/// lineTruncationMarker (ops.go:457-461).
constexpr std::string_view kTruncationMark = "[line truncated after ";

void write_fd(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        const ssize_t n = ::write(fd, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return;
        }
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
}

/// The text Go writes for a duration in a message: time.Duration prints a
/// whole number of seconds as "20s" and a fraction with its unit
/// ("1.5s", "1500ms"), which the ports' go_seconds does not.
std::string go_duration(std::chrono::milliseconds ms) {
    if (ms.count() == 0) {
        return "0s";
    }
    if (ms.count() % 1000 == 0) {
        return std::to_string(ms.count() / 1000) + "s";
    }
    std::string out = std::to_string(ms.count()) + "ms";
    while (out.size() > 2 && out[out.size() - 3] == '0') {
        out.erase(out.size() - 2, 1);
    }
    return out;
}

/// readIdle (modules.go:285-329): copies FD into OUT until EOF; poll waits at
/// most IDLE for each read; more than LIMIT bytes is TooLarge and no byte for
/// IDLE is Idle. The descriptor is left exactly as it is — its blocking mode
/// belongs to the client.
enum class ReadIdle { Ok, Idle, TooLarge, Io };

struct ReadIdleResult {
    ReadIdle kind = ReadIdle::Ok;
    int errno_value = 0;
    int64_t n = 0;
};

ReadIdleResult read_idle(int fd, std::chrono::milliseconds idle, int64_t limit, std::string *out) {
    ReadIdleResult res;
    std::vector<char> buf(1 << 20);
    for (;;) {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        const int waited = ::poll(&pfd, 1, static_cast<int>(idle.count()));
        if (waited < 0) {
            if (errno == EINTR) {
                continue;
            }
            res.kind = ReadIdle::Io;
            res.errno_value = errno;
            return res;
        }
        if (waited == 0) {
            res.kind = ReadIdle::Idle;
            return res;
        }
        const ssize_t got = ::read(fd, buf.data(), buf.size());
        if (got < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                continue;
            }
            res.kind = ReadIdle::Io;
            res.errno_value = errno;
            return res;
        }
        if (got == 0) {
            return res;
        }
        if (res.n + got > limit) {
            res.kind = ReadIdle::TooLarge;
            return res;
        }
        out->append(buf.data(), static_cast<std::size_t>(got));
        res.n += got;
    }
}

/// time.Now() as slog's TextHandler writes the time attribute: RFC3339Nano
/// in the zone the process runs in.
std::string now_rfc3339_nano() {
    const auto now = std::chrono::system_clock::now();
    const auto secs = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch());
    const auto nanos =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch() - secs).count();
    const std::time_t t = static_cast<std::time_t>(secs.count());
    const sysx::LocalTime local = sysx::local_time(static_cast<int64_t>(t));
    if (!local.ok) {
        return format_rfc3339_nano(1970, 1, 1, 0, 0, 0, static_cast<int>(nanos), 0);
    }
    return format_rfc3339_nano(local.year, local.month, local.day, local.hour, local.minute, local.second,
                               static_cast<int>(nanos), local.offset_seconds);
}

// ---- the errors exitCode reads (main.go:185-200) ---------------------------

/// The command's error: the exitCode class it belongs to, and its text.
enum class Kind { Other, Usage, Refusal };

/// exitCode (main.go:185-200) as the up and down commands can produce it:
/// a usage error is 2, a refusal 75, anything else 1. (exitStatus and
/// exec.ExitError come from paths these commands do not have.)
int exit_code_of(Kind kind) {
    switch (kind) {
    case Kind::Usage:
        return kExitUsage;
    case Kind::Refusal:
        return kExitTempfail;
    case Kind::Other:
        break;
    }
    return kExitFailure;
}

/// The class of a landed port's failure, read through Go's exitCode
/// (main.go:185-200) wrappers: a refused argument is EINVAL (the errno of
/// every usage sentence a port carries: project.cpp "up: path ... must be
/// absolute", purge_refusal, the project file's problems), and a refusal is
/// the errno of the sentence Go wraps in refusal{}:
///
///   - the busy up lock (project.cpp:462 "retry when it is done", EAGAIN;
///     project.go upLockWithin) and its lock timeout (also EAGAIN here, as
///     Go's upLock reports every lockFile failure by that sentence);
///   - a stream a client stopped sending (ETIMEDOUT, Go's errIdle);
///   - overlay_base.cpp's EAGAIN "up: ... (up --source from a checkout that
///     has it)" (git_source.go:146 refusal{...}) and "the published line ...
///     kept moving" (git_source.go:265 refusal{...});
///   - the ledger's EDQUOT (overlay_base.cpp byte_refusal / entry_refusal).
/// Everything else is exit 1, exitCode's own fallthrough.
Kind kind_of(const IoError &error) {
    if (error.classification == IoError::Classification::Usage) {
        return Kind::Usage;
    }
    switch (error.errno_value) {
    case EINVAL:
        return Kind::Usage;
    case EAGAIN:
    case ETIMEDOUT:
    case EDQUOT:
        return Kind::Refusal;
    default:
        break;
    }
    return Kind::Other;
}

// ---- the client's stderr: ops.go asyncWriter (524-590) ---------------------

constexpr std::size_t kKeptLines = 16;

/// ClientStderr is the client-facing stderr. write() never waits for the
/// reader: a full queue drops the segment and counts it.
class ClientStderr {
public:
    ClientStderr(std::string name, int line_max, int depth = 256)
        : name_(std::move(name)), depth_(depth), line_max_(line_max > 0 ? line_max : kDefaultLineMaxBytes),
          thread_([this] { run(); }) {}
    ClientStderr(const ClientStderr &) = delete;
    ClientStderr &operator=(const ClientStderr &) = delete;
    ~ClientStderr() { flush(); }

    void write(std::string_view bytes) {
        std::lock_guard lock(mu_);
        std::string_view rest = bytes;
        while (!rest.empty()) {
            if (partial_.size() >= static_cast<std::size_t>(line_max_) && rest.front() != '\n') {
                const std::string marker =
                    std::string(kTruncationMark) + std::to_string(partial_.size()) + " bytes]\n";
                const std::string line = partial_ + marker;
                partial_.clear();
                emit_line(line);
                queue_or_drop(marker);
                continue;
            }
            int room = line_max_ - static_cast<int>(partial_.size());
            if (room <= 0) {
                room = static_cast<int>(rest.size());
            }
            std::size_t take = std::min(rest.size(), static_cast<std::size_t>(room));
            const std::size_t nl = rest.find('\n');
            if (nl != std::string_view::npos && nl < take) {
                take = nl + 1;
            }
            std::string segment(rest.substr(0, take));
            rest.remove_prefix(take);
            partial_ += segment;
            if (segment.back() == '\n') {
                emit_line(partial_);
                partial_.clear();
            }
            queue_or_drop(segment);
        }
    }

    /// flush waits for the reader and is the process's last act (ops.go
    /// flush). A line cut at the bound is decisive: when its marker's slot
    /// was dropped, the count and the decisive lines follow.
    void flush() {
        std::vector<std::string> replay;
        int64_t dropped = 0;
        {
            std::lock_guard lock(mu_);
            if (flushed_) {
                return;
            }
            flushed_ = true;
            closed_ = true;
            dropped = dropped_;
            replay = decisive_;
        }
        cv_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
        if (dropped > 0) {
            const std::string note = std::string(kProgramName) + ": " + std::to_string(dropped) +
                                     " output segments of " + name_ +
                                     " were not written to stderr because it was not read in time; the lines "
                                     "that explain the outcome follow again\n";
            write_fd(STDERR_FILENO, note);
            for (const std::string &line : replay) {
                write_fd(STDERR_FILENO, line);
            }
        }
    }

private:
    void queue_or_drop(const std::string &segment) {
        if (closed_) {
            return;
        }
        if (static_cast<int>(queue_.size()) >= depth_) {
            ++dropped_;
            return;
        }
        queue_.push_back(segment);
        cv_.notify_one();
    }

    void emit_line(const std::string &line) {
        if (line.find("level=ERROR") == std::string::npos && line.find(kTruncationMark) == std::string::npos) {
            return;
        }
        decisive_.push_back(line);
        if (decisive_.size() > kKeptLines) {
            decisive_.erase(decisive_.begin(), decisive_.end() - static_cast<long>(kKeptLines));
        }
    }

    void run() {
        for (;;) {
            std::string segment;
            {
                std::unique_lock lock(mu_);
                cv_.wait(lock, [this] { return closed_ || !queue_.empty(); });
                if (queue_.empty()) {
                    return;
                }
                segment = std::move(queue_.front());
                queue_.pop_front();
            }
            write_fd(STDERR_FILENO, segment);
        }
    }

    std::string name_;
    int depth_;
    int line_max_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    std::string partial_;
    std::vector<std::string> decisive_;
    int64_t dropped_ = 0;
    bool closed_ = false;
    bool flushed_ = false;
    std::thread thread_;
};

// ---- the process's logger: ops.go setupLogging -----------------------------

std::string level_name(Level level) {
    switch (level) {
    case Level::Debug:
        return "DEBUG";
    case Level::Info:
        return "INFO";
    case Level::Warn:
        return "WARN";
    case Level::Error:
        return "ERROR";
    }
    return "INFO";
}

/// slog's TextHandler value (appendTextValue): a string is Quote'd only when
/// it is empty or carries a space, '=', '"' or a control byte.
std::string text_value(std::string_view value) {
    bool need_quote = value.empty();
    for (unsigned char c : value) {
        if (c < 0x20 || c == 0x7f || c == '"' || c == '=' || c == ' ') {
            need_quote = true;
            break;
        }
    }
    return need_quote ? slog_json_string(value) : std::string(value);
}

std::string attr_value(const Attr &attr) {
    switch (attr.kind) {
    case Attr::Kind::Int:
        return std::to_string(attr.i);
    case Attr::Kind::Uint:
        return std::to_string(attr.u);
    case Attr::Kind::Bool:
        return attr.b ? "true" : "false";
    case Attr::Kind::Float:
        return json_float_text(attr.f);
    case Attr::Kind::Duration:
        return std::to_string(attr.i);
    case Attr::Kind::List:
    case Attr::Kind::Json:
        return attr.text;
    case Attr::Kind::String:
        break;
    }
    return text_value(attr.text);
}

/// CommandLog is setupLogging's identity and handlers for one command: the
/// request-id line of the request's first process, the records' With
/// attributes, and the client's two streams.
class CommandLog {
public:
    /// OP is the command; REQUEST the daemon's id for the request (empty when
    /// the command runs on its own); LINE_MAX the config's line_max_bytes.
    CommandLog(std::string op, std::string request, int line_max)
        : op_(std::move(op)), stderr_("the log", line_max) {
        invocation_ = new_short_id();
        request_ = request.empty() ? invocation_ : std::move(request);
        if (!request.empty() && sysx::get_env(kRequestTopEnv).empty()) {
            ::setenv(std::string(kRequestTopEnv).c_str(), "1", 1);
            if (sysx::get_env(kRequestQuietEnv) != "1") {
                const std::string name(kProgramName);
                write_fd(STDERR_FILENO,
                         name + ": request " + request_ + " (explain: " + name + " explain " + request_ + ")\n");
            }
        }
    }

    /// What a command prints for its client (Go's clientStdout).
    void stdout_text(std::string_view text) { stdout_ += text; }

    /// One record: time, level, msg, then the With attributes (component, op,
    /// request unless the op is daemon, invocation, pid), then ATTRS.
    void record(Level level, std::string_view msg, const std::vector<Attr> &attrs) { record_for(op_, level, msg, attrs); }

    /// overlaySeed runs the engine as `run -commit`, so its publication
    /// lifecycle records belong to that child command rather than its up parent.
    void record_for(std::string_view operation, Level level, std::string_view msg, const std::vector<Attr> &attrs) {
        std::string line = "time=" + now_rfc3339_nano() + " level=" + level_name(level) +
                           " msg=" + slog_json_string(msg) + " component=" + text_value(kProgramName) +
                           " op=" + text_value(operation);
        if (operation != "daemon") {
            line += " request=" + text_value(request_);
        }
        line += " invocation=" + text_value(invocation_) + " pid=" + std::to_string(sysx::get_pid());
        for (const Attr &attr : attrs) {
            line += " " + attr.key + "=" + attr_value(attr);
        }
        line.push_back('\n');
        stderr_.write(line);
    }

    /// flushClient: the client's stdout, then every segment of its stderr.
    void flush() {
        write_fd(STDOUT_FILENO, stdout_);
        stdout_.clear();
        stderr_.flush();
    }

private:
    std::string op_;
    std::string request_;
    std::string invocation_;
    ClientStderr stderr_;
    std::string stdout_;
};

// ---- the flag package (flag.go), as main.go:349-355 uses it ----------------

struct Flag {
    std::string name;
    char type = '\0'; // 'b' bool, 's' string, 'i' int
    std::string usage;
    /// PrintDefaults' " (default V)" text; empty when the zero value is the
    /// default.
    std::string default_text;
};

/// FlagSet is flag.NewFlagSet(COMMAND, ContinueOnError) with main.go's
/// declarations. A value is kept as the flag's %v (an int as its decimal, a
/// bool as true/false): the last Set of a name wins, as the flag's own
/// variable does.
struct FlagSet {
    std::string name;
    std::vector<Flag> flags;
    std::vector<std::pair<std::string, std::string>> values;
    std::vector<std::string> positional;

    std::string str(std::string_view flag_name) const {
        for (const auto &item : values) {
            if (item.first == flag_name) {
                return item.second;
            }
        }
        return {};
    }

    int64_t integer(std::string_view flag_name, int64_t fallback) const {
        const std::string text = str(flag_name);
        return text.empty() ? fallback : std::strtoll(text.c_str(), nullptr, 10);
    }

    bool boolean(std::string_view flag_name) const { return str(flag_name) == "true"; }

    /// parseOne (flag.go): false when the word stops the parse — a refusal
    /// (REFUSAL says why) or -h/-help (REFUSAL.help), or a positional word
    /// (REFUSAL.message empty, positional set).
    struct Refusal {
        std::string message;
        bool help = false;
    };

    bool parse_one(std::size_t &i, const std::vector<std::string> &args, Refusal &refusal, std::string &value) {
        const std::string &arg = args[i];
        if (arg.size() < 2 || arg[0] != '-') {
            positional.assign(args.begin() + static_cast<long>(i), args.end());
            return false;
        }
        std::size_t minuses = 1;
        if (arg[1] == '-') {
            minuses = 2;
            if (arg.size() == 2) {
                positional.assign(args.begin() + static_cast<long>(i) + 1, args.end());
                return false;
            }
        }
        const std::string word = arg.substr(minuses);
        if (word.empty() || word[0] == '-' || word[0] == '=') {
            refusal.message = "bad flag syntax: " + arg;
            return false;
        }
        const auto eq = word.find('=');
        const std::string flag_name = word.substr(0, eq);
        std::string raw;
        bool has_value = eq != std::string::npos;
        if (has_value) {
            raw = word.substr(eq + 1);
        }
        const Flag *flag = find(flag_name);
        if (flag == nullptr) {
            if (flag_name == "help" || flag_name == "h") {
                refusal.help = true;
                return false;
            }
            refusal.message = "flag provided but not defined: -" + flag_name;
            return false;
        }
        if (flag->type == 'b') {
            if (!has_value) {
                raw = "true";
            }
            auto parsed = parse_bool(raw);
            if (!parsed) {
                refusal.message = "invalid boolean value " + control::go_quote(raw) + " for -" + flag_name;
                return false;
            }
            raw = *parsed ? "true" : "false";
        } else if (!has_value) {
            if (i + 1 >= args.size()) {
                refusal.message = "flag needs an argument: -" + flag_name;
                return false;
            }
            ++i;
            raw = args[i];
        }
        if (flag->type == 'i') {
            std::string message;
            if (!parse_int(raw, message)) {
                refusal.message = "invalid value " + control::go_quote(raw) + " for flag -" + flag_name + ": " +
                                  message;
                return false;
            }
            value = std::to_string(std::strtoll(raw.c_str(), nullptr, 0));
        } else {
            value = raw;
        }
        set(flag_name, value);
        return true;
    }

    /// PrintDefaults (flag.go): name order, "  -name" and its type when the
    /// name is longer than one letter, "    \tusage", " (default V)".
    std::string usage_text() const {
        std::string b = "Usage of " + name + ":\n";
        std::vector<const Flag *> sorted;
        for (const Flag &flag : flags) {
            sorted.push_back(&flag);
        }
        std::sort(sorted.begin(), sorted.end(), [](const Flag *a, const Flag *b) { return a->name < b->name; });
        for (const Flag *flag : sorted) {
            b += "  -" + flag->name;
            if (flag->name.size() > 1 && flag->type == 's') {
                b += " string";
            } else if (flag->name.size() > 1 && flag->type == 'i') {
                b += " int";
            }
            b += "\n    \t" + flag->usage;
            if (!flag->default_text.empty()) {
                b += " (default " + flag->default_text + ")";
            }
            b += "\n";
        }
        return b;
    }

private:
    const Flag *find(const std::string &flag_name) const {
        for (const Flag &flag : flags) {
            if (flag.name == flag_name) {
                return &flag;
            }
        }
        return nullptr;
    }

    void set(const std::string &flag_name, const std::string &value) {
        for (auto &item : values) {
            if (item.first == flag_name) {
                item.second = value;
                return;
            }
        }
        values.emplace_back(flag_name, value);
    }

    /// strconv.ParseBool (boolValue.Set).
    static std::optional<bool> parse_bool(const std::string &value) {
        if (value == "1" || value == "t" || value == "T" || value == "TRUE" || value == "true" || value == "True") {
            return true;
        }
        if (value == "0" || value == "f" || value == "F" || value == "FALSE" || value == "false" ||
            value == "False") {
            return false;
        }
        return std::nullopt;
    }

    /// strconv.ParseInt(value, 0, 0) for an int flag's Set: base 0, then the
    /// int range. MESSAGE is the numError's Err text.
    static bool parse_int(const std::string &value, std::string &message) {
        if (value.empty()) {
            message = "parse error";
            return false;
        }
        std::vector<char> text(value.begin(), value.end());
        text.push_back('\0');
        char *end = nullptr;
        errno = 0;
        const long long parsed = std::strtoll(text.data(), &end, 0);
        if (end == text.data() || *end != '\0') {
            message = "parse error";
            return false;
        }
        if (errno == ERANGE) {
            message = "value out of range";
            return false;
        }
        // Set of an int flag: strconv.Atoi's range check on the same digits.
        errno = 0;
        (void)std::strtol(value.c_str(), &end, 0);
        if (errno == ERANGE) {
            message = "value out of range";
            return false;
        }
        (void)parsed;
        return true;
    }
};

/// The set main.go declares for COMMAND; nothing for another command.
std::optional<FlagSet> flag_set_of(const std::string &command) {
    FlagSet set;
    set.name = command;
    set.flags.push_back({"config", 's', "pipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)", ""});
    if (command == "up") {
        set.flags.push_back({"file-fd", 'i', "descriptor carrying the project file (required)", "-1"});
        set.flags.push_back({"kind", 's', "kind of base: git (default) or overlay", ""});
        set.flags.push_back(
            {"tar-fd", 'i', "descriptor carrying a tar of the base's directory (up -kind overlay)", "-1"});
        set.flags.push_back(
            {"tar-bytes", 'i', "the tar's byte count, as the client declares it (up -kind overlay)", ""});
        set.flags.push_back(
            {"tar-sha256", 's', "the tar's sha256, as the client declares it (up -kind overlay)", ""});
        set.flags.push_back(
            {"objects-fd", 'i', "descriptor carrying a pack with the first published commit of a new project",
             "-1"});
        set.flags.push_back({"tip", 's', "the first published commit of a new project", ""});
        set.flags.push_back(
            {"modules-fd", 'i', "descriptor carrying a tar of packs of the submodule commits of the published tip",
             "-1"});
        return set;
    }
    if (command == "down") {
        set.flags.push_back({"project", 's', "project name", ""});
        set.flags.push_back(
            {"purge", 'b', "also delete the canonical repository and the stored file (operator only)", ""});
        return set;
    }
    return std::nullopt;
}

// ---- the commands (main.go:449-467) ----------------------------------------

/// spool (modules.go:241-274) as the up command uses it: WHAT's stream is
/// copied under maxSpoolBytes into projects/.incoming, then dropped — this
/// child reads it for its command's one use and nothing keeps the name, as
/// Go's spooled *os.File is closed when up returns. Its three sentences are
/// spool's; more than the bound is a usage error, no byte for IDLE a refusal.
std::optional<std::pair<Kind, std::string>> spool_stream(const EngineConfig &cfg, int fd, std::string_view what,
                                                         std::chrono::milliseconds idle, std::string &bytes) {
    const int64_t limit = 16LL << 30; // maxSpoolBytes (modules.go:235-238)
    const std::string dir = cfg.projects + "/.incoming";
    std::error_code ignored;
    std::filesystem::create_directories(dir, ignored);
    if (!std::filesystem::is_directory(dir)) {
        return std::make_pair(Kind::Other, "receive " + std::string(what) + ": " + dir + ": not a directory");
    }
    const std::string name = dir + "/" + std::string(what) + "-" + std::to_string(sysx::get_pid());
    auto created = ovl::sys::stdfs::open(name, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
    if (!created) {
        return std::make_pair(Kind::Other,
                              "receive " + std::string(what) + ": " + IoError{created.error()}.to_string());
    }
    // Anonymous, as Go unlinks its CreateTemp name before the copy.
    (void)ovl::sys::stdfs::remove_file(name);
    auto copied = spool_bounded(fd, what, idle, limit, bytes);
    created->reset();
    if (!copied) {
        const Kind kind = copied.error().kind == SpoolFailureKind::Usage
                              ? Kind::Usage
                              : copied.error().kind == SpoolFailureKind::Refusal ? Kind::Refusal : Kind::Other;
        return std::make_pair(kind, std::move(copied.error().text));
    }
    return std::nullopt;
}

ProjectConfig project_config_of(const EngineConfig &cfg) {
    ProjectConfig out;
    out.layout.root = cfg.root;
    out.layout.state = cfg.state;
    out.layout.projects = cfg.projects;
    out.layout.control = cfg.control;
    out.project_paths = cfg.project_paths;
    out.view = cfg.view;
    out.socket = cfg.socket;
    out.log_file = cfg.log_file;
    out.config_path = cfg.path;
    out.lock_timeout = std::chrono::seconds{cfg.lock_timeout_seconds};
    return out;
}

OverlayConfig overlay_config_of(const EngineConfig &cfg) {
    OverlayConfig out;
    out.layout = project_config_of(cfg).layout;
    out.project_paths = cfg.project_paths;
    return out;
}

/// git_source.go up through project_up (the git kind) or overlayUp through
/// overlay_up (-kind overlay). The checks are main.go:449-462's order.
std::optional<std::pair<Kind, std::string>> command_up(const FlagSet &set, const EngineConfig &cfg,
                                                       CommandLog &log) {
    const int64_t file_fd = set.integer("file-fd", -1);
    if (file_fd < 0) {
        return std::make_pair(Kind::Usage, std::string("up requires -file-fd (the client sends the project file)"));
    }
    const std::string kind = set.str("kind");
    if (kind == "overlay") {
        const int64_t tar_fd = set.integer("tar-fd", -1);
        if (tar_fd < 0) {
            return std::make_pair(Kind::Usage, std::string("up -kind overlay requires -tar-fd, -tar-bytes and "
                                                           "-tar-sha256 (the client sends its tar)"));
        }
        OverlayConfig overlay = overlay_config_of(cfg);
        overlay.info = [&log](std::string_view msg, std::vector<Attr> attrs) { log.record_for("run", Level::Info, msg, attrs); };
        auto store = SnapshotStore::open_shared(cfg.root);
        if (!store) {
            const int err = store.error().errno_value != 0 ? store.error().errno_value : EIO;
            return std::make_pair(kind_of(IoError{err}), store.error().text);
        }
        const OverlaySeedFn seed = fill_overlay_seed(*store, overlay);
        auto result = overlay_up(overlay, static_cast<int>(file_fd), static_cast<int>(tar_fd),
                                 set.integer("tar-bytes", 0), set.str("tar-sha256"), seed);
        if (!result) {
            return std::make_pair(kind_of(result.error()), result.error().to_string());
        }
        log.stdout_text(result->message + "\n");
        return std::nullopt;
    }
    if (kind != "" && kind != "git") {
        return std::make_pair(Kind::Usage, "up -kind " + kind + ": the kinds are git and overlay");
    }
    const int64_t objects_fd = set.integer("objects-fd", -1);
    const int64_t modules_fd = set.integer("modules-fd", -1);
    // The project file: readClientFile (daemon.go:1656-1675, called on an up
    // that carries descriptors at daemon.go:1231-1234), Go's maxRequest bound
    // and its idle cut, the port of which git_source.go:29-40 repeats inside
    // up. Both sentences are readClientFile's.
    const auto idle = std::chrono::milliseconds(1000 * std::max<int64_t>(cfg.request_timeout_seconds, 1));
    std::string file;
    const ReadIdleResult read = read_idle(static_cast<int>(file_fd), idle, control::kMaxRequest, &file);
    switch (read.kind) {
    case ReadIdle::TooLarge:
        return std::make_pair(Kind::Usage,
                              "up: project file larger than " + std::to_string(control::kMaxRequest) + " bytes");
    case ReadIdle::Idle:
        return std::make_pair(Kind::Refusal, "up: the client sent no project file bytes for " + go_duration(idle) +
                                                 " (request_timeout_seconds); cut off");
    case ReadIdle::Io:
        return std::make_pair(Kind::Other,
                              "up: read the project file: " + IoError{read.errno_value}.to_string());
    case ReadIdle::Ok:
        break;
    }
    // objects and modules: spool (modules.go:241-274), which Go runs only on
    // an up that is not busy (git_source.go:86-104).
    std::optional<std::pair<Kind, std::string>> failure;
    std::string objects;
    if (objects_fd >= 0) {
        failure = spool_stream(cfg, static_cast<int>(objects_fd), "objects", idle, objects);
    }
    std::string modules;
    if (!failure && modules_fd >= 0) {
        failure = spool_stream(cfg, static_cast<int>(modules_fd), "modules", idle, modules);
    }
    if (failure) {
        return failure;
    }
    ProjectConfig project = project_config_of(cfg);
    project.info = [&log](std::string_view msg, std::vector<Attr> attrs) { log.record(Level::Info, msg, attrs); };
    auto result = project_up(project, file, objects, modules_fd >= 0 ? &modules : nullptr, set.str("tip"));
    if (!result) {
        return std::make_pair(kind_of(result.error()), result.error().to_string());
    }
    log.stdout_text(result->line);
    return std::nullopt;
}

/// git_source.go down through project_down.
std::optional<std::pair<Kind, std::string>> command_down(const FlagSet &set, const EngineConfig &cfg,
                                                         CommandLog &log) {
    const std::string name = set.str("project");
    if (name.empty()) {
        return std::make_pair(Kind::Usage, std::string("down requires -project P"));
    }
    ProjectConfig project = project_config_of(cfg);
    project.info = [&log](std::string_view msg, std::vector<Attr> attrs) { log.record(Level::Info, msg, attrs); };
    // The deferred finish_ups and finish_purges of this process roll a
    // project forward with the config it serves (main.go's defer).
    set_project_recovery_config(project);
    auto result = project_down(project, name, set.boolean("purge"));
    if (!result) {
        return std::make_pair(kind_of(result.error()), result.error().to_string());
    }
    log.stdout_text(result->line);
    return std::nullopt;
}

} // namespace

std::expected<void, SpoolFailure> spool_bounded(int fd, std::string_view what, std::chrono::milliseconds idle,
                                                int64_t limit, std::string &bytes) {
    bytes.clear();
    const ReadIdleResult read = read_idle(fd, idle, limit, &bytes);
    switch (read.kind) {
    case ReadIdle::Ok:
        return {};
    case ReadIdle::TooLarge:
        return std::unexpected(SpoolFailure{SpoolFailureKind::Usage,
                                            "receive " + std::string(what) + ": more than " +
                                                std::to_string(limit) + " bytes"});
    case ReadIdle::Idle:
        return std::unexpected(SpoolFailure{SpoolFailureKind::Refusal,
                                            "receive " + std::string(what) + ": the client sent nothing for " +
                                                go_duration(idle) + " (request_timeout_seconds); cut off"});
    case ReadIdle::Io:
        return std::unexpected(SpoolFailure{SpoolFailureKind::Other,
                                            "receive " + std::string(what) + ": " +
                                                IoError{read.errno_value}.to_string()});
    }
    return std::unexpected(SpoolFailure{SpoolFailureKind::Other,
                                        "receive " + std::string(what) + ": unknown error"});
}

UpPrecheck precheck_up(const commands::EngineConfig &cfg, const std::vector<std::string> &argv, std::vector<int> &fds) {
    if (argv.empty() || argv.front() != "up" || fds.size() <= 3) {
        return {};
    }
    const auto idle = std::chrono::milliseconds(1000 * std::max<int64_t>(cfg.request_timeout_seconds, 1));
    std::string file;
    const ReadIdleResult read = read_idle(fds[3], idle, control::kMaxRequest, &file);
    if (read.kind == ReadIdle::TooLarge) {
        return {kExitUsage, "up: project file larger than " + std::to_string(control::kMaxRequest) + " bytes", {}};
    }
    if (read.kind == ReadIdle::Idle) {
        return {kExitTempfail, "up: the client sent no project file bytes for " + go_duration(idle) +
                                  " (request_timeout_seconds); cut off", {}};
    }
    if (read.kind == ReadIdle::Io) {
        return {kExitFailure, "up: read the project file: " + IoError{read.errno_value}.to_string(), {}};
    }
    const int copied = static_cast<int>(::syscall(SYS_memfd_create, "project-file", MFD_CLOEXEC));
    if (copied < 0) {
        return {kExitFailure, "up: read the project file: " + IoError{errno}.to_string(), {}};
    }
    const ssize_t written = ::write(copied, file.data(), file.size());
    if (written != static_cast<ssize_t>(file.size()) || ::lseek(copied, 0, SEEK_SET) < 0) {
        const int err = errno;
        ::close(copied);
        return {kExitFailure, "up: read the project file: " + IoError{err}.to_string(), {}};
    }
    ::close(fds[3]);
    fds[3] = copied;
    // daemon.go strictMountOwners parses only to return the project name for
    // restore takeover. Its parse failure is deliberately not a daemon refusal:
    // fd 3 is already the identical memory file and the request child reports
    // the project-file error in its normal command path.
    auto parsed = parse_project_file(project_config_of(cfg), file);
    if (!parsed) {
        return {};
    }
    return {0, {}, parsed->project};
}

bool handles(std::string_view command) { return command == "up" || command == "down"; }

int run_updown(const std::vector<std::string> &argv, const EngineConfig &cfg, int line_max_bytes) {
    const std::string command = argv.empty() ? std::string() : argv[0];
    std::optional<FlagSet> maybe_set = flag_set_of(command);
    if (!maybe_set) {
        return kExitFailure;
    }
    FlagSet &set = *maybe_set;
    CommandLog log(command, sysx::get_env(kRequestEnv), line_max_bytes);
    // flag.Parse: the flags set up so far are printed before a refusal,
    // and after one or before it -h/-help ends with 0 and no record.
    const std::vector<std::string> args(argv.begin() + 1, argv.end());
    std::string value;
    for (std::size_t i = 0; i < args.size(); ++i) {
        FlagSet::Refusal refusal;
        if (set.parse_one(i, args, refusal, value)) {
            continue;
        }
        if (refusal.help) {
            write_fd(STDERR_FILENO, set.usage_text());
            log.flush();
            return 0;
        }
        if (!refusal.message.empty()) {
            write_fd(STDERR_FILENO, set.usage_text());
            log.record(Level::Error, refusal.message, {Attr::integer("exit", kExitUsage)});
            log.flush();
            return kExitUsage;
        }
        break;
    }
    // main.go:421-424, then the command.
    std::optional<std::pair<Kind, std::string>> failure;
    if (!set.positional.empty()) {
        failure = std::make_pair(Kind::Usage, command + " takes no positional arguments");
    } else if (command == "up") {
        failure = command_up(set, cfg, log);
    } else {
        failure = command_down(set, cfg, log);
    }
    // main.go:129-135: the final error, the client's output, then the exit.
    if (!failure) {
        log.flush();
        return 0;
    }
    const int code = exit_code_of(failure->first);
    log.record(Level::Error, failure->second, {Attr::integer("exit", code)});
    log.flush();
    return code;
}

} // namespace ws::request

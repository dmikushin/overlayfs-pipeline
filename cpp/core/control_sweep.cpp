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

#include "core/go_tables.inc"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <iterator>
#include <cstdint>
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
#include "core/identity.hpp"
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

// exitCode (main.go:185-200): usageError 2, refusal 75, else 1. Help is
// flag.ErrHelp, which dispatch turns into success (main.go:350-353).
enum class ErrorKind { Usage, Refusal, Failure, Help };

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
    case ErrorKind::Help: // flag.ErrHelp: dispatch returns nil
        return 0;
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

// flag's PrintDefaults for `sweep`'s three flags (main.go:294-337, sorted by
// name): "  -NAME" and its type word, then a tab and the usage line. Written
// byte for byte from the toolchain's own output (probe, flag package in Go
// 1.27.1): the tab is one byte, and -config's usage names the variable in
// full.
std::string flag_defaults() {
    return "  -apply\n"
           "    \tperform removals; without it only the plan is printed\n"
           "  -config string\n"
      "    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
           "  -everything\n"
           "    \tallow a sweep with no roots at all\n";
}

// The defaultUsage text (flag.go) that flag.FlagSet.Parse writes before the
// error it returns: "Usage of sweep:" and the flag block, for every refusal
// the sweep's flags can produce. Go never prints the program's command usage
// from here; this port used to, and does not.
std::string flag_usage() { return "Usage of sweep:\n" + flag_defaults(); }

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

// The logger this process builds BEFORE setupLogging runs (setupLogging,
// ops.go:82-148, is called at main.go:386, after the flags at :350 and the
// config at :368): the package-logger default of ops.go:63-67 newLogger, a
// text handler carrying component= only. Its records have no op, no request,
// no invocation and no pid, because those are added by setupLogging's
// logger = ... .With(...) (ops.go:95, 140). Measured: the w8a5 Go probe's
// flag and config refusals print "component=workspaced exit=N" and no more.
std::string slog_line_early(std::string_view level, const std::string &message,
                            const std::vector<std::pair<std::string, std::string>> &attrs) {
    std::string out = "time=" + slog_time() + " level=" + std::string(level) + " msg=" + slog_value(message);
    out += " component=" + slog_value(kProgram);
    for (const auto &[key, value] : attrs) {
        out += " " + key + "=" + slog_value(value);
    }
    out += "\n";
    return out;
}

// One slog text record as this command writes it after setupLogging (ops.go:
// 95 and 140's .With chain): time, level, msg, the logger's component/op/
// request, then invocation and pid, then the record's own attributes. The
// request attribute is ops.go:88-98: $BUILD_SNAPSHOTTER_REQUEST, or this
// invocation when no request named the process.
std::string slog_line(std::string_view level, const std::string &message, const std::string &request,
                      const std::string &invocation,
                      const std::vector<std::pair<std::string, std::string>> &attrs) {
    std::string out = "time=" + slog_time() + " level=" + std::string(level) + " msg=" + slog_value(message);
    out += " component=" + slog_value(kProgram);
    out += " op=" + slog_value("sweep");
    out += " request=" + slog_value(request.empty() ? invocation : request);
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
        // flag.parseOne: an empty name, or one that starts with '-' or '=',
        // is "bad flag syntax".
        if (name.empty() || name[0] == '-' || name[0] == '=') {
            flag_stderr = "bad flag syntax: " + arg + "\n";
            return std::unexpected(Fault{ErrorKind::Usage, "bad flag syntax: " + arg});
        }
        std::string value;
        bool has_value = false;
        // An '=' in the first position cannot split: the loop starts at 1.
        if (const auto eq = name.find('=', 1); eq != std::string::npos) {
            value = name.substr(eq + 1);
            name = name.substr(0, eq);
            has_value = true;
        }
        if (name == "apply" || name == "everything") {
            if (has_value) {
                // flag.Value.Set's bool error is strconv.ParseBool's
                // ErrSyntax, whose text is "parse error".
                flag_stderr = "invalid boolean value " + control::go_quote(value) + " for -" + name + ": parse error\n";
                return std::unexpected(Fault{ErrorKind::Usage, "invalid boolean value " + control::go_quote(value) +
                                                                   " for -" + name + ": parse error"});
            }
            (name == "apply" ? out.apply : out.everything) = true;
            continue;
        }
        if (name == "config") {
            if (!has_value) {
                if (i + 1 >= args.size()) {
                    flag_stderr = "flag needs an argument: -config\n";
                    return std::unexpected(Fault{ErrorKind::Usage, "flag needs an argument: -config"});
                }
                value = args[++i];
            }
            out.config = value;
            continue;
        }
        if (name == "help" || name == "h") {
            // flag.ErrHelp: flag.Parse writes the usage and returns ErrHelp,
            // and dispatch returns nil on it (main.go:350-353), so the
            // command succeeds. Parse printed the usage; the command does
            // not print it again.
            flag_stderr = flag_usage();
            return std::unexpected(Fault{ErrorKind::Help, ""});
        }
        flag_stderr = "flag provided but not defined: -" + name + "\n";
        return std::unexpected(Fault{ErrorKind::Usage, "flag provided but not defined: -" + name});
    }
    return out;
}

// strings.TrimSpace: the leading and trailing run of code points
// unicode.IsSpace. The set is the Go toolchain's (1.27.1) unicode version:
// the ASCII six, U+0085, U+00A0 and the White_Space ranges. Measured with
// probe S6.
std::size_t utf8_len(unsigned char lead) {
    if (lead < 0x80) {
        return 1;
    }
    if ((lead & 0xe0) == 0xc0) {
        return 2;
    }
    if ((lead & 0xf0) == 0xe0) {
        return 3;
    }
    if ((lead & 0xf8) == 0xf0) {
        return 4;
    }
    return 1; // a byte that starts no code point: RuneError, one byte wide
}

// The code point at AT and its width; a malformed sequence is U+FFFD, one
// byte wide (utf8.DecodeRuneInString).
std::pair<char32_t, std::size_t> decode_rune(std::string_view text, std::size_t at) {
    const auto lead = static_cast<unsigned char>(text[at]);
    const std::size_t width = utf8_len(lead);
    if (width == 1) {
        return {lead < 0x80 ? static_cast<char32_t>(lead) : 0xfffd, 1};
    }
    if (at + width > text.size()) {
        return {0xfffd, 1};
    }
    char32_t rune = lead & (width == 2 ? 0x1f : (width == 3 ? 0x0f : 0x07));
    for (std::size_t k = 1; k < width; ++k) {
        const auto cont = static_cast<unsigned char>(text[at + k]);
        if ((cont & 0xc0) != 0x80) {
            return {0xfffd, 1};
        }
        rune = (rune << 6) | (cont & 0x3f);
    }
    return {rune, width};
}

bool is_go_space(char32_t rune) {
    switch (rune) {
    case 0x09: case 0x0a: case 0x0b: case 0x0c: case 0x0d: case 0x20: // '\t' '\n' '\v' '\f' '\r' ' '
    case 0x85:  // U+0085 NEXT LINE
    case 0xa0:  // U+00A0 NO-BREAK SPACE
        return true;
    default:
        break;
    }
    return (rune >= 0x1680 && rune <= 0x1680) || (rune >= 0x2000 && rune <= 0x200a) || rune == 0x2028 ||
           rune == 0x2029 || rune == 0x202f || rune == 0x205f || rune == 0x3000;
}

std::string trim_space(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size()) {
        const auto [rune, width] = decode_rune(text, begin);
        if (!is_go_space(rune)) {
            break;
        }
        begin += width;
    }
    std::size_t end = text.size();
    while (end > begin) {
        // The rune that ends at END: walk back to its lead byte.
        std::size_t start = end - 1;
        std::size_t back = 0;
        while (start > begin && back < 3 && (static_cast<unsigned char>(text[start]) & 0xc0) == 0x80) {
            --start;
            ++back;
        }
        const auto [rune, width] = decode_rune(text, start);
        if (start + width != end || !is_go_space(rune)) {
            break;
        }
        end = start;
    }
    return std::string(text.substr(begin, end - begin));
}

// strconv.Atoi: optional sign, then digits only, and int64's range (the port
// is 64-bit like Go on this host). True only then; OUT is the value. Public
// wrapper below (control_sweep.hpp).
bool atoi_go_impl(std::string_view text, int64_t &out) {
    if (text.empty()) {
        return false;
    }
    bool negative = false;
    std::size_t at = 0;
    if (text[0] == '+' || text[0] == '-') {
        negative = text[0] == '-';
        at = 1;
    }
    if (at == text.size()) {
        return false;
    }
    int64_t value = 0;
    for (; at < text.size(); ++at) {
        if (text[at] < '0' || text[at] > '9') {
            return false;
        }
        const int digit = text[at] - '0';
        if (value > (INT64_MAX - digit) / 10) {
            return false; // strconv: ErrRange, which readStateFormat refuses too
        }
        value = value * 10 + digit;
    }
    out = negative ? -value : value;
    return true;
}

// Whether RUNE is printable as the Go toolchain's strconv.IsPrint says: below
// U+10000 the code must sit in a printable run of isPrint16 and outside every
// run of isNotPrint16; from U+10000 it must sit in a run of isPrint32 and
// outside isNotPrint32, all searched with a binary search as quote.go does.
// The tables are the toolchain's (go_tables.inc).
bool strconv_printable(char32_t rune) {
    auto found = [](const auto &table, char32_t v) {
        std::size_t i = 0;
        std::size_t j = std::size(table);
        while (i < j) {
            const std::size_t h = i + (j - i) / 2;
            if (table[h] < v) {
                i = h + 1;
            } else {
                j = h;
            }
        }
        return i < j && table[i] == v;
    };
    if (rune < 0x10000) {
        const std::size_t i = static_cast<std::size_t>(
            std::partition_point(std::begin(kGoPrint16), std::end(kGoPrint16),
                                 [rune](char32_t v) { return v < rune; }) -
            std::begin(kGoPrint16));
        if (i >= std::size(kGoPrint16) || rune < kGoPrint16[i & ~std::size_t{1}] || kGoPrint16[i | 1] < rune) {
            return false;
        }
        return !found(kGoNotPrint16, rune);
    }
    const std::size_t i = static_cast<std::size_t>(
        std::partition_point(std::begin(kGoPrint32), std::end(kGoPrint32),
                             [rune](char32_t v) { return v < rune; }) -
        std::begin(kGoPrint32));
    if (i >= std::size(kGoPrint32) || rune < kGoPrint32[i & ~std::size_t{1}] || kGoPrint32[i | 1] < rune) {
        return false;
    }
    if (rune >= 0x20000) {
        return true;
    }
    return !found(kGoNotPrint32, static_cast<char32_t>(rune - 0x10000));
}

// strconv.Quote of the trimmed text, which identity.go's unsupportedFormat
// takes as its %s: a code point strconv.IsPrint does not print is written
// as \x, \u or \U, and \a \b \f \n \r \t \v have their short forms
// (quote.go appendEscapedRune, measured with probe S7). Public: the commands
// of commands_ops.cpp quote their %q with it (control_sweep.hpp).
std::string go_rune_quote_impl(std::string_view text) {
    std::string out = "\"";
    for (std::size_t at = 0; at < text.size();) {
        const auto lead = static_cast<unsigned char>(text[at]);
        auto escape = [&](const char *form, unsigned value) {
            char buf[16];
            std::snprintf(buf, sizeof buf, form, value);
            out += buf;
        };
        if (lead < 0x80) {
            if (lead == '"' || lead == '\\') {
                out.push_back('\\');
                out.push_back(static_cast<char>(lead));
            } else if (lead == '\a') {
                out += "\\a";
            } else if (lead == '\b') {
                out += "\\b";
            } else if (lead == '\f') {
                out += "\\f";
            } else if (lead == '\n') {
                out += "\\n";
            } else if (lead == '\r') {
                out += "\\r";
            } else if (lead == '\t') {
                out += "\\t";
            } else if (lead == '\v') {
                out += "\\v";
            } else if (lead >= 0x20 && strconv_printable(lead)) {
                out.push_back(static_cast<char>(lead));
            } else {
                escape("\\x%02x", lead);
            }
            ++at;
            continue;
        }
        // An invalid UTF-8 sequence is strconv.Quote's width == 1 case
        // (quote.go: `\x%02x` per byte: Go's own audit record for a
        // format_version of "\xff2" reads \"\\xff2\", w8ar probe
        // s10/ff-2/requests/0123456789ab.log), not the replacement
        // character: only DecodeRune's callers, which replace, see U+FFFD.
        const auto [rune, width] = decode_rune(text, at);
        if (width == 1 && rune == 0xfffd) {
            escape("\\x%02x", static_cast<unsigned char>(text[at]));
            at += 1;
            continue;
        }
        if (strconv_printable(rune)) {
            out.append(text.substr(at, width));
        } else if (rune < 0x10000) {
            escape("\\u%04x", static_cast<unsigned>(rune));
        } else {
            escape("\\U%08x", static_cast<unsigned>(rune));
        }
        at += width;
    }
    out.push_back('"');
    return out;
}

// checkStateFormat (identity.go:83-113): <state>/format_version, a missing
// file being format 1 (no record, identity.go:84-87), a record that is not a
// positive number or a format this release does not read an unsupported
// format, which is a REFUSAL (exit 75, identity.go:74-78):
//   "state format %s is not supported by this release (%s reads format %d and
//    migrates older ones at the daemon's start): activate a release that
//    supports format %s"
// %s is the trimmed record quoted (strconv.Quote) when it is not a number,
// and the number itself when it is. The release is this build's.
std::expected<void, Fault> check_state_format(const ControlConfig &cfg) {
    const std::string path = join_path(cfg.state, "format_version");
    // Go's os.ReadFile: the bytes, readStateFormat's strings.TrimSpace and
    // strconv.Atoi taking any of them (a record that is not UTF-8 is a
    // format to report, not a read to fail: probe S7's "\xff" case).
    auto read = ovl::sys::stdfs::read(path);
    if (!read) {
        if (read.error() == ENOENT) {
            return {};
        }
        return std::unexpected(Fault{ErrorKind::Failure,
                                     "state format: read " + path + ": " + ovl::sys::stdfs::io_error_text(read.error())});
    }
    const std::string text =
        trim_space(std::string_view(reinterpret_cast<const char *>(read->data()), read->size()));
    int64_t found = 0;
    const bool numeric = atoi_go_impl(text, found);
    auto unsupported = [&](const std::string &shown) {
        const std::string release = release_id(WS_RELEASE_COMMIT);
        return Fault{ErrorKind::Refusal,
                     "state format " + shown + " is not supported by this release (" + release + " reads format " +
                         std::to_string(kStateFormatVersion) +
                         " and migrates older ones at the daemon's start): activate a release that supports format " +
                         shown};
    };
    if (!numeric || found < 1) {
        return std::unexpected(unsupported(go_rune_quote(text)));
    }
    // identity.go:105-113: a format this release reads (1) migrates the
    // older ones; the port reads 1, so only the record is not kept, as is.
    if (found > kStateFormatVersion) {
        return std::unexpected(unsupported(std::to_string(found)));
    }
    return {};
}

} // namespace

// The two helpers commands_ops.cpp shares (control_sweep.hpp): at namespace ws,
// outside the anonymous namespace above, because the ported commands call them.
std::string go_rune_quote(std::string_view text) { return ::ws::go_rune_quote_impl(text); }

bool atoi_go(std::string_view text, int64_t &out) { return ::ws::atoi_go_impl(text, out); }

ControlSweepRun control_sweep_run(const std::vector<std::string> &argv, long peer_uid) {
    ControlSweepRun run;
    (void)peer_uid; // check_request's allow-list is the uid check (daemon.go:133-139)
    std::vector<std::string> args(argv.size() > 1 ? std::vector<std::string>(argv.begin() + 1, argv.end())
                                                  : std::vector<std::string>());
    // The id line on stderr, unless the request is quiet (ops.go:99-107).
    const std::string request = sysx::get_env(control::kRequestEnv);
    // The id line is setupLogging's (ops.go:99-107), written once the logger
    // exists: a flag (main.go:350) or config (main.go:368) refusal is
    // returned before that call (main.go:386), so the client is told no
    // request id there and the error record carries no op, request,
    // invocation or pid. Measured: the w8a5 Go probe f3_order.sh, the
    // operator's form and the top of a daemon request alike.
    const std::string invocation = new_invocation_id();
    auto fail_early = [&](const Fault &fault) {
        const int code = exit_code_of(fault);
        run.stderr_text += slog_line_early("ERROR", fault.text, {{"exit", std::to_string(code)}});
        run.code = code;
        return run;
    };

    std::string flag_stderr;
    auto flags = parse_sweep_flags(args, flag_stderr);
    if (!flags) {
        // What Parse wrote: the flag's message, or for -h/-help the usage
        // alone (failf, flag.go). The error it returns is logged as it is
        // (main.go:350-354, 415).
        run.stderr_text += flag_stderr;
        if (flags.error().kind == ErrorKind::Help) {
            run.code = 0; // flag.ErrHelp: dispatch returns nil (main.go:350-353)
            return run;
        }
        // failf writes the usage after the message (flag.go, a ErrHelp does
        // not reach it).
        run.stderr_text += flag_usage();
        return fail_early(flags.error());
    }
    // The config (main.go:364-372): a load failure is a usage error (Go's
    // loadConfig answers usageError).
    // config.go:262-274: parseConfig's errors carry no usageError, so a
    // refused config is exit 1 (exitCode's default), not 2. Measured with the
    // w8a Go probe: an unknown key, a malformed value and a broken rule all
    // exit 1. Only a missing config (loadConfig's own usageError, config.go:243)
    // is exit 2.
    auto cfg = load_control_config(flags->config);
    if (!cfg) {
        const ErrorKind kind =
            cfg.error().starts_with("no config: pass -config") ? ErrorKind::Usage : ErrorKind::Failure;
        return fail_early(Fault{kind, cfg.error()});
    }
    // setupLogging (main.go:386): from here the logger carries op=sweep and
    // request= (the request's id, or this invocation when none named the
    // process: ops.go:88-98), invocation and pid, and the client hears its
    // request id unless the request is quiet (ops.go:105).
    if (!request.empty() && sysx::get_env(control::kRequestQuietEnv) != "1") {
        run.stderr_text += std::string(kProgram) + ": request " + request + " (explain: " + std::string(kProgram) +
                            " explain " + request + ")\n";
    }
    auto fail = [&](const Fault &fault) {
        const int code = exit_code_of(fault);
        run.stderr_text += slog_line("ERROR", fault.text, request, invocation,
                                     {{"exit", std::to_string(code)}});
        run.code = code;
        return run;
    };
    if (auto format = check_state_format(*cfg); !format) {
        return fail(format.error());
    }
    // The store (main.go:612-616): a store that does not open is a failure
    // before the sweep runs, and there is no result line.
    if (auto store = SnapshotStore::open_shared(cfg->root); !store) {
        return fail(Fault{ErrorKind::Failure,
                          "open snapshot store " + cfg->root + ": " + (store.error().text.empty() ? IoError{store.error().errno_value}.to_string() : store.error().text)});
    }
    // The sweep and the result line (main.go:537-546). A caller that does not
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
    GcSweepResult result;
    if (swept) {
        result = *swept;
    } else {
        // A sweep that failed still logged everything up to its error (Go
        // logs from inside the sweep, and errors.Join is returned after the
        // last record), so the records it did make are written before the
        // error record below.
        result.logs = swept.error().logs;
    }
    // The sweep's own records on stderr, in the order the sweep made them
    // (gc.go:266, 300, 308, 313, 323, 333, 347), each a full slog line.
    for (const GcSweepLog &record : result.logs) {
        run.stderr_text += slog_line(record.level, record.msg, request, invocation, record.attrs);
    }
    // main.go:540-544: the first batch's plan names go out first, one per
    // line, whatever the outcome (a refusal that stopped the sweep still
    // shows what it had planned: a sweep that loses its store has no names).
    // Go's Fprintln per name: each on its own line.
    for (const std::string &name : result.first_order) {
        run.stdout_text += name + "\n";
    }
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

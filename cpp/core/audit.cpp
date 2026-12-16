// SPDX-License-Identifier: GPL-2.0-or-later
//
// See audit.hpp. The byte shapes this file is responsible for are the ones
// tests/formats/{audit-log,argv-log,audit-dropped}.golden record.

#include "core/audit.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <sys/prctl.h>
#include <sys/wait.h>
#include <poll.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "core/json_go.hpp"
#include "core/killpoint.hpp"
#include "core/lock.hpp"
#include "core/sysx.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/stdfs.hpp"

namespace ws {

namespace {

// Converts to whichever std::expected<T, IoError> the return (or assignment)
// needs, so a syscall failure is one expression in every function here.
struct Fail {
    int errno_value;
    template <class T>
    operator std::expected<T, IoError>() const {
        return std::unexpected(IoError{errno_value});
    }
};
Fail fail(int errno_value) { return Fail{errno_value}; }

std::string directory_of(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    if (slash == std::string_view::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return std::string(path.substr(0, slash));
}

// MkdirAll at MODE, not create_dir_all's 0777: openRotatingPath uses 0750 and
// fillReserve uses 0700, and a later chmod is not what Go does for the directory.
std::expected<void, IoError> mkdir_all(std::string_view path, uint32_t mode) {
    if (path.empty() || path == "." || path == "/") {
        return {};
    }
    std::string cur;
    if (path.front() == '/') {
        cur = "/";
    }
    std::size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') {
            ++i;
        }
        if (i >= path.size()) {
            break;
        }
        const std::size_t j = path.find('/', i);
        const std::size_t end = j == std::string_view::npos ? path.size() : j;
        if (!cur.empty() && cur.back() != '/') {
            cur.push_back('/');
        }
        cur.append(path.substr(i, end - i));
        i = end;
        if (cur == "/") {
            continue;
        }
        auto made = ovl::sys::mkdirat(AT_FDCWD, cur, mode);
        if (!made && made.error().err != EEXIST) {
            return fail(made.error().err);
        }
    }
    return {};
}

std::expected<void, IoError> pwrite_all(int fd, std::string_view bytes, int64_t offset) {
    while (!bytes.empty()) {
        auto n = ovl::sys::pwrite(fd, bytes, offset);
        if (!n) {
            return fail(n.error().err);
        }
        if (*n == 0) {
            return fail(EIO);
        }
        bytes.remove_prefix(*n);
        offset += static_cast<int64_t>(*n);
    }
    return {};
}

std::string pread_some(int fd, std::size_t n, int64_t offset) {
    std::string buf(n, '\0');
    std::size_t got = 0;
    while (got < n) {
        auto r = ovl::sys::pread(fd, reinterpret_cast<uint8_t *>(buf.data() + got), n - got,
                                 offset + static_cast<int64_t>(got));
        if (!r || *r == 0) {
            break;
        }
        got += *r;
    }
    buf.resize(got);
    return buf;
}

bool is_ascii_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

// The counter field: NUL-trimmed, space-trimmed, cut at the first newline, then
// Atoi. A missing or non-numeric field is 0 (reserve.go update/count).
int parse_counter(std::string_view raw) {
    while (!raw.empty() && raw.front() == '\0') {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && raw.back() == '\0') {
        raw.remove_suffix(1);
    }
    while (!raw.empty() && is_ascii_space(raw.front())) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && is_ascii_space(raw.back())) {
        raw.remove_suffix(1);
    }
    const std::size_t nl = raw.find('\n');
    if (nl != std::string_view::npos) {
        raw = raw.substr(0, nl);
    }
    while (!raw.empty() && is_ascii_space(raw.front())) {
        raw.remove_prefix(1);
    }
    while (!raw.empty() && is_ascii_space(raw.back())) {
        raw.remove_suffix(1);
    }
    if (raw.empty()) {
        return 0;
    }
    int value = 0;
    const auto *begin = raw.data();
    const auto *end = raw.data() + raw.size();
    const auto parsed = std::from_chars(begin, end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end) {
        return 0;
    }
    return value;
}

// unicode/utf8.DecodeRuneInString, reduced to the first-byte classes in
// utf8.go. A surrogate (ED A0 80) fails the second-byte accept range of 0xED
// and comes back as RuneError of size 1, so each of its three bytes is replaced.
uint8_t utf8_first(unsigned char b) {
    if (b < 0x80) {
        return 0xF0; // ASCII
    }
    if (b < 0xC2 || b >= 0xF5) {
        return 0xF1; // invalid, including C0/C1 and F5-FF
    }
    if (b < 0xE0) {
        return 0x02; // 2-byte, accept 0
    }
    if (b == 0xE0) {
        return 0x13; // 3-byte, accept 1 (no overlong)
    }
    if (b == 0xED) {
        return 0x23; // 3-byte, accept 2 (no surrogate)
    }
    if (b < 0xF0) {
        return 0x03; // 3-byte, accept 0
    }
    if (b == 0xF0) {
        return 0x34; // 4-byte, accept 3
    }
    if (b < 0xF4) {
        return 0x04; // 4-byte, accept 0
    }
    return 0x44; // F4, accept 4
}

struct Rune {
    uint32_t cp = 0xFFFD;
    int size = 1;
};

Rune decode_rune(std::string_view s) {
    if (s.empty()) {
        return {0xFFFD, 0};
    }
    const auto b0 = static_cast<unsigned char>(s[0]);
    const uint8_t x = utf8_first(b0);
    if (x >= 0xF0) {
        return x == 0xF1 ? Rune{0xFFFD, 1} : Rune{b0, 1};
    }
    const int sz = x & 7;
    const int accept = x >> 4;
    if (static_cast<int>(s.size()) < sz) {
        return {0xFFFD, 1};
    }
    static constexpr uint8_t kLo[] = {0x80, 0xA0, 0x80, 0x90, 0x80};
    static constexpr uint8_t kHi[] = {0xBF, 0xBF, 0x9F, 0xBF, 0x8F};
    const auto b1 = static_cast<unsigned char>(s[1]);
    if (b1 < kLo[accept] || b1 > kHi[accept]) {
        return {0xFFFD, 1};
    }
    if (sz <= 2) {
        return {static_cast<uint32_t>((b0 & 0x1f) << 6 | (b1 & 0x3f)), 2};
    }
    const auto b2 = static_cast<unsigned char>(s[2]);
    if (b2 < 0x80 || b2 > 0xBF) {
        return {0xFFFD, 1};
    }
    if (sz <= 3) {
        return {static_cast<uint32_t>((b0 & 0x0f) << 12 | (b1 & 0x3f) << 6 | (b2 & 0x3f)), 3};
    }
    const auto b3 = static_cast<unsigned char>(s[3]);
    if (b3 < 0x80 || b3 > 0xBF) {
        return {0xFFFD, 1};
    }
    return {static_cast<uint32_t>((b0 & 0x07) << 18 | (b1 & 0x3f) << 12 | (b2 & 0x3f) << 6 | (b3 & 0x3f)), 4};
}

// slog appendEscapedJSONString, and encoding/json's string encoder when html
// is set. go1.27.1 builds slog and encoding/json with jsonv2 on by default
// (GOEXPERIMENT prints only nodwarf5, a deviation; the version string lists
// deviations). Both then write an invalid byte as the raw UTF-8 of U+FFFD
// (EF BF BD), not the \ufffd escape the pre-jsonv2 slog handler wrote.
void append_escaped(std::string &out, std::string_view s, bool html) {
    auto hex = [](unsigned v) { return "0123456789abcdef"[v & 0xf]; };
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char b = static_cast<unsigned char>(s[i]);
        if (b < 0x80) {
            if (b >= 0x20 && b != '"' && b != '\\' && !(html && (b == '&' || b == '<' || b == '>'))) {
                out.push_back(static_cast<char>(b));
                ++i;
                continue;
            }
            out.push_back('\\');
            switch (b) {
            case '\\':
            case '"':
                out.push_back(static_cast<char>(b));
                break;
            case '\n':
                out.push_back('n');
                break;
            case '\r':
                out.push_back('r');
                break;
            case '\t':
                out.push_back('t');
                break;
            default:
                out += "u00";
                out.push_back(hex(b >> 4));
                out.push_back(hex(b));
                break;
            }
            ++i;
            continue;
        }
        const Rune rune = decode_rune(s.substr(i));
        if (rune.cp == 0xFFFD && rune.size == 1) {
            out += "\xEF\xBF\xBD";
            ++i;
            continue;
        }
        // U+2028 and U+2029 are escaped even though they are valid JSON.
        if (rune.cp == 0x2028 || rune.cp == 0x2029) {
            out += "\\u202";
            out.push_back(hex(rune.cp));
            i += static_cast<std::size_t>(rune.size);
            continue;
        }
        out.append(s.substr(i, static_cast<std::size_t>(rune.size)));
        i += static_cast<std::size_t>(rune.size);
    }
}

std::string json_string(std::string_view s, bool html) {
    std::string out;
    out.push_back('"');
    append_escaped(out, s, html);
    out.push_back('"');
    return out;
}

std::string json_array(const std::vector<std::string> &values, bool html) {
    std::string out = "[";
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) {
            out.push_back(',');
        }
        out += json_string(values[i], html);
    }
    out.push_back(']');
    return out;
}

// jsonwire.AppendFloat. std::to_chars(fixed) is not that algorithm: for a value
// above 2^53 it emits the exact integer, and Go emits the shorter decimal that
// still round-trips (measured, 27 of 4017 random bit patterns). to_chars(general)
// is the shortest round-trip; the format switch below is Go's, applied to those
// digits. Compared against json.Marshal on go1.27.1, 4017 values, 0 mismatches.
std::string json_float(double value) {
    if (!std::isfinite(value)) {
        return "\"!ERROR:json: unsupported value\"";
    }
    if (value == 0) {
        return std::signbit(value) ? "-0" : "0";
    }
    char buf[128];
    const auto converted = std::to_chars(buf, buf + sizeof buf, value, std::chars_format::general);
    if (converted.ec != std::errc{}) {
        return "\"!ERROR:json: unsupported value\"";
    }
    std::string gen(buf, converted.ptr);
    const double abs = std::fabs(value);
    const bool scientific = abs < 1e-6 || abs >= 1e21;
    if (scientific) {
        const auto e = gen.find('e');
        if (e == std::string::npos) {
            return gen;
        }
        std::string exp = gen.substr(e + 1);
        if (!exp.empty() && exp[0] != '+' && exp[0] != '-') {
            exp.insert(exp.begin(), '+');
        }
        // jsonwire strips one leading zero, and only from a negative exponent.
        if (exp.size() >= 2 && exp[0] == '-' && exp[1] == '0') {
            exp.erase(1, 1);
        }
        return gen.substr(0, e) + "e" + exp;
    }
    std::string digits = gen;
    int exp = 0;
    const auto epos = digits.find('e');
    if (epos != std::string::npos) {
        exp = std::stoi(digits.substr(epos + 1));
        digits.resize(epos);
    }
    std::string sign;
    if (!digits.empty() && digits[0] == '-') {
        sign = "-";
        digits.erase(digits.begin());
    }
    const auto dot = digits.find('.');
    std::string whole = dot == std::string::npos ? digits : digits.substr(0, dot);
    std::string frac = dot == std::string::npos ? std::string() : digits.substr(dot + 1);
    const std::string all = whole + frac;
    const int point = static_cast<int>(whole.size()) + exp;
    if (point <= 0) {
        return sign + "0." + std::string(static_cast<std::size_t>(-point), '0') + all;
    }
    if (point >= static_cast<int>(all.size())) {
        return sign + all + std::string(static_cast<std::size_t>(point - static_cast<int>(all.size())), '0');
    }
    return sign + all.substr(0, static_cast<std::size_t>(point)) + "." +
           all.substr(static_cast<std::size_t>(point));
}

std::string local_audit_rfc3339_now() {
    const sysx::Realtime ts = sysx::realtime_clock();
    const sysx::LocalTime local = sysx::local_time(ts.sec);
    if (!local.ok) {
        return format_rfc3339_nano(1970, 1, 1, 0, 0, 0, 0, 0);
    }
    return format_rfc3339_nano(local.year, local.month, local.day, local.hour, local.minute, local.second,
                               ts.nsec, local.offset_seconds);
}

std::string level_string(Level level) {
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

std::string new_id12() {
    unsigned char bytes[6] = {};
    auto fd = ovl::sys::stdfs::open("/dev/urandom", O_RDONLY, 0);
    if (fd) {
        auto n = ovl::sys::pread(fd->as_raw_fd(), bytes, sizeof bytes, 0);
        if (!n || *n != sizeof bytes) {
            std::memset(bytes, 0, sizeof bytes);
        }
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(12, '0');
    for (int i = 0; i < 6; ++i) {
        out[static_cast<std::size_t>(i * 2)] = kHex[bytes[i] >> 4];
        out[static_cast<std::size_t>(i * 2 + 1)] = kHex[bytes[i] & 0xf];
    }
    return out;
}

bool is_oid(std::string_view s) {
    if (s.size() != 40 && s.size() != 64) {
        return false;
    }
    return std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

// flagValue(args, "project"): -project VALUE, --project VALUE, --project=VALUE.
// The scan stops at "--" or the first non-flag, and a flag's value is not
// itself read as a flag name (argv.go parseFlags, project being a value flag).
std::string project_flag(const std::vector<std::string> &args) {
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "--" || arg == "-" || arg.empty() || arg[0] != '-') {
            break;
        }
        std::string name = arg;
        while (!name.empty() && name[0] == '-') {
            name.erase(name.begin());
        }
        const std::size_t eq = name.find('=');
        if (eq != std::string::npos) {
            if (name.substr(0, eq) == "project") {
                return name.substr(eq + 1);
            }
            continue;
        }
        const bool takes_value =
            i + 1 < args.size() && (name == "project" || args[i + 1].empty() || args[i + 1][0] != '-');
        if (name == "project" && takes_value) {
            return args[i + 1];
        }
        if (takes_value) {
            ++i;
        }
    }
    return {};
}

// redactedArgv: the group the audit log holds. with_command is true for argv,
// peer_cmdline and caller_cmdline, false for args.
std::string redacted_group(const std::vector<std::string> &argv, std::string_view ref, bool with_command) {
    std::string out = "{";
    bool first = true;
    auto field = [&](std::string_view key, std::string_view encoded) {
        if (!first) {
            out.push_back(',');
        }
        first = false;
        out.push_back('"');
        out.append(key);
        out += "\":";
        out.append(encoded);
    };
    std::vector<std::string> rest = argv;
    if (with_command && !argv.empty()) {
        field("command", json_string(argv[0], false));
        rest.assign(argv.begin() + 1, argv.end());
        const std::string project = project_flag(rest);
        if (!project.empty()) {
            field("project", json_string(project, false));
        }
    }
    field("args", std::to_string(rest.size()));
    std::vector<std::string> commits;
    for (const std::string &arg : rest) {
        if (is_oid(arg)) {
            commits.push_back(arg);
        }
    }
    if (!commits.empty()) {
        field("commits", json_array(commits, false));
    }
    field("ref", json_string(ref, false));
    out.push_back('}');
    return out;
}

std::vector<std::string> fields_of(std::string_view text) {
    std::vector<std::string> words;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && is_ascii_space(text[i])) {
            ++i;
        }
        if (i >= text.size()) {
            break;
        }
        const std::size_t start = i;
        while (i < text.size() && !is_ascii_space(text[i])) {
            ++i;
        }
        words.emplace_back(text.substr(start, i - start));
    }
    return words;
}

std::string encode_attr(const Attr &attr) {
    switch (attr.kind) {
    case Attr::Kind::String:
        return json_string(attr.text, false);
    case Attr::Kind::Int:
    case Attr::Kind::Duration:
        // KindDuration is int64(nanoseconds), the same digits as KindInt64.
        return std::to_string(attr.i);
    case Attr::Kind::Uint:
        return std::to_string(attr.u);
    case Attr::Kind::Float:
        return json_float(attr.f);
    case Attr::Kind::Bool:
        return attr.b ? "true" : "false";
    case Attr::Kind::List:
        return json_array(attr.list, false);
    case Attr::Kind::Json:
        return attr.text;
    }
    return "null";
}

void write_all_fd(int fd, std::string_view text) {
    while (!text.empty()) {
        const ssize_t n = ::write(fd, text.data(), text.size());
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return;
        }
        text.remove_prefix(static_cast<std::size_t>(n));
    }
}

std::string drop_note(int lost, std::string_view component, int pid) {
    // dropNote's %q of an RFC3339Nano stamp is the same bytes as a JSON string:
    // the stamp has no quote, backslash or control character.
    std::string out = "{\"time\":";
    out += json_string(audit_rfc3339_now(), false);
    out += ",\"level\":\"WARN\",\"msg\":\"audit records dropped\",\"component\":";
    out += json_string(component, false);
    out += ",\"audit_dropped_before\":";
    out += std::to_string(lost);
    out += ",\"pid\":";
    out += std::to_string(pid);
    out += "}\n";
    return out;
}

bool slot_missing(const std::string &path) {
    auto st = ovl::sys::stdfs::metadata(path);
    return !st && st.error() == ENOENT;
}

std::string numbered(std::string_view path, int n) {
    std::string out(path);
    out.push_back('.');
    out += std::to_string(n);
    return out;
}

std::string line_truncation_marker(std::size_t n) {
    return "[line truncated after " + std::to_string(n) + " bytes]\n";
}

bool is_decisive(std::string_view line) {
    return line.find("level=ERROR") != std::string_view::npos ||
           line.find("[line truncated after") != std::string_view::npos;
}

constexpr int kKeptLines = 64;

} // namespace

std::string slog_daemon_text_line(Level level, std::string_view message, std::string_view invocation,
                                  int pid, std::string_view extra) {
    const sysx::Realtime ts = sysx::realtime_clock();
    const sysx::LocalTime local = sysx::local_time(ts.sec);
    const int millis = ts.nsec / 1000000;
    const std::string time = local.ok
                                 ? format_rfc3339_nano(local.year, local.month, local.day, local.hour, local.minute,
                                                       local.second, millis * 1000000, local.offset_seconds)
                                 : format_rfc3339_nano(1970, 1, 1, 0, 0, 0, 0, 0);
    return "time=" + time + " level=" + level_string(level) + " msg=" + slog_json_string(message) +
           " component=workspaced op=daemon invocation=" + std::string(invocation) +
           " pid=" + std::to_string(pid) + std::string(extra) + "\n";
}

std::string audit_rfc3339_now() { return local_audit_rfc3339_now(); }

int audit_append_main() {
    std::string input;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(STDIN_FILENO, buf, sizeof buf);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            break;
        }
        input.append(buf, static_cast<std::size_t>(n));
    }
    const auto request = json::parse(input);
    if (!request || !request->is_object()) {
        write_all_fd(STDERR_FILENO, "audit-append: read the request on stdin: invalid character\n");
        return 2;
    }
    const json::Value *config_path = request->field("config_path");
    const json::Value *config = request->field("config");
    if (config_path == nullptr || config_path->kind() != json::Value::Kind::String || config == nullptr) {
        write_all_fd(STDERR_FILENO, "audit-append: parse the config on stdin: invalid character\n");
        return 2;
    }
    const json::Value *log_file = config->field("log_file");
    const json::Value *log_max = config->field("log_max_bytes");
    const json::Value *log_keep = config->field("log_keep");
    const json::Value *lock_timeout = config->field("lock_timeout_seconds");
    if (log_file == nullptr || log_file->kind() != json::Value::Kind::String || log_max == nullptr ||
        log_max->kind() != json::Value::Kind::Int || log_keep == nullptr ||
        log_keep->kind() != json::Value::Kind::Int || lock_timeout == nullptr ||
        lock_timeout->kind() != json::Value::Kind::Int) {
        write_all_fd(STDERR_FILENO, "audit-append: parse the config on stdin: invalid character\n");
        return 2;
    }
    const auto records = request->field("records");
    const auto argvs = request->field("argv");
    std::string error;
    auto append = [&](const json::Value *lines, std::string_view path, uint32_t mode, bool lock) {
        if (lines == nullptr || !lines->is_array() || lines->array().empty() || !error.empty()) {
            return;
        }
        auto file = open_rotating_path(path, log_max->integer(), static_cast<int>(log_keep->integer()), mode,
                                       std::chrono::seconds(lock_timeout->integer()));
        if (!file) {
            error = "open the audit log " + std::string(path) + ": " + file.error().to_string();
            return;
        }
        if (lock) {
            auto held = lock_within(file->as_raw_fd(), LockMode::Exclusive,
                                    std::chrono::seconds(lock_timeout->integer()), "audit log", path);
            if (!held) {
                error = "lock the audit log " + std::string(path) + ": " + held.error().to_string();
                return;
            }
        }
        for (const json::Value &line : lines->array()) {
            if (line.kind() != json::Value::Kind::String) {
                continue;
            }
            if (auto wrote = ovl::sys::stdfs::write_all(file->as_raw_fd(), line.str()); !wrote && error.empty()) {
                error = "append to " + std::string(path) + ": " + std::strerror(wrote.error());
            }
        }
    };
    append(records, log_file->str(), kAuditLogMode, true);
    append(argvs, argv_file_path(log_file->str()), kArgvFileMode, false);
    std::string reply = "{}\n";
    if (!error.empty()) {
        reply = "{\"error\":" + json::Value::string(error).dump() + "}\n";
    }
    write_all_fd(STDOUT_FILENO, reply);
    return error.empty() ? 0 : 1;
}

// One line of the argv file (argv.go argvSink.write): the full words, the
// key they were redacted under, the ref, the request and the time. NO_WORDS
// is a request line that could not be read, whose argv Go holds as a nil
// slice: json.Marshal writes that as null, not as an empty list.
std::string argv_line(const std::vector<std::string> &words, bool no_words, std::string_view key,
                      std::string_view ref, std::string_view request) {
    std::string line = "{\"argv\":";
    line += no_words ? "null" : json_array(words, true);
    line += ",\"key\":";
    line += json_string(key, true);
    line += ",\"ref\":";
    line += json_string(ref, true);
    line += ",\"request\":";
    line += json_string(request, true);
    line += ",\"time\":";
    line += json_string(audit_rfc3339_now(), true);
    line += "}\n";
    return line;
}

std::string format_rfc3339_nano(int year, int month, int day, int hour, int minute, int second,
                                int nsec, int offset_seconds) {
    char head[32];
    std::snprintf(head, sizeof head, "%04d-%02d-%02dT%02d:%02d:%02d", year, month, day, hour, minute,
                  second);
    std::string out = head;
    if (nsec > 0) {
        int frac = nsec;
        char digits[9];
        for (int i = 8; i >= 0; --i) {
            digits[i] = static_cast<char>('0' + (frac % 10));
            frac /= 10;
        }
        int end = 9;
        while (end > 0 && digits[end - 1] == '0') {
            --end;
        }
        out.push_back('.');
        out.append(digits, digits + end);
    }
    if (offset_seconds == 0) {
        out.push_back('Z');
        return out;
    }
    int off = offset_seconds;
    const char sign = off < 0 ? '-' : '+';
    if (off < 0) {
        off = -off;
    }
    char zone[16];
    std::snprintf(zone, sizeof zone, "%c%02d:%02d", sign, off / 3600, (off % 3600) / 60);
    out += zone;
    return out;
}

std::string new_short_id() { return new_id12(); }

std::string redacted_argv_json(const std::vector<std::string> &words, std::string_view ref,
                               bool with_command) {
    return redacted_group(words, ref, with_command);
}

std::string slog_json_string(std::string_view s) { return json_string(s, false); }

std::string argv_json_string(std::string_view s) { return json_string(s, true); }

std::string json_float_text(double value) { return json_float(value); }

std::string argv_file_path(std::string_view log_file) {
    constexpr std::string_view kSuffix = ".jsonl";
    std::string base(log_file);
    if (base.size() >= kSuffix.size() &&
        base.compare(base.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0) {
        base.resize(base.size() - kSuffix.size());
    }
    base += "-argv.jsonl";
    return base;
}

std::string reserve_counter_path(std::string_view state_dir) {
    std::string path(state_dir);
    if (path.empty() || path.back() != '/') {
        path.push_back('/');
    }
    path.append(kReserveDirName);
    path.push_back('/');
    path.append(kReserveCounter);
    return path;
}

std::expected<ovl::sys::UniqueFd, IoError>
open_rotating_path(std::string_view path, int64_t max_bytes, int keep, uint32_t mode,
                   std::chrono::milliseconds lock_timeout) {
    if (path.empty()) {
        return fail(ENOENT);
    }
    const std::string dir = directory_of(path);
    if (auto made = mkdir_all(dir, 0750); !made) {
        return std::unexpected(made.error());
    }
    const std::string lock_path = std::string(path) + ".lock";
    auto lock = ovl::sys::stdfs::open(lock_path, O_CREAT | O_RDWR, 0640);
    if (!lock) {
        return fail(lock.error());
    }
    if (auto held = lock_within(lock->as_raw_fd(), LockMode::Exclusive, lock_timeout, "audit log",
                                lock_path);
        !held) {
        return std::unexpected(held.error());
    }
    // Held until this function returns: the lock fd's destructor releases it,
    // which is Go's defer lock.Close() after the log file is opened.
    auto info = ovl::sys::stdfs::metadata(path);
    if (info && info->st_size >= max_bytes) {
        // Lowest missing slot in 1..keep-1. None missing: gap stays at keep,
        // and the oldest kept file is overwritten, as intended.
        int gap = keep;
        for (int i = 1; i < keep; ++i) {
            if (slot_missing(numbered(path, i))) {
                gap = i;
                break;
            }
        }
        for (int i = gap - 1; i >= 1; --i) {
            (void)ovl::sys::stdfs::rename(numbered(path, i), numbered(path, i + 1));
        }
        // A rerun that shifted from keep again would lose the file this shift
        // just parked in the free slot.
        WS_KILL_POINT("log-rotating");
        if (auto renamed = ovl::sys::stdfs::rename(path, numbered(path, 1)); !renamed) {
            return fail(renamed.error());
        }
        (void)ovl::sys::stdfs::remove_file(numbered(path, keep + 1));
    }
    auto file = ovl::sys::stdfs::open(path, O_CREAT | O_APPEND | O_WRONLY, mode);
    if (!file) {
        return fail(file.error());
    }
    if (auto st = ovl::sys::fstat(file->as_raw_fd()); st && (st->st_mode & 0777) != mode) {
        (void)ovl::sys::fchmod(file->as_raw_fd(), mode);
    }
    return std::move(*file);
}

std::expected<AuditDrops, IoError> AuditDrops::fill(std::string_view state_dir,
                                                   std::chrono::milliseconds lock_timeout) {
    const std::string dir = std::string(state_dir) + "/" + std::string(kReserveDirName);
    if (auto made = mkdir_all(dir, 0700); !made) {
        return std::unexpected(made.error());
    }
    const std::string path = reserve_counter_path(state_dir);
    auto existing = ovl::sys::stdfs::symlink_metadata(path);
    if (existing && existing->st_blocks * 512 >= kReserveCounterBytes) {
        return AuditDrops{path, lock_timeout};
    }
    auto fd = ovl::sys::stdfs::open(path, O_WRONLY | O_CREAT, 0600);
    if (!fd) {
        return fail(fd.error());
    }
    if (auto allocated = ovl::sys::fallocate(fd->as_raw_fd(), 0, 0, kReserveCounterBytes);
        !allocated) {
        return fail(allocated.error().err);
    }
    return AuditDrops{path, lock_timeout};
}

std::expected<int, IoError> AuditDrops::update(const std::function<int(int)> &change) {
    auto fd = ovl::sys::stdfs::open(path_, O_RDWR, 0);
    if (!fd) {
        return fail(fd.error());
    }
    auto st = ovl::sys::fstat(fd->as_raw_fd());
    if (!st) {
        return fail(st.error().err);
    }
    if (st->st_blocks * 512 < kReserveCounterBytes) {
        return std::unexpected(IoError{
            ENOSPC, "audit drop counter " + path_ +
                        " has no allocated block (recreated on a full filesystem)"});
    }
    if (auto held = lock_within(fd->as_raw_fd(), LockMode::Exclusive, lock_timeout_, "audit-dropped",
                                path_);
        !held) {
        return std::unexpected(held.error());
    }
    const std::string raw = pread_some(fd->as_raw_fd(), 32, 0);
    const int old = parse_counter(raw);
    const int now = change(old);
    if (now != old) {
        char field[64];
        const int n = std::snprintf(field, sizeof field, "%-31d\n", now);
        if (n < 0 || static_cast<std::size_t>(n) >= sizeof field) {
            return fail(EINVAL);
        }
        if (auto w = pwrite_all(fd->as_raw_fd(), std::string_view(field, static_cast<std::size_t>(n)), 0);
            !w) {
            return std::unexpected(w.error());
        }
    }
    return now;
}

std::pair<int, bool> AuditDrops::count() const {
    auto fd = ovl::sys::stdfs::open(path_, O_RDONLY, 0);
    if (!fd) {
        return {0, false};
    }
    auto st = ovl::sys::fstat(fd->as_raw_fd());
    if (!st || st->st_blocks * 512 < kReserveCounterBytes) {
        return {0, false};
    }
    if (auto held = lock_within(fd->as_raw_fd(), LockMode::Shared, lock_timeout_, "audit-dropped", path_);
        !held) {
        return {0, false};
    }
    const std::string raw = pread_some(fd->as_raw_fd(), 32, 0);
    return {parse_counter(raw), true};
}

Attr Attr::str(std::string key, std::string value) {
    Attr a;
    a.key = std::move(key);
    a.kind = Kind::String;
    a.text = std::move(value);
    return a;
}

Attr Attr::integer(std::string key, int64_t value) {
    Attr a;
    a.key = std::move(key);
    a.kind = Kind::Int;
    a.i = value;
    return a;
}

Attr Attr::uinteger(std::string key, uint64_t value) {
    Attr a;
    a.key = std::move(key);
    a.kind = Kind::Uint;
    a.u = value;
    return a;
}

Attr Attr::floating(std::string key, double value) {
    Attr a;
    a.key = std::move(key);
    a.kind = Kind::Float;
    a.f = value;
    return a;
}

Attr Attr::boolean(std::string key, bool value) {
    Attr a;
    a.key = std::move(key);
    a.kind = Kind::Bool;
    a.b = value;
    return a;
}

Attr Attr::duration(std::string key, std::chrono::nanoseconds value) {
    Attr a;
    a.key = std::move(key);
    a.kind = Kind::Duration;
    a.i = value.count();
    return a;
}

Attr Attr::json(std::string key, std::string encoded) {
    Attr a;
    a.key = std::move(key);
    a.kind = Kind::Json;
    a.text = std::move(encoded);
    return a;
}

Attr Attr::argv(std::string key, std::vector<std::string> words) {
    Attr a;
    a.key = std::move(key);
    a.kind = Kind::List;
    a.list = std::move(words);
    return a;
}

struct AuditSession::Impl {
    LogConfig config;
    LogIdentity identity;
    AuditDrops drops;
    std::mutex mu;
    std::condition_variable cv;
    std::condition_variable drained_cv;
    std::vector<Item> queue;
    int generation = 0;
    int drained = 0;
    bool closed = false;
    // The batch the append thread has taken was counted by a timed-out flush
    // or destructor. The thread skips writing it.
    bool drop_inflight = false;
    int inflight = 0;
    bool finished = false;
};

// The caller holds IMPL.mu. The returned count is what the caller adds to the
// drop counter after releasing the mutex.
int AuditSession::take_undrained(Impl &impl) {
    const int n = static_cast<int>(impl.queue.size()) + impl.inflight;
    impl.queue.clear();
    if (impl.inflight > 0) {
        impl.drop_inflight = true;
    }
    impl.inflight = 0;
    impl.drained = impl.generation;
    return n;
}

void AuditSession::count_drop(AuditDrops &drops, int n) {
    if (n > 0) {
        (void)drops.update([n](int v) { return v + n; });
    }
}

void audit_drop_warning(const LogConfig &config, int records, int argvs, std::string_view error) {
    const auto bound = config.helper_bound;
    std::string bound_text;
    if (bound.count() % 1000 == 0) {
        bound_text = std::to_string(bound.count() / 1000) + "s";
    } else {
        bound_text = std::to_string(bound.count()) + "ms";
    }
    std::fprintf(stderr,
                 "time=%s level=WARN msg=\"audit record dropped\" component=workspaced op=%s records=%d argvs=%d error=\"%s\" bound=%s\n",
                 audit_rfc3339_now().c_str(), config.state_dir.c_str(), records, argvs,
                 std::string(error).c_str(), bound_text.c_str());
}

void AuditSession::audit_thread(std::shared_ptr<Impl> impl) {
    for (;;) {
        std::vector<Item> batch;
        int gen = 0;
        {
            std::unique_lock lock(impl->mu);
            impl->cv.wait(lock, [&] { return impl->closed || !impl->queue.empty(); });
            if (impl->queue.empty()) {
                impl->finished = true;
                impl->drained_cv.notify_all();
                return;
            }
            batch.swap(impl->queue);
            gen = impl->generation;
            impl->inflight = static_cast<int>(batch.size());
        }
        {
            std::lock_guard lock(impl->mu);
            if (impl->drop_inflight) {
                impl->drop_inflight = false;
                impl->inflight = 0;
                impl->drained_cv.notify_all();
                continue;
            }
        }
        std::vector<std::string> records;
        std::vector<std::string> argvs;
        for (Item &item : batch) {
            if (item.argv) {
                argvs.push_back(std::move(item.line));
            } else {
                records.push_back(std::move(item.line));
            }
        }
        append_batch(*impl, std::move(records), std::move(argvs));
        {
            std::lock_guard lock(impl->mu);
            if (gen > impl->drained) {
                impl->drained = gen;
            }
            impl->inflight = 0;
        }
        impl->drained_cv.notify_all();
    }
}

AuditSession::AuditSession(LogConfig config, LogIdentity identity, std::shared_ptr<Impl> impl)
    : config_(std::move(config)), identity_(std::move(identity)), impl_(std::move(impl)),
      thread_([state = impl_] { AuditSession::audit_thread(state); }) {}

AuditSession::~AuditSession() {
    {
        std::lock_guard lock(impl_->mu);
        impl_->closed = true;
    }
    impl_->cv.notify_all();
    bool done = false;
    int dropped = 0;
    {
        std::unique_lock lock(impl_->mu);
        const auto deadline = std::chrono::steady_clock::now() + config_.append_bound;
        impl_->drained_cv.wait_until(lock, deadline, [&] { return impl_->finished; });
        done = impl_->finished;
        if (!done) {
            dropped = take_undrained(*impl_);
        }
    }
    if (dropped > 0) {
        count_drop(impl_->drops, dropped);
    }
    if (!thread_.joinable()) {
        return;
    }
    if (done) {
        thread_.join();
    } else {
        // The append thread is inside a write or the test block. Joining would
        // wait for the filesystem. It holds its own shared_ptr, so detaching
        // does not free the state under it. Go's Close SIGKILLs the helper
        // instead of waiting; this is that bound, in-process.
        thread_.detach();
    }
}

std::expected<std::unique_ptr<AuditSession>, IoError> AuditSession::open(
    LogConfig config, std::string_view op, std::optional<LogIdentity> supplied_identity) {
    auto drops = AuditDrops::fill(config.state_dir, config.lock_timeout);
    if (!drops) {
        return std::unexpected(drops.error());
    }
    LogIdentity identity;
    if (supplied_identity) {
        identity = std::move(*supplied_identity);
    } else {
        identity.component = std::string(kProgramName);
        identity.op = std::string(op);
        identity.invocation = new_id12();
        identity.pid = sysx::get_pid();
        const std::string request = sysx::get_env(kRequestEnv);
        if (op == "daemon") {
            identity.has_request = false;
        } else if (!request.empty()) {
            identity.request = request;
        } else {
            identity.request = identity.invocation;
        }
    }
    auto impl = std::make_shared<Impl>();
    impl->config = config;
    impl->identity = identity;
    impl->drops = std::move(*drops);
    return std::unique_ptr<AuditSession>(
        new AuditSession(std::move(config), std::move(identity), std::move(impl)));
}

void AuditSession::request_command_line(std::string_view key, const std::vector<std::string> &words,
                                        std::string_view ref, std::string_view request, bool no_words) {
    Item item;
    item.argv = true;
    item.line = argv_line(words, no_words, key, ref, request);
    enqueue(std::move(item));
}

void AuditSession::enqueue(Item item) {
    std::lock_guard lock(impl_->mu);
    if (impl_->closed) {
        return;
    }
    impl_->queue.push_back(std::move(item));
    ++impl_->generation;
    impl_->cv.notify_one();
}

std::string audit_json_record(const LogIdentity &identity, Level level, std::string_view message,
                              const std::vector<Attr> &attrs) {
    std::string line = "{\"time\":";
    line += json_string(audit_rfc3339_now(), false);
    line += ",\"level\":";
    line += json_string(level_string(level), false);
    line += ",\"msg\":";
    line += json_string(message, false);
    line += ",\"component\":";
    line += json_string(identity.component, false);
    line += ",\"op\":";
    line += json_string(identity.op, false);
    if (identity.has_request) {
        line += ",\"request\":";
        line += json_string(identity.request, false);
    }
    line += ",\"invocation\":";
    line += json_string(identity.invocation, false);
    line += ",\"pid\":";
    line += std::to_string(identity.pid);
    for (const Attr &attr : attrs) {
        if (attr.key.empty()) {
            continue;
        }
        line.push_back(',');
        line += json_string(attr.key, false);
        line.push_back(':');
        line += encode_attr(attr);
    }
    line += "}\n";
    return line;
}

void AuditSession::record(Level level, std::string_view message, std::vector<Attr> attrs) {
    // Why an argv line names the request: Go writes requestID, the id the
    // environment gave THAT process (argv.go argvSink.write), on every line.
    // In the daemon that is the daemon's own invocation id (ops.go
    // setupLogging: with no request in the environment, requestID =
    // invocation), not the id of the request it is serving; the records'
    // "request" attribute names that one, so it is not what the file gets.
    const std::string &argv_request = identity_.invocation;
    std::vector<Attr> rendered;
    rendered.reserve(attrs.size());
    for (Attr &attr : attrs) {
        const bool list_key = attr.kind == Attr::Kind::List && (attr.key == "argv" || attr.key == "args");
        // A Json attribute is a group a caller already redacted (RequestLog's
        // carrier): not a command line to rewrite, and inlined as it is.
        const bool cmdline_key = attr.kind == Attr::Kind::String &&
                                 (attr.key == "peer_cmdline" || attr.key == "caller_cmdline");
        // An empty word list is a request whose line could not be read: Go's
        // nil slice, whose file line is {"argv":null,...} (the server writes
        // it; this loop would write an empty list) and whose record group is
        // the group of no words, which redacted_group makes here.
        const bool nil_argv = list_key && attr.list.empty();
        if (list_key || cmdline_key) {
            const std::vector<std::string> words =
                list_key ? attr.list : fields_of(attr.text);
            const std::string ref = new_id12();
            const bool with_command = attr.key != "args";
            if (!nil_argv) {
                Item argv_item;
                argv_item.argv = true;
                argv_item.line = argv_line(words, false, attr.key, ref, argv_request);
                enqueue(std::move(argv_item));
            }
            Attr group = Attr::json(attr.key, redacted_group(words, ref, with_command));
            rendered.push_back(std::move(group));
            continue;
        }
        rendered.push_back(std::move(attr));
    }
    Item item;
    item.line = audit_json_record(identity_, level, message, rendered);
    enqueue(std::move(item));
}

void AuditSession::flush() {
    int gen = 0;
    {
        std::lock_guard lock(impl_->mu);
        gen = impl_->generation;
    }
    int dropped = 0;
    {
        std::unique_lock lock(impl_->mu);
        const auto deadline = std::chrono::steady_clock::now() + config_.append_bound;
        const bool done = impl_->drained_cv.wait_until(lock, deadline, [&] {
            return impl_->drained >= gen || impl_->finished;
        });
        if (done) {
            return;
        }
        dropped = take_undrained(*impl_);
    }
    impl_->drained_cv.notify_all();
    count_drop(impl_->drops, dropped);
}

bool AuditSession::append_batch(Impl &impl, std::vector<std::string> records,
                                std::vector<std::string> argvs) {
    const auto counted = impl.drops.count();
    const int lost = counted.second ? counted.first : 0;
    if (lost > 0) {
        records.insert(records.begin(), drop_note(lost, impl.identity.component, impl.identity.pid));
    }
    int in[2] = {-1, -1}, out[2] = {-1, -1};
    if (::pipe2(in, O_CLOEXEC) != 0 || ::pipe2(out, O_CLOEXEC) != 0) return false;
    char self[4096]{};
    const ssize_t self_n = ::readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (self_n <= 0) return false;
    const pid_t child = ::fork();
    if (child == 0) {
        (void)::setsid();
        (void)::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() == 1) ::_exit(127);
        (void)::dup2(in[0], STDIN_FILENO);
        (void)::dup2(out[1], STDOUT_FILENO);
        ::close(in[0]); ::close(in[1]); ::close(out[0]); ::close(out[1]);
        char *const argv[] = {self, const_cast<char *>("audit-append"), nullptr};
        ::execv(self, argv);
        ::_exit(127);
    }
    if (child < 0) return false;
    ::close(in[0]); ::close(out[1]);
    json::Value request = json::Value::object({
        {"config_path", json::Value::string(impl.config.state_dir)},
        {"config", json::Value::object({{"log_file", json::Value::string(impl.config.log_file)},
                                          {"log_max_bytes", json::Value::integer(impl.config.log_max_bytes)},
                                          {"log_keep", json::Value::integer(impl.config.log_keep)},
                                          {"lock_timeout_seconds", json::Value::integer(impl.config.lock_timeout.count() / 1000)}})},
        {"records", json::Value::strings(records)}, {"argv", json::Value::strings(argvs)}});
    const std::string input = request.dump();
    (void)::write(in[1], input.data(), input.size());
    ::close(in[1]);
    (void)::fcntl(out[0], F_SETFL, ::fcntl(out[0], F_GETFL) | O_NONBLOCK);
    std::string reply;
    const auto deadline = std::chrono::steady_clock::now() + impl.config.helper_bound;
    int status = 0;
    for (;;) {
        char buf[4096];
        const ssize_t n = ::read(out[0], buf, sizeof buf);
        if (n > 0) reply.append(buf, static_cast<std::size_t>(n));
        const pid_t waited = ::waitpid(child, &status, WNOHANG);
        if (waited == child) break;
        if (std::chrono::steady_clock::now() >= deadline) {
            (void)::kill(-child, SIGKILL);
            ::close(out[0]);
            const int dropped = static_cast<int>(records.size() + argvs.size()) - (lost > 0 ? 1 : 0);
            count_drop(impl.drops, dropped);
            audit_drop_warning(impl.config, dropped, 0, "audit-append helper did not return within its bound");
            return false;
        }
        pollfd fd{out[0], POLLIN | POLLHUP, 0};
        (void)::poll(&fd, 1, 5);
    }
    for (;;) { char buf[4096]; const ssize_t n = ::read(out[0], buf, sizeof buf); if (n <= 0) break; reply.append(buf, static_cast<std::size_t>(n)); }
    ::close(out[0]);
    const auto parsed = json::parse(reply);
    const json::Value *error = parsed && parsed->is_object() ? parsed->field("error") : nullptr;
    if (!parsed || !parsed->is_object() || (error != nullptr && error->kind() == json::Value::Kind::String) || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        const int dropped = static_cast<int>(records.size() + argvs.size()) - (lost > 0 ? 1 : 0);
        count_drop(impl.drops, dropped);
        audit_drop_warning(impl.config, dropped, 0, "audit-append helper failed");
        return false;
    }
    if (lost > 0) (void)impl.drops.update([lost](int n) { return n - lost; });
    return true;
}

ClientWriter::ClientWriter(std::string name, std::function<void(std::string_view)> out, int depth)
    : name_(std::move(name)), out_(std::move(out)), depth_(depth), thread_([this] { run(); }) {}

ClientWriter::~ClientWriter() { flush(); }

void ClientWriter::set_line_max(int n) {
    std::lock_guard lock(mu_);
    line_max_ = n > 0 ? n : kDefaultLineMaxBytes;
}

void ClientWriter::queue_or_drop(std::string segment) {
    if (closed_) {
        return;
    }
    if (static_cast<int>(queue_.size()) >= depth_) {
        ++dropped_;
        return;
    }
    queue_.push_back(std::move(segment));
    cv_.notify_one();
}

void ClientWriter::emit_line(const std::string &line) {
    if (!is_decisive(line)) {
        return;
    }
    decisive_.push_back(line);
    if (static_cast<int>(decisive_.size()) > kKeptLines) {
        decisive_.erase(decisive_.begin(), decisive_.end() - kKeptLines);
    }
}

void ClientWriter::write(std::string_view bytes) {
    std::lock_guard lock(mu_);
    std::string_view rest = bytes;
    while (!rest.empty()) {
        if (partial_.size() >= static_cast<std::size_t>(line_max_) && rest.front() != '\n') {
            const std::string marker = line_truncation_marker(partial_.size());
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
        const std::string segment(rest.substr(0, take));
        rest.remove_prefix(take);
        partial_ += segment;
        if (!segment.empty() && segment.back() == '\n') {
            emit_line(partial_);
            partial_.clear();
        }
        queue_or_drop(segment);
    }
}

void ClientWriter::flush() {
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
    if (dropped > 0 && out_) {
        const std::string note =
            std::string(kProgramName) + ": " + std::to_string(dropped) +
            " output segments of " + name_ +
            " were not written to stderr because it was not read in time; the lines that explain "
            "the outcome follow again\n";
        out_(note);
        for (const std::string &line : replay) {
            out_(line);
        }
    }
}

void ClientWriter::run() {
    for (;;) {
        std::string segment;
        {
            std::unique_lock lock(mu_);
            cv_.wait(lock, [&] { return closed_ || !queue_.empty(); });
            if (queue_.empty()) {
                return;
            }
            segment = std::move(queue_.front());
            queue_.pop_front();
        }
        if (out_) {
            out_(segment);
        }
    }
}

int64_t ClientWriter::dropped() const {
    std::lock_guard lock(mu_);
    return dropped_;
}

} // namespace ws

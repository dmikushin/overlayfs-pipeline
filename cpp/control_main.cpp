// SPDX-License-Identifier: GPL-2.0-or-later
//
// wscore_control: the control-socket server for this slice, and the stub it
// execs for an allowed request. It never binds the live socket; serve() refuses
// that path before socket().

#include "core/agent_client.hpp"
#include "core/audit.hpp"
#include "core/build_exec_gate.hpp"
#include "core/commands.hpp"
#include "core/control_config.hpp"
#include "core/control_protocol.hpp"
#include "core/control_server.hpp"
#include "core/fsread.hpp"
#include "core/handover.hpp"
#include "core/identity.hpp"
#include "core/json_go.hpp"
#include "core/killpoint.hpp"
#include "core/mount_worker.hpp"
#include "core/quota.hpp"
#include "core/path_util.hpp"
#include "core/request_updown.hpp"
#include "core/snapserve.hpp"
#include "core/store_maintenance.hpp"
#include "core/supervisor.hpp"
#include "core/sysx.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <memory>
#include <expected>
#include <optional>
#include <sys/stat.h>
#include <cstdlib>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

namespace {

volatile sig_atomic_t serve_stopped = 0;

void stop_serve(int) { serve_stopped = 1; }

std::string need(int &i, int argc, char **argv, const char *flag) {
    if (i + 1 >= argc) {
        std::fprintf(stderr, "control: %s needs a value\n", flag);
        std::exit(2);
    }
    return argv[++i];
}

// ---------------------------------------------------------------------------
// `workspaced handover PREFIX` (internal/engine/handover.go:256-470).
//
// The operator command asks the serving daemon of every pipeline that runs
// PREFIX/current/workspaced to hand over to the release PREFIX/current names
// now. Its texts are the Go command's, including the slog record Main writes
// for the usage and EvalSymlinks errors.

void write_stderr(std::string_view text) {
    while (!text.empty()) {
        const ssize_t n = ::write(STDERR_FILENO, text.data(), text.size());
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (n == 0) {
            return;
        }
        text.remove_prefix(static_cast<std::size_t>(n));
    }
}

struct HandoverIdentity {
    std::string request;
    std::string invocation;
    int pid = 0;
};

// main.go's deferred `logger.Error(err, "exit", code)` after setupLogging(nil,
// "handover"): component, op, request, invocation, pid, then exit.
void handover_log_error(const HandoverIdentity &id, std::string_view message, int code) {
    write_stderr(ws::slog_text_line(
        message, {{"component", "workspaced"},
                  {"op", "handover"},
                  {"request", id.request},
                  {"invocation", id.invocation},
                  {"pid", std::to_string(id.pid)},
                  {"exit", std::to_string(code)}}));
}

// os.ReadFile: open/read PathError texts.
std::expected<std::string, std::string> read_file_go(const std::string &path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return std::unexpected(ws::go_path_error("open", path, errno));
    }
    std::string out;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int error = errno;
            ::close(fd);
            return std::unexpected(ws::go_path_error("read", path, error));
        }
        if (n == 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    ::close(fd);
    return out;
}

struct AtoiResult {
    int64_t value = 0;
    bool ok = false;
    std::string error;
};

// strconv.Atoi on this 64-bit host: optional one sign, decimal digits, int64
// range; the sentence carries Go's `parsing %q` text.
AtoiResult go_atoi(const std::string &text) {
    AtoiResult result;
    std::size_t at = 0;
    bool negative = false;
    if (at < text.size() && (text[at] == '+' || text[at] == '-')) {
        negative = text[at] == '-';
        ++at;
    }
    auto syntax = [&] {
        result.error = "strconv.Atoi: parsing " + ws::go_quote(text) + ": invalid syntax";
        return result;
    };
    if (at >= text.size()) {
        return syntax();
    }
    unsigned __int128 magnitude = 0;
    const unsigned __int128 cap = static_cast<unsigned __int128>(1) << 64; // > int64's magnitude
    for (std::size_t i = at; i < text.size(); ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return syntax();
        }
        if (magnitude < cap) {
            magnitude = magnitude * 10 + static_cast<unsigned>(text[i] - '0');
            if (magnitude > cap) {
                magnitude = cap;
            }
        }
    }
    const unsigned __int128 limit =
        negative ? static_cast<unsigned __int128>(1) << 63 : (static_cast<unsigned __int128>(1) << 63) - 1;
    if (magnitude > limit) {
        result.error = "strconv.Atoi: parsing " + ws::go_quote(text) + ": value out of range";
        result.value = negative ? INT64_MIN : INT64_MAX;
        return result;
    }
    if (negative) {
        result.value = magnitude == (static_cast<unsigned __int128>(1) << 63)
                           ? INT64_MIN
                           : -static_cast<int64_t>(magnitude);
    } else {
        result.value = static_cast<int64_t>(magnitude);
    }
    result.ok = true;
    return result;
}

std::string pids_value(const std::vector<int> &pids) {
    std::string out = "[";
    for (std::size_t i = 0; i < pids.size(); ++i) {
        if (i != 0) {
            out.push_back(' ');
        }
        out += std::to_string(pids[i]);
    }
    out.push_back(']');
    return out;
}

bool contains_pid(const std::vector<int> &pids, int pid) {
    return std::find(pids.begin(), pids.end(), pid) != pids.end();
}

// Go processAlive (handover.go:384-386): kill(pid, 0) == nil; EPERM is not
// alive.
bool process_alive(int pid) { return pid > 0 && ::kill(static_cast<pid_t>(pid), 0) == 0; }

// processEnv (handover.go:458-470): one variable of another process's
// environment, empty when unreadable or absent.
std::string process_env(int pid, std::string_view name) {
    auto raw = read_file_go("/proc/" + std::to_string(pid) + "/environ");
    if (!raw) {
        return {};
    }
    const std::string prefix = std::string(name) + "=";
    const std::string &data = *raw;
    std::size_t begin = 0;
    for (;;) {
        const std::size_t end = data.find('\0', begin);
        const std::string_view entry(data.data() + begin, (end == std::string::npos ? data.size() : end) - begin);
        if (entry.starts_with(prefix)) {
            return std::string(entry.substr(prefix.size()));
        }
        if (end == std::string::npos) {
            break;
        }
        begin = end + 1;
        if (begin > data.size()) {
            break;
        }
    }
    return {};
}

// strings.Split(strings.TrimSuffix(raw, "\x00"), "\x00").
std::vector<std::string> cmdline_argv(const std::string &raw) {
    std::string text = raw;
    if (!text.empty() && text.back() == '\0') {
        text.pop_back();
    }
    std::vector<std::string> argv;
    std::size_t begin = 0;
    for (;;) {
        const std::size_t end = text.find('\0', begin);
        if (end == std::string::npos) {
            argv.push_back(text.substr(begin));
            break;
        }
        argv.push_back(text.substr(begin, end - begin));
        begin = end + 1;
    }
    return argv;
}

// filepath.EvalSymlinks (path/filepath/symlink.go walkSymlinks), component
// by component, with Go's PathError and ENOTDIR texts. Go's Clean is
// ws::clean_path.
std::expected<std::string, std::string> eval_symlinks_go(const std::string &original) {
    std::string path = original;
    std::size_t vol_len = (!path.empty() && path[0] == '/') ? 1 : 0;
    std::string vol = path.substr(0, vol_len);
    std::string dest = vol;
    int links = 0;
    std::size_t start = vol_len;
    std::size_t end = vol_len;
    while (start < path.size()) {
        while (start < path.size() && path[start] == '/') {
            ++start;
        }
        end = start;
        while (end < path.size() && path[end] != '/') {
            ++end;
        }
        if (end == start) {
            break;
        }
        const std::string component = path.substr(start, end - start);
        if (component == ".") {
            start = end;
            continue;
        }
        if (component == "..") {
            std::ptrdiff_t r = static_cast<std::ptrdiff_t>(dest.size()) - 1;
            for (; r >= static_cast<std::ptrdiff_t>(vol_len); --r) {
                if (dest[static_cast<std::size_t>(r)] == '/') {
                    break;
                }
            }
            if (r < static_cast<std::ptrdiff_t>(vol_len) || dest.substr(static_cast<std::size_t>(r + 1)) == "..") {
                if (dest.size() > vol_len) {
                    dest.push_back('/');
                }
                dest += "..";
            } else {
                dest.erase(static_cast<std::size_t>(r));
            }
            start = end;
            continue;
        }
        if (dest.size() > vol_len && dest.back() != '/') {
            dest.push_back('/');
        }
        dest += component;
        struct stat st {};
        if (::lstat(dest.c_str(), &st) != 0) {
            return std::unexpected(ws::go_path_error("lstat", dest, errno));
        }
        if (!S_ISLNK(st.st_mode)) {
            if (!S_ISDIR(st.st_mode) && end < path.size()) {
                return std::unexpected(ws::go_errno_text(ENOTDIR));
            }
            start = end;
            continue;
        }
        ++links;
        if (links > 255) {
            return std::unexpected(std::string("EvalSymlinks: too many links"));
        }
        std::string link;
        std::size_t cap = 256;
        for (;;) {
            std::vector<char> buf(cap);
            const ssize_t n = ::readlink(dest.c_str(), buf.data(), buf.size());
            if (n < 0) {
                return std::unexpected(ws::go_path_error("readlink", dest, errno));
            }
            if (static_cast<std::size_t>(n) < buf.size()) {
                link.assign(buf.data(), static_cast<std::size_t>(n));
                break;
            }
            if (cap > (1u << 20)) {
                return std::unexpected(ws::go_path_error("readlink", dest, ENAMETOOLONG));
            }
            cap *= 2;
        }
        path = link + path.substr(end);
        if (!link.empty() && link[0] == '/') {
            vol = "/";
            vol_len = 1;
            dest = "/";
            end = 1;
        } else {
            std::ptrdiff_t r = static_cast<std::ptrdiff_t>(dest.size()) - 1;
            for (; r >= static_cast<std::ptrdiff_t>(vol_len); --r) {
                if (dest[static_cast<std::size_t>(r)] == '/') {
                    break;
                }
            }
            if (r < static_cast<std::ptrdiff_t>(vol_len)) {
                dest = vol;
            } else {
                dest.erase(static_cast<std::size_t>(r));
            }
            end = 0;
        }
        start = end;
    }
    return ws::clean_path(dest);
}

// Go encoding/json into handoverRecord: unknown keys ignored, field names
// matched exactly first and case-insensitively otherwise, JSON null leaves
// the field as is, a wrong type or malformed document fails the read.
std::optional<ws::handover::Record> read_handover(const std::string &control) {
    auto raw = read_file_go(control + ".handover");
    if (!raw) {
        return std::nullopt;
    }
    auto parsed = ws::json::parse(*raw);
    if (!parsed) {
        return std::nullopt;
    }
    if (parsed->is_null()) {
        return ws::handover::Record {};
    }
    if (!parsed->is_object()) {
        return std::nullopt;
    }
    constexpr std::string_view names[] = {"old_pid", "new_pid", "new_exe", "in_flight", "outcome", "time"};
    const auto fold = [](std::string_view a, std::string_view b) {
        if (a.size() != b.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a.size(); ++i) {
            char x = a[i];
            char y = b[i];
            if (x >= 'A' && x <= 'Z') {
                x = static_cast<char>(x - 'A' + 'a');
            }
            if (y >= 'A' && y <= 'Z') {
                y = static_cast<char>(y - 'A' + 'a');
            }
            if (x != y) {
                return false;
            }
        }
        return true;
    };
    const auto json_int = [](const ws::json::Value &value, int64_t &out) {
        if (value.kind() != ws::json::Value::Kind::Int) {
            return false;
        }
        const std::string &text = value.number_text();
        if (text.find_first_of(".eE") != std::string::npos) {
            return false;
        }
        const char *begin = text.data();
        const char *finish = text.data() + text.size();
        if (begin != finish && *begin == '+') {
            return false;
        }
        int64_t parsed_value = 0;
        const auto result = std::from_chars(begin, finish, parsed_value);
        if (result.ec != std::errc{} || result.ptr != finish) {
            return false;
        }
        out = parsed_value;
        return true;
    };
    ws::handover::Record record;
    for (const auto &[key, value] : parsed->object()) {
        int field = -1;
        for (int i = 0; i < 6; ++i) {
            if (key == names[i]) {
                field = i;
                break;
            }
        }
        if (field < 0) {
            for (int i = 0; i < 6; ++i) {
                if (fold(key, names[i])) {
                    field = i;
                    break;
                }
            }
        }
        if (field < 0 || value.is_null()) {
            continue;
        }
        if (field == 0) {
            int64_t number = 0;
            if (!json_int(value, number)) {
                return std::nullopt;
            }
            record.old_pid = static_cast<int>(number);
        } else if (field == 1) {
            int64_t number = 0;
            if (!json_int(value, number)) {
                return std::nullopt;
            }
            record.new_pid = static_cast<int>(number);
        } else if (field == 3) {
            if (!json_int(value, record.in_flight)) {
                return std::nullopt;
            }
        } else {
            if (value.kind() != ws::json::Value::Kind::String) {
                return std::nullopt;
            }
            if (field == 2) {
                record.new_exe = value.str();
            } else if (field == 4) {
                record.outcome = value.str();
            } else {
                record.time = value.str();
            }
        }
    }
    return record;
}

int64_t days_from_civil(int64_t year, unsigned month, unsigned day) {
    year -= month <= 2;
    const int64_t era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(year - era * 400);
    const unsigned doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

// time.Parse(time.RFC3339Nano) to Unix nanoseconds. The fraction is optional
// ('.' or ','), digits past nanoseconds are truncated, and the zone must be Z
// or ±HH:MM.
bool parse_rfc3339_nano(std::string_view text, int64_t &nanos) {
    const auto digits = [&](std::size_t at, std::size_t count, int &out) {
        if (at + count > text.size()) {
            return false;
        }
        int value = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const char c = text[at + i];
            if (c < '0' || c > '9') {
                return false;
            }
            value = value * 10 + (c - '0');
        }
        out = value;
        return true;
    };
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;
    if (text.size() < 20 || !digits(0, 4, year) || text[4] != '-' || !digits(5, 2, month) || text[7] != '-' ||
        !digits(8, 2, day) || text[10] != 'T' || !digits(11, 2, hour) || text[13] != ':' ||
        !digits(14, 2, minute) || text[16] != ':' || !digits(17, 2, second)) {
        return false;
    }
    if (month < 1 || month > 12 || day < 1 || hour > 23 || minute > 59 || second > 59) {
        return false;
    }
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    const int month_days = month == 2 && leap ? 29 : kDays[month - 1];
    if (day > month_days) {
        return false;
    }
    std::size_t at = 19;
    int64_t fraction = 0;
    if (at < text.size() && (text[at] == '.' || text[at] == ',')) {
        ++at;
        const std::size_t begin = at;
        int taken = 0;
        int scale = 100000000;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') {
            if (taken < 9) {
                fraction += (text[at] - '0') * scale;
                scale /= 10;
                ++taken;
            }
            ++at;
        }
        if (at == begin) {
            return false;
        }
    }
    int offset_seconds = 0;
    if (at >= text.size()) {
        return false;
    }
    if (text[at] == 'Z') {
        ++at;
    } else if (text[at] == '+' || text[at] == '-') {
        const bool positive = text[at] == '+';
        ++at;
        int off_hour = 0;
        int off_minute = 0;
        if (!digits(at, 2, off_hour) || at + 2 >= text.size() || text[at + 2] != ':' ||
            !digits(at + 3, 2, off_minute) || off_hour > 23 || off_minute > 59) {
            return false;
        }
        at += 5;
        offset_seconds = (off_hour * 3600 + off_minute * 60) * (positive ? 1 : -1);
    } else {
        return false;
    }
    if (at != text.size()) {
        return false;
    }
    const int64_t days = days_from_civil(year, static_cast<unsigned>(month), static_cast<unsigned>(day));
    const int64_t seconds = days * 86400 + hour * 3600 + minute * 60 + second - offset_seconds;
    nanos = seconds * 1000000000LL + fraction;
    return true;
}

int64_t now_nanos() {
    const ws::sysx::Realtime now = ws::sysx::realtime_clock();
    return now.sec * 1000000000LL + now.nsec;
}

// time.Duration.String for a whole number of seconds (150s -> "2m30s").
std::string duration_seconds_text(int64_t total) {
    if (total < 60) {
        return std::to_string(total) + "s";
    }
    const int64_t hours = total / 3600;
    const int64_t minutes = (total % 3600) / 60;
    const int64_t seconds = total % 60;
    if (hours != 0) {
        return std::to_string(hours) + "h" + std::to_string(minutes) + "m" + std::to_string(seconds) + "s";
    }
    return std::to_string(minutes) + "m" + std::to_string(seconds) + "s";
}

std::string readlink_path(const std::string &path) {
    std::size_t cap = 256;
    for (;;) {
        std::vector<char> buf(cap);
        const ssize_t n = ::readlink(path.c_str(), buf.data(), buf.size());
        if (n < 0) {
            return {};
        }
        if (static_cast<std::size_t>(n) < buf.size()) {
            return std::string(buf.data(), static_cast<std::size_t>(n));
        }
        if (cap > (1u << 20)) {
            return {};
        }
        cap *= 2;
    }
}

constexpr int64_t kHandoverReadyTimeoutSeconds = 120;
constexpr int64_t kHandoverOutcomeTimeoutSeconds = kHandoverReadyTimeoutSeconds + 30;

// handOver (handover.go:333-376): the empty string is success, otherwise the
// error text handoverCommand prints as `handover CONTROL: ERR`.
std::string hand_over(const std::string &control, const std::vector<int> &pids, const std::string &target) {
    const std::string pid_path = control + ".pid";
    std::string raw;
    std::string read_error;
    if (auto read = read_file_go(pid_path)) {
        raw = *read;
    } else {
        read_error = read.error();
    }
    const AtoiResult parsed = go_atoi(ws::trim_space(raw));
    if (!read_error.empty() || !parsed.ok || !contains_pid(pids, static_cast<int>(parsed.value))) {
        std::string joined;
        if (!read_error.empty() && !parsed.ok) {
            joined = read_error + "\n" + parsed.error;
        } else if (!read_error.empty()) {
            joined = read_error;
        } else if (!parsed.ok) {
            joined = parsed.error;
        } else {
            joined = "<nil>";
        }
        return "daemon pids " + pids_value(pids) + " have not recorded a serving pid in " + pid_path + " (" + joined +
               "): this release of the running daemon has no handover; use install.sh --activate after one `systemctl "
               "restart` (which terminates its requests in flight), or restart";
    }
    int serving = static_cast<int>(parsed.value);
    for (int hop = 0;; ++hop) {
        const auto record = read_handover(control);
        if (!record || record->old_pid != serving || record->outcome != "handed over") {
            break;
        }
        if (hop > 16 || (!contains_pid(pids, record->new_pid) && !process_alive(record->new_pid))) {
            return "pid " + std::to_string(serving) + " handed over to pid " + std::to_string(record->new_pid) +
                   ", which no longer runs; nothing signalled";
        }
        write_stderr("handover " + control + ": pid " + std::to_string(serving) + " is draining (handed over to pid " +
                     std::to_string(record->new_pid) + "); asking pid " + std::to_string(record->new_pid) + "\n");
        serving = record->new_pid;
    }
    const std::string exe = readlink_path("/proc/" + std::to_string(serving) + "/exe");
    if (exe == target) {
        write_stderr("handover " + control + ": pid " + std::to_string(serving) + " already runs " + target +
                     "; nothing to do\n");
        return {};
    }
    const int64_t started = now_nanos();
    if (::kill(static_cast<pid_t>(serving), SIGUSR2) != 0) {
        return "signal pid " + std::to_string(serving) + ": " + ws::go_errno_text(errno);
    }
    const int64_t deadline = started + kHandoverOutcomeTimeoutSeconds * 1000000000LL;
    while (now_nanos() < deadline) {
        const auto record = read_handover(control);
        if (record && record->old_pid == serving) {
            int64_t recorded = 0;
            if (parse_rfc3339_nano(record->time, recorded) && recorded >= started) {
                if (record->outcome != "handed over") {
                    return "pid " + std::to_string(serving) + " keeps serving: " + record->outcome;
                }
                if (record->new_exe != target) {
                    return "pid " + std::to_string(serving) + " handed over to pid " +
                           std::to_string(record->new_pid) + " running " + record->new_exe + ", not " + target +
                           " (PREFIX/current changed meanwhile?); run the handover again";
                }
                write_stderr("handover " + control + ": pid " + std::to_string(serving) + " finishes its " +
                             std::to_string(record->in_flight) + " requests in flight, then exits; pid " +
                             std::to_string(record->new_pid) + " (" + record->new_exe + ") serving\n");
                return {};
            }
        }
        ::usleep(50000);
    }
    return "pid " + std::to_string(serving) + " recorded no outcome in " + control + ".handover within " +
           duration_seconds_text(kHandoverOutcomeTimeoutSeconds);
}

int handover_command(int argc, char **argv) {
    const std::string invocation = ws::control::new_request_id();
    std::string request = ws::sysx::get_env(ws::control::kRequestEnv);
    const bool daemon_request = !request.empty();
    if (!daemon_request) {
        request = invocation;
    }
    if (daemon_request && ws::sysx::get_env(ws::control::kRequestNestedEnv).empty()) {
        ::setenv(std::string(ws::control::kRequestNestedEnv).c_str(), "1", 1);
        if (ws::sysx::get_env(ws::control::kRequestQuietEnv).empty()) {
            write_stderr("workspaced: request " + request + " (explain: workspaced explain " + request + ")\n");
        }
    }
    const HandoverIdentity identity{request, invocation, ws::sysx::get_pid()};
    std::vector<std::string> args;
    for (int i = 2; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    if (args.size() != 1 || args[0].empty() || args[0].front() != '/') {
        handover_log_error(identity,
                           "usage: workspaced handover PREFIX (absolute; the daemons run PREFIX/current/workspaced)", 2);
        return 2;
    }
    const std::string prefix = ws::clean_path(args[0]);
    const std::string entry = ws::join_path(ws::join_path(prefix, "current"), "workspaced");
    auto resolved = eval_symlinks_go(entry);
    if (!resolved) {
        handover_log_error(identity, "handover: " + entry + ": " + resolved.error(), 1);
        return 1;
    }
    const std::string target = *resolved;

    // os.ReadDir("/proc") is sorted by entry name; every daemon started as
    // ENTRY with "daemon" as its second word is grouped by its config's
    // Control socket.
    std::vector<std::string> proc_names;
    if (DIR *dir = ::opendir("/proc")) {
        while (dirent *entry_dir = ::readdir(dir)) {
            const std::string name = entry_dir->d_name;
            if (name == "." || name == "..") {
                continue;
            }
            proc_names.push_back(name);
        }
        ::closedir(dir);
    }
    std::sort(proc_names.begin(), proc_names.end());
    std::map<std::string, std::vector<int>> daemons;
    for (const std::string &name : proc_names) {
        const AtoiResult pid_parsed = go_atoi(name);
        if (!pid_parsed.ok) {
            continue;
        }
        const int pid = static_cast<int>(pid_parsed.value);
        auto raw = read_file_go("/proc/" + name + "/cmdline");
        if (!raw) {
            continue;
        }
        const std::vector<std::string> words = cmdline_argv(*raw);
        if (words.size() < 2 || words[0] != entry || words[1] != "daemon") {
            continue;
        }
        std::string config;
        for (std::size_t i = 2; i < words.size(); ++i) {
            const std::string &word = words[i];
            if ((word == "-config" || word == "--config") && i + 1 < words.size()) {
                config = words[i + 1];
            } else if (!word.empty() && word.front() == '-') {
                std::size_t at = 0;
                while (at < word.size() && word[at] == '-') {
                    ++at;
                }
                const std::string_view rest(word.data() + at, word.size() - at);
                if (rest.starts_with("config=")) {
                    config = std::string(rest.substr(7));
                }
            }
        }
        if (config.empty()) {
            config = process_env(pid, "BUILD_SNAPSHOTTER_CONFIG");
        }
        auto cfg = ws::load_control_config(config);
        if (!cfg) {
            write_stderr("handover: daemon pid " + std::to_string(pid) + ": config " + ws::go_quote(config) + ": " +
                         cfg.error() + "; not signalled\n");
            daemons["?"].push_back(pid);
            continue;
        }
        daemons[cfg->control].push_back(pid);
    }
    if (daemons.empty()) {
        write_stderr("handover: no daemon runs " + entry + "; nothing handed over (the next start runs " + target +
                     ")\n");
        return 0;
    }
    bool failed = false;
    for (const auto &[control, pids] : daemons) {
        if (control == "?") {
            failed = true;
            continue;
        }
        const std::string error = hand_over(control, pids, target);
        if (!error.empty()) {
            write_stderr("handover " + control + ": " + error + "\n");
            failed = true;
        }
    }
    return failed ? 1 : 0;
}

} // namespace

int main(int argc, char **argv) {
    // daemon.go installs its SIGTERM/SIGINT context before parsing and
    // loading. The control server owns the eventual self-pipe handler, but
    // blocking both signals here closes the exec-to-serve race: serve() can
    // install its handler and consume a pending stop rather than dying first.
    sigset_t start_signals {};
    sigemptyset(&start_signals);
    sigaddset(&start_signals, SIGTERM);
    sigaddset(&start_signals, SIGINT);
    // --control is a flag, not necessarily argv[1]: daemon.go creates the
    // cancellation context before parsing every daemon invocation shape.
    for (int i = 1; i < argc; ++i) {
        if (std::string_view(argv[i]) == "--control") {
            ::sigprocmask(SIG_BLOCK, &start_signals, nullptr);
            break;
        }
    }
    if (argc >= 2) {
        const std::string mode = argv[1];
        if (mode == "-version" || mode == "--version" || mode == "version") {
            std::printf("workspaced commit=%s built=%s state_format=%d testhooks=%s\n",
                        ws::release_id(WS_RELEASE_COMMIT, WS_RELEASE_DIRTY != 0).c_str(), WS_RELEASE_DATE,
                        ws::kStateFormatVersion, ws::testhooks_built() ? "on" : "off");
            return 0;
        }
        if (mode == "handover") {
            // Go main.go:288-290 dispatches handover with its own arguments.
            // Without a PREFIX the usage record carries the marker checkRelease
            // (handover.go:441-445) probes.
            return handover_command(argc, argv);
        }
        if (mode == "serve") {
            // Main's FlagSet parses serve before loading config, logging and
            // the shared state-format gate. No serve-specific hand parser.
            std::string config_path;
            bool help = false;
            std::string flag_error;
            std::vector<std::string> positional;
            for (int i = 2; i < argc; ++i) {
                const std::string arg = argv[i];
                if (arg == "-h" || arg == "-help" || arg == "--help") {
                    help = true;
                    break;
                }
                if (arg == "-config" || arg == "--config") {
                    if (i + 1 >= argc) {
                        flag_error = "flag needs an argument: -config";
                        break;
                    }
                    config_path = argv[++i];
                    continue;
                }
                if (arg.starts_with("-config=") || arg.starts_with("--config=")) {
                    config_path = arg.substr(arg.find('=') + 1);
                    continue;
                }
                if (arg.size() > 1 && arg[0] == '-') {
                    flag_error = "flag provided but not defined: " + arg;
                    break;
                }
                positional.push_back(arg);
            }
            const std::string usage = "Usage of serve:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n";
            if (help) {
                std::fputs(usage.c_str(), stderr);
                return 0;
            }
            if (!flag_error.empty()) {
                std::fputs((flag_error + "\n" + usage).c_str(), stderr);
                std::fputs(ws::slog_text_line(flag_error, {{"component", "workspaced"}, {"exit", "2"}}).c_str(), stderr);
                return 2;
            }
            auto cfg = ws::commands::load_serving_config(config_path);
            if (!cfg || !cfg->error.empty()) {
                std::fputs(ws::commands::config_refusal_text(cfg ? cfg->error : cfg.error()).c_str(), stderr);
                return 1;
            }
            // dispatch: service commands apply UMask=0027 before listener bind.
            ::umask(0027);
            ws::Layout layout;
            layout.state = cfg->state;
            ws::LogConfig logging;
            logging.config_path = cfg->path;
            logging.config_json = cfg->config_json;
            logging.log_file = cfg->log_file;
            logging.state_dir = cfg->state;
            auto audit = ws::AuditSession::open(logging, "serve");
            if (!audit) {
                std::fprintf(stderr, "serve: setup logging: %s\n", audit.error().to_string().c_str());
                return 1;
            }
            auto report = [&](ws::Level level, const std::string &message, int code) {
                const auto &id = (*audit)->identity();
                std::fputs(ws::slog_text_line(message,
                                               {{"component", id.component}, {"op", id.op}, {"request", id.request},
                                                {"invocation", id.invocation}, {"pid", std::to_string(id.pid)},
                                                {"exit", std::to_string(code)}},
                                               level == ws::Level::Error ? "ERROR" : "WARN")
                               .c_str(),
                           stderr);
                (*audit)->record(level, message, {ws::Attr::integer("exit", code)});
                (*audit)->flush();
            };
            auto format = ws::read_state_format(layout);
            if (!format || *format > ws::kStateFormatVersion) {
                const std::string error = format ? "state format " + std::to_string(*format) +
                                                       " is not supported by this release (" + ws::release_id(WS_RELEASE_COMMIT, WS_RELEASE_DIRTY != 0) +
                                                       " reads format " + std::to_string(ws::kStateFormatVersion) +
                                                       " and migrates older ones at the daemon's start): activate a release that supports format " +
                                                       std::to_string(*format) :
                                                    format.error();
                const int code = format ? 75 : 1;
                report(ws::Level::Error, error, code);
                return code;
            }
            if (!positional.empty()) {
                report(ws::Level::Error, "serve takes no positional arguments", 2);
                return 2;
            }
            // AuditSession::open fills state/.reserve before serveOn accepts.
            serve_stopped = 0;
            ::signal(SIGPIPE, SIG_IGN);
            ::signal(SIGTERM, stop_serve);
            ::signal(SIGINT, stop_serve);
            const auto log = [&](ws::Level level, std::string_view message,
                                 const std::vector<std::pair<std::string, std::string>> &attrs) {
                const auto &id = (*audit)->identity();
                std::vector<std::pair<std::string, std::string>> text{{"component", id.component}, {"op", id.op},
                                                                        {"request", id.request}, {"invocation", id.invocation},
                                                                        {"pid", std::to_string(id.pid)}};
                text.insert(text.end(), attrs.begin(), attrs.end());
                std::fputs(ws::slog_text_line(message, text,
                                               level == ws::Level::Warn ? "WARN" : "INFO").c_str(), stderr);
                std::vector<ws::Attr> record;
                record.reserve(attrs.size());
                for (const auto &attr : attrs) {
                    if (attr.first == "pid" || attr.first == "seconds") {
                        record.push_back(ws::Attr::integer(attr.first, std::stoll(attr.second)));
                    } else {
                        record.push_back(ws::Attr::str(attr.first, attr.second));
                    }
                }
                (*audit)->record(level, message, std::move(record));
                (*audit)->flush();
            };
            auto served = ws::serve_plugin(
                cfg->root, cfg->socket, cfg->path, [] { return serve_stopped != 0; },
                [&](ws::SnapshotStore &) {
                    ws::commands::fill_reserve(*cfg);
                    auto maintenance = std::make_shared<ws::StoreMaintenance>(*cfg, log);
                    maintenance->start([] { return serve_stopped != 0; });
                    return [maintenance] { maintenance->stop(); };
                }, log);
            if (!served) {
                report(ws::Level::Error, served.error(), 1);
                return 1;
            }
            return 0;
        }
        if (mode == "--request-stub" || mode == "--request-stub-hold") {
            return ws::control::stub_main(argc, argv);
        }
        if (mode == "audit-append") {
            return ws::audit_append_main();
        }
        if (mode == "fs-read") {
            return ws::fsread::main();
        }
        if (mode == "mount-worker") {
            return ws::mount_worker_main(argc - 2, argv + 2);
        }
        if (mode == "mount-worker-wait") {
            return ws::mount_worker_wait(argc - 1, argv + 1);
        }
        if (mode == "fork-mount-helper") {
            return ws::fork_mount_helper(argc - 1, argv + 1);
        }
        if (mode == "request-supervisor") {
            return ws::supervisor::supervise_request(argc - 1, argv + 1);
        }
        if (mode == "folder-mount" || mode == "folder-job") {
            std::vector<std::string> args;
            for (int i = 2; i < argc; ++i) {
                args.emplace_back(argv[i]);
            }
            return ws::commands::run_folder_unit(mode, args, argv[0]);
        }
        if (mode == "build-exec-gate") {
            return ws::build_exec_gate_main(argc - 1, argv + 1);
        }
        const bool daemon_request = std::getenv("BUILD_SNAPSHOTTER_REQUEST") != nullptr;
        if (ws::commands::domain_command(mode) || mode == "folder" ||
            (mode == "project" && daemon_request) || ws::request::handles(mode)) {
            return ws::commands::dispatch_main(argc, argv);
        }
        // main.go's dispatch of the operator commands. Each word after the
        // command belongs to that command's flag set; journal-points and init
        // are dispatched before any flag set (main.go:264, :286).
        std::vector<std::string> args;
        for (int i = 2; i < argc; ++i) {
            args.emplace_back(argv[i]);
        }
        if (mode == "agent") {
            return ws::agent::main(argc - 1, argv + 1);
        }
        if (mode == "check-quota-mount") {
            return ws::check_quota_mount_main(args);
        }
        if (mode == "pause" || mode == "resume" || mode == "generation" || mode == "project" ||
            mode == "check-state" || mode == "journal-points" || mode == "init" ||
            (mode != "daemon" && !mode.starts_with('-'))) {
            // Go main's FlagSet default prints Main's usage for an unknown
            // command before it can be mistaken for a control-server option.
            // daemon is not one of them: main.go:441 runs it through daemon(),
            // which the control server below serves (main.go:304 admits it in
            // the FlagSet switch), and a Go handover execs the successor with
            // the predecessor's own argv, `daemon -config FILE`.
            return ws::commands::dispatch_main(argc, argv);
        }
    }
    ws::control::ServerOptions options;
    options.stub_path = argc > 0 ? argv[0] : "";
    for (int i = 0; i < argc; ++i) {
        options.argv.emplace_back(argv[i] == nullptr ? "" : argv[i]);
    }
    const bool daemon = argc >= 2 && std::string(argv[1]) == "daemon";
    int option_start = daemon ? 2 : 1;
    std::string daemon_config;
    if (daemon) {
        // main.go's serviceUmask for daemon (main.go:249-255), before anything
        // the daemon creates.
        (void)::umask(0027);
        for (int i = option_start; i < argc; ++i) {
            const std::string arg = argv[i];
            if ((arg == "-config" || arg == "--config") && i + 1 < argc) {
                daemon_config = argv[++i];
            } else if (arg.starts_with("-config=") || arg.starts_with("--config=")) {
                daemon_config = arg.substr(arg.find('=') + 1);
            }
        }
        auto cfg = ws::commands::load_serving_config(daemon_config);
        if (!cfg || !cfg->error.empty()) {
            std::fputs(ws::commands::config_refusal_text(cfg ? cfg->error : cfg.error()).c_str(), stderr);
            return 1;
        }
        options.socket_path = cfg->control;
        options.config_path = daemon_config;
        // Go's daemon serves from the loaded config: its audit log, state
        // directory and timeouts are the document's (daemon.go setupLogging,
        // runRequest).
        options.log_file = cfg->log_file;
        options.state_dir = cfg->state;
        options.request_timeout_seconds = static_cast<int>(cfg->request_timeout_seconds);
        options.cleanup_timeout_seconds = cfg->cleanup_timeout_seconds;
        // Go's config.go:183-194: max_clients_per_uid defaults to
        // min(64, max_clients) and is capped at max_clients; read_only_clients
        // defaults to 16. All three are read from the document, not the
        // CLI/test defaults of ServerOptions.
        const int max_clients = cfg->max_clients > 0 ? static_cast<int>(cfg->max_clients) : 1;
        options.max_clients = max_clients;
        const int per_uid = cfg->max_clients_per_uid > 0 ? static_cast<int>(cfg->max_clients_per_uid) : 64;
        options.max_clients_per_uid = per_uid < max_clients ? per_uid : max_clients;
        options.read_only_clients =
            cfg->read_only_clients > 0 ? static_cast<int>(cfg->read_only_clients) : 16;
        return ws::control::serve(options);
    }
    for (int i = option_start; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--control") {
            options.socket_path = need(i, argc, argv, "--control");
        } else if (arg == "--ready") {
            options.ready_path = need(i, argc, argv, "--ready");
        } else if (arg == "--request-timeout-seconds") {
            options.request_timeout_seconds = std::atoi(need(i, argc, argv, "--request-timeout-seconds").c_str());
        } else if (arg == "--max-clients") {
            options.max_clients = std::atoi(need(i, argc, argv, "--max-clients").c_str());
        } else if (arg == "--max-clients-per-uid") {
            options.max_clients_per_uid = std::atoi(need(i, argc, argv, "--max-clients-per-uid").c_str());
        } else if (arg == "--read-only-clients") {
            options.read_only_clients = std::atoi(need(i, argc, argv, "--read-only-clients").c_str());
        } else if (arg == "--cleanup-timeout-seconds") {
            options.cleanup_timeout_seconds = std::atoi(need(i, argc, argv, "--cleanup-timeout-seconds").c_str());
        } else if (arg == "--stub") {
            options.stub_path = need(i, argc, argv, "--stub");
        } else if (arg == "--log-file") {
            options.log_file = need(i, argc, argv, "--log-file");
        } else if (arg == "--state-dir") {
            options.state_dir = need(i, argc, argv, "--state-dir");
        } else if (arg == "--request-audit-record") {
            options.request_audit_record = need(i, argc, argv, "--request-audit-record");
        } else if (arg == "--request-id") {
            options.request_id = need(i, argc, argv, "--request-id");
        } else if (arg == "--stub-hold") {
            options.stub_hold = true;
        } else if (arg == "--config") {
            options.config_path = need(i, argc, argv, "--config");
        } else {
            std::fprintf(stderr, "control: unknown argument %s\n", arg.c_str());
            return 2;
        }
    }
    if (options.socket_path.empty()) {
        std::fprintf(stderr, "control: --control PATH is required\n");
        return 2;
    }
    if (options.config_path.empty()) {
        std::fprintf(stderr, "control: --config FILE is required\n");
        return 2;
    }
    return ws::control::serve(options);
}

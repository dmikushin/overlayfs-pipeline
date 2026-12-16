// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/runtime_state.hpp"

#include <sys/stat.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <string>
#include <utility>

#include "core/json_go.hpp"
#include "core/audit.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

struct Fail {
    int errno_value = 0;
    std::string text;
    template <typename T>
    operator std::expected<T, IoError>() const {
        return std::unexpected(IoError{errno_value, text});
    }
};

Fail fail(int errno_value, std::string text = {}) { return Fail{errno_value, std::move(text)}; }

// Go's filepath.Join for a joined state dir and the relative "runtime/<name>.json":
// a trailing slash on the state dir is not doubled.
std::string join_path(std::string_view dir, std::string_view name) {
    if (dir.empty()) {
        return std::string(name);
    }
    std::string out(dir);
    if (out.back() != '/') {
        out.push_back('/');
    }
    out.append(name);
    return out;
}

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

// Go's os.MkdirAll(dir, 0700): the mode is applied before umask, so this is
// mkdir(2) with 0700, not create_dir_all (which uses 0777). An existing
// directory is success; an existing non-directory is ENOTDIR.
std::expected<void, IoError> mkdir_all_0700(const std::string &path) {
    if (path.empty() || path == ".") {
        return {};
    }
    for (std::size_t i = 1; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != '/') {
            continue;
        }
        if (i == 1 && path[0] == '/') {
            continue;
        }
        const std::string prefix = path.substr(0, i);
        if (prefix.empty()) {
            continue;
        }
        if (::mkdir(prefix.c_str(), 0700) == 0) {
            continue;
        }
        if (errno != EEXIST) {
            return fail(errno);
        }
        auto st = ovl::sys::stdfs::metadata(prefix);
        if (!st) {
            return fail(st.error());
        }
        if (!S_ISDIR(st->st_mode)) {
            return fail(ENOTDIR);
        }
    }
    return {};
}

} // namespace

std::string runtime_state_path(const Layout &layout, std::string_view name) {
    return join_path(join_path(layout.state, "runtime"), std::string(name) + ".json");
}

std::expected<RuntimeState, IoError> read_runtime_state(const Layout &layout, std::string_view name) {
    const std::string path = runtime_state_path(layout, name);
    // os.ReadFile: bytes, not UTF-8 text; a record with a non-UTF-8 detail is
    // still a record.
    auto data = ovl::sys::stdfs::read(path);
    if (!data) {
        if (data.error() == ENOENT) {
            return RuntimeState{};
        }
        return fail(data.error());
    }
    auto parsed = ws::json::parse(std::string_view(reinterpret_cast<const char *>(data->data()), data->size()));
    if (!parsed || !parsed->is_object()) {
        // showRuntime ignores a file json.Unmarshal rejects (storeloss.go:629)
        // and starts a new series; the reader reports the same empty record.
        return RuntimeState{};
    }
    RuntimeState out;
    if (const ws::json::Value *v = parsed->field("state"); v != nullptr && v->kind() == ws::json::Value::Kind::String) {
        out.state = v->str();
    }
    if (const ws::json::Value *v = parsed->field("detail");
        v != nullptr && v->kind() == ws::json::Value::Kind::String) {
        out.detail = v->str();
    }
    if (const ws::json::Value *v = parsed->field("time"); v != nullptr && v->kind() == ws::json::Value::Kind::String) {
        out.time = v->str();
    }
    return out;
}

std::expected<RuntimeState, IoError> show_runtime(const Layout &layout, std::string_view name,
                                                  std::string_view state, std::string_view detail,
                                                  std::chrono::system_clock::time_point now) {
    return show_runtime(layout, name, state, detail, now, read_runtime_state(layout, name));
}

std::expected<RuntimeState, IoError> show_runtime(const Layout &layout, std::string_view name,
                                                  std::string_view state, std::string_view detail,
                                                  std::chrono::system_clock::time_point now,
                                                  const std::expected<RuntimeState, IoError> &old) {
    const std::string path = runtime_state_path(layout, name);
    if (auto made = mkdir_all_0700(directory_of(path)); !made) {
        return std::unexpected(made.error());
    }
    const int64_t nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    RuntimeState rec;
    rec.state = std::string(state);
    rec.detail = std::string(detail);
    rec.time = utc_rfc3339_seconds(static_cast<int64_t>(nanos / 1000000000LL),
                                   static_cast<int32_t>(nanos % 1000000000LL));
    if (old && old->state == rec.state && !old->time.empty()) {
        rec.time = old->time;
    }
    // showRuntime marshals map[string]string, so encoding/json sorts the keys:
    // detail, state, time.
    ws::json::Value body = ws::json::Value::object({
        {"detail", ws::json::Value::string(rec.detail)},
        {"state", ws::json::Value::string(rec.state)},
        {"time", ws::json::Value::string(rec.time)},
    });
    std::string bytes = body.dump();
    bytes.push_back('\n');
    if (auto wrote = atomic_write(path, bytes); !wrote) {
        return std::unexpected(wrote.error());
    }
    return rec;
}

namespace {

struct Civil {
    int64_t year = 0;
    unsigned month = 1;
    unsigned day = 1;
    int hour = 0;
    int minute = 0;
    int second = 0;
};

/// The UTC civil fields of a Unix instant (Howard Hinnant's algorithm).
Civil civil_of_unix(int64_t unix_sec) {
    int64_t z = unix_sec / 86400;
    int64_t sod = unix_sec % 86400;
    if (sod < 0) {
        sod += 86400;
        --z;
    }
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += (m <= 2);
    Civil c;
    c.year = y;
    c.month = m;
    c.day = d;
    c.hour = static_cast<int>(sod / 3600);
    c.minute = static_cast<int>((sod % 3600) / 60);
    c.second = static_cast<int>(sod % 60);
    return c;
}

} // namespace

std::string utc_rfc3339_seconds(int64_t unix_sec, int32_t nanosecond) {
    // RFC3339 has no fractional-second element, so Format drops the fraction
    // (time.go format: when the layout lacks a fractional element, nothing is
    // printed after the seconds). NANOSECOND is therefore unused: it is an
    // argument so the writer cannot silently switch to RFC3339Nano.
    (void)nanosecond;
    const Civil c = civil_of_unix(unix_sec);
    // 64, not 32: a year near 10^9 fills 29 bytes and -Wformat-truncation
    // refuses a buffer sized for only the 20 a real clock needs.
    char buf[64];
    std::snprintf(buf, sizeof buf, "%04d-%02u-%02uT%02d:%02d:%02dZ", static_cast<int>(c.year), c.month, c.day,
                  c.hour, c.minute, c.second);
    return buf;
}

std::string rfc3339_nano_at(int64_t unix_sec, int32_t nanosecond, int32_t offset_seconds) {
    int32_t nanos = nanosecond;
    if (nanos < 0) {
        nanos = 0;
    } else if (nanos > 999999999) {
        nanos = 999999999;
    }
    const Civil c = civil_of_unix(unix_sec + offset_seconds);
    return format_rfc3339_nano(static_cast<int>(c.year), static_cast<int>(c.month), static_cast<int>(c.day), c.hour,
                               c.minute, c.second, nanos, offset_seconds);
}

std::string rfc3339_millis_at(int64_t unix_sec, int32_t nanosecond, int32_t offset_seconds) {
    int32_t nanos = nanosecond;
    if (nanos < 0) {
        nanos = 0;
    } else if (nanos > 999999999) {
        nanos = 999999999;
    }
    const Civil c = civil_of_unix(unix_sec + offset_seconds);
    char buffer[64];
    const int millis = nanos / 1000000;
    const int written = std::snprintf(buffer, sizeof buffer, "%04d-%02u-%02uT%02d:%02d:%02d.%03d",
                                      static_cast<int>(c.year), c.month, c.day, c.hour, c.minute, c.second, millis);
    std::string out(buffer, written > 0 ? static_cast<std::size_t>(written) : 0u);
    if (offset_seconds == 0) {
        out.push_back('Z');
    } else {
        const int offset = offset_seconds;
        const char sign = offset < 0 ? '-' : '+';
        const int magnitude = offset < 0 ? -offset : offset;
        char zone[16];
        std::snprintf(zone, sizeof zone, "%c%02d:%02d", sign, magnitude / 3600, (magnitude % 3600) / 60);
        out += zone;
    }
    return out;
}

} // namespace ws

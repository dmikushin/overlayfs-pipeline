// SPDX-License-Identifier: GPL-2.0-or-later
//
// persistRestore, loadRestores and readRestoreShadow's record check
// (folder_restore_state.hpp states which Go lines each one is).

#include "core/folder_restore_state.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <string>

#include "core/json_go.hpp"
#include "core/audit.hpp"
#include "core/path_util.hpp"
#include "core/runtime_state.hpp"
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

Fail wrap(const IoError &err, std::string prefix) {
    std::string text = std::move(prefix);
    text.append(err.to_string());
    return fail(err.errno_value, std::move(text));
}

// The JSON type word of Go's UnmarshalTypeError ("json: cannot unmarshal <T> ...").
std::string json_kind_name(const json::Value &v) {
    switch (v.kind()) {
    case json::Value::Kind::Null:
        return "null";
    case json::Value::Kind::Bool:
        return "bool";
    case json::Value::Kind::Int:
        return "number";
    case json::Value::Kind::String:
        return "string";
    case json::Value::Kind::Array:
        return "array";
    case json::Value::Kind::Object:
        return "object";
    }
    return "value";
}

// A Go string field of a struct json.Unmarshal would refuse: absent and null
// are the zero value, a string is its value, and any other type fails the
// whole Unmarshal with Go's UnmarshalTypeError text (measured: string_field
// used to keep the zero value there, which Go never does).
std::expected<std::string, std::string> strict_string_field(const json::Value &obj, std::string_view key,
                                                            std::string_view go_type) {
    const json::Value *v = obj.field(key);
    if (v == nullptr || v->is_null()) {
        return std::string();
    }
    if (v->kind() != json::Value::Kind::String) {
        return std::unexpected("json: cannot unmarshal " + json_kind_name(*v) + " into Go struct field " +
                               std::string(key) + " of type " + std::string(go_type));
    }
    return v->str();
}

// A Go int field of a struct json.Unmarshal would refuse: absent and null are
// zero, an integer is its value, a fraction, a magnitude past int64 or any
// other type fails the Unmarshal with Go's text (measured: Go's core
// UnmarshalTypeError reads "json: cannot unmarshal number 2.5 into Go struct
// field restoreRecord.attempts of type int").
std::expected<int64_t, std::string> strict_int_field(const json::Value &obj, std::string_view key,
                                                     std::string_view go_type) {
    const json::Value *v = obj.field(key);
    if (v == nullptr || v->is_null()) {
        return int64_t{0};
    }
    if (v->kind() != json::Value::Kind::Int) {
        return std::unexpected("json: cannot unmarshal " + json_kind_name(*v) + " into Go struct field " +
                               std::string(key) + " of type " + std::string(go_type));
    }
    const std::string &digits = v->number_text();
    const std::size_t begin = (digits.starts_with('-') ? 1 : 0);
    if (digits.find('.') != std::string::npos || digits.find('e') != std::string::npos ||
        digits.find('E') != std::string::npos) {
        return std::unexpected("json: cannot unmarshal number " + digits + " into Go struct field " +
                               std::string(key) + " of type " + std::string(go_type));
    }
    std::size_t i = begin;
    int64_t magnitude = 0;
    bool overflow = false;
    for (; i < digits.size(); ++i) {
        if (overflow) {
            continue;
        }
        const int d = digits[i] - '0';
        if (magnitude > (INT64_MAX - d) / 10) {
            overflow = true;
            continue;
        }
        magnitude = magnitude * 10 + d;
    }
    if (overflow || (begin == 1 && magnitude > INT64_MAX)) {
        return std::unexpected("json: cannot unmarshal number " + digits + " into Go struct field " +
                               std::string(key) + " of type " + std::string(go_type));
    }
    return begin == 1 ? -magnitude : magnitude;
}

// A Go string field read without Go's type check. Only for the shadow
// record's plan fields, whose wrong type Go's Unmarshal would also refuse;
// reading them leniently differs from Go and is stated in the header.
std::string string_field(const json::Value &obj, std::string_view key) {
    if (const json::Value *v = obj.field(key); v != nullptr && v->kind() == json::Value::Kind::String) {
        return v->str();
    }
    return {};
}

// strings.Fields's whitespace: Go's unicode.IsSpace for the ASCII subset a
// commit header carries.
bool go_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }

std::string first_line(const std::string &text) {
    const std::size_t nl = text.find('\n');
    return nl == std::string::npos ? text : text.substr(0, nl);
}

std::string second_word(const std::string &line) {
    std::size_t at = 0;
    int word = 0;
    while (at < line.size()) {
        while (at < line.size() && go_space(line[at])) {
            ++at;
        }
        const std::size_t start = at;
        while (at < line.size() && !go_space(line[at])) {
            ++at;
        }
        if (at > start && ++word == 2) {
            return line.substr(start, at - start);
        }
    }
    return {};
}

// Go's time.Date day check for MONTH of YEAR: a day the month does not have is
// refused ("day out of range", measured with 2026-02-30).
long long days_in_month(long long year, long long month) {
    static constexpr int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
    return (month == 2 && leap) ? 29 : kDays[month - 1];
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

} // namespace

std::string restore_state_path(const Layout &layout, std::string_view name) {
    return join_path(join_path(layout.state, "restore"), std::string(name) + ".json");
}

std::string restore_time_rfc3339(int64_t unix_sec, int32_t nanos, int32_t offset_seconds) {
    return rfc3339_nano_at(unix_sec, nanos, offset_seconds);
}

std::expected<std::pair<int64_t, int32_t>, std::string> parse_restore_time(std::string_view text,
                                                                           int32_t *offset_out) {
    // time.Parse(time.RFC3339, ...) of "2006-01-02T15:04:05[.fraction](Z|+hh:mm)".
    auto num = [&](std::size_t at, std::size_t n) -> long long {
        if (at + n > text.size()) {
            return -1;
        }
        long long v = 0;
        for (std::size_t i = at; i < at + n; ++i) {
            if (text[i] < '0' || text[i] > '9') {
                return -1;
            }
            v = v * 10 + (text[i] - '0');
        }
        return v;
    };
    const std::string quoted = R"(time ")" + std::string(text) + R"(": cannot parse it)";
    // The layout is letter-exact: a lowercase t or z is refused (Go:
    // `cannot parse "t10:00:00Z" as "T"`, measured 2026-12-13).
    if (text.size() < 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' ||
        text[13] != ':' || text[16] != ':') {
        return std::unexpected(quoted);
    }
    const long long y = num(0, 4), mo = num(5, 2), d = num(8, 2);
    const long long h = num(11, 2), mi = num(14, 2), se = num(17, 2);
    if (y < 0 || mo < 0 || d < 0 || h < 0 || mi < 0 || se < 0) {
        return std::unexpected(quoted);
    }
    // time.Date's own range checks, which time.Parse reports as
    // `time "<text>": <what> out of range` (measured: "day out of range",
    // "second out of range"). A leap second is not accepted: Go has no
    // leap-second clamp in time.Parse (the clamp is the old time2.Parse path).
    if (mo < 1 || mo > 12 || h > 23 || mi > 59 || se > 59) {
        return std::unexpected(R"(time ")" + std::string(text) + R"(": out of range)");
    }
    if (d < 1 || d > days_in_month(y, mo)) {
        return std::unexpected(R"(time ")" + std::string(text) + R"(": day out of range)");
    }
    std::size_t at = 19;
    long long nanos = 0;
    if (at < text.size() && (text[at] == '.' || text[at] == ',')) {
        ++at;
        const std::size_t begin = at;
        int scale = 0;
        while (at < text.size() && text[at] >= '0' && text[at] <= '9') {
            if (scale < 9) {
                nanos = nanos * 10 + (text[at] - '0');
                ++scale;
            }
            ++at;
        }
        if (at == begin) {
            return std::unexpected(quoted);
        }
        for (; scale < 9; ++scale) {
            nanos *= 10;
        }
    }
    long long offset = 0;
    if (at < text.size() && text[at] == 'Z') {
        ++at;
    } else if (at + 6 == text.size() && (text[at] == '+' || text[at] == '-') && text[at + 3] == ':') {
        const long long oh = num(at + 1, 2), om = num(at + 4, 2);
        if (oh < 0 || om < 0) {
            return std::unexpected(quoted);
        }
        // Measured on go1.27.1 time.Parse(RFC3339): minute checked first and
        // refused over 60, then hour refused over 24; +24:60 and +02:60 parse.
        if (om > 60) {
            return std::unexpected(R"(time ")" + std::string(text) + R"(": time zone offset minute out of range)");
        }
        if (oh > 24) {
            return std::unexpected(R"(time ")" + std::string(text) + R"(": time zone offset hour out of range)");
        }
        offset = (oh * 3600 + om * 60) * (text[at] == '-' ? -1 : 1);
        at += 6;
    } else {
        return std::unexpected(quoted);
    }
    if (at != text.size()) {
        return std::unexpected(quoted);
    }
    // Days from the civil date (Howard Hinnant's algorithm), as
    // utc_rfc3339_seconds inverts.
    long long yy = y;
    yy -= mo <= 2;
    const long long era = (yy >= 0 ? yy : yy - 399) / 400;
    const long long yoe = yy - era * 400;
    const long long doy = (153 * (mo > 2 ? mo - 3 : mo + 9) + 2) / 5 + d - 1;
    const long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const long long days = era * 146097 + doe - 719468;
    const long long utc = days * 86400 + h * 3600 + mi * 60 + se - offset;
    if (offset_out != nullptr) {
        *offset_out = static_cast<int32_t>(offset);
    }
    return std::pair<int64_t, int32_t>{utc, static_cast<int32_t>(nanos)};
}

std::string marshal_restore_record(const RestoreState &state) {
    // restoreRecord's field order (storeloss.go:504-509). failed is the only
    // omitempty field; attempts and next are always written.
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("since",
                        json::Value::string(restore_time_rfc3339(state.since, state.since_nanos, state.since_offset)));
    if (!state.failed.empty()) {
        fields.emplace_back("failed", json::Value::string(state.failed));
    }
    fields.emplace_back("attempts", json::Value::integer(state.attempts));
    fields.emplace_back("next", json::Value::string(restore_time_rfc3339(state.next, state.next_nanos, state.next_offset)));
    return json::Value::object(std::move(fields)).dump() + "\n";
}

std::expected<void, IoError> persist_restore(const Layout &layout, std::string_view name,
                                             const RestoreState *state) {
    const std::string name_text(name);
    const std::string path = restore_state_path(layout, name);
    std::expected<void, IoError> err = {};
    if (state == nullptr) {
        auto removed = ovl::sys::stdfs::remove_file(path);
        // Go returns os.Remove's error bare too (storeloss.go:517).
        if (!removed && removed.error() != ENOENT) {
            err = fail(removed.error());
        }
    } else if (auto made = mkdir_all_0700(directory_of(path)); !made) {
        // Go returns MkdirAll's error bare here (storeloss.go:520). The remove
        // above does the same; only the write names the record, as Go's does.
        err = made;
    } else if (auto wrote = atomic_write(path, marshal_restore_record(*state)); !wrote) {
        err = wrap(wrote.error(), "restore state " + name_text + ": write " + path + ": ");
    }
    if (!err) {
        note_from(kProgramName, "ERROR", "restore state not saved: a daemon restart would forget it project=" + name_text +
                          " path=" + path + " error=" + err.error().to_string());
    }
    return err;
}

LoadedRestores load_restores(const Layout &layout) {
    LoadedRestores out;
    const std::string dir = join_path(layout.state, "restore");
    auto entries = ovl::sys::stdfs::read_dir(dir);
    if (!entries) {
        if (entries.error() != ENOENT) {
            note_from(kProgramName, "ERROR", "restore state unreadable path=" + dir + " error=" +
                              ovl::sys::stdfs::io_error_text(entries.error()));
        }
        return out;
    }
    std::vector<ovl::sys::stdfs::DirEntry> files = std::move(*entries);
    std::sort(files.begin(), files.end(),
              [](const ovl::sys::stdfs::DirEntry &a, const ovl::sys::stdfs::DirEntry &b) { return a.name < b.name; });
    for (const auto &entry : files) {
        // strings.CutSuffix(e.Name(), ".json"): a directory named *.json is
        // read exactly as Go reads it, its ReadFile failing EISDIR.
        const std::string &file = entry.name;
        if (file.size() < 5 || file.compare(file.size() - 5, 5, ".json") != 0) {
            continue;
        }
        const std::string name = file.substr(0, file.size() - 5);
        auto data = ovl::sys::stdfs::read_to_string(entry.path);
        std::string parse_error;
        if (data) {
            auto value = json::parse(*data);
            if (value && value->is_object()) {
                // restoreRecord's fields, each read as Go's Unmarshal reads
                // it: a field of the wrong type (failed not a string, attempts
                // not an int, since/next not an RFC3339 string) fails the
                // WHOLE record, and loadRestores logs it and skips the entry
                // (measured 2026-12-13: "json: cannot unmarshal string into Go
                // struct field restoreRecord.attempts of type int"). null is
                // the zero value for every one of them. A JSON null time is
                // time.Time's MarshalJSON zero, 0001-01-01T00:00:00Z, which Go
                // writes for a zero time, so it is read as zero.
                RestoreState rec;
                std::string field_error;
                const json::Value &obj = *value;
                auto failed = strict_string_field(obj, "failed", "string");
                auto attempts = strict_int_field(obj, "attempts", "int");
                auto read_time = [&](const char *key, int64_t &into, int32_t &into_nanos, int32_t &into_offset) -> bool {
                    const json::Value *v = obj.field(key);
                    if (v == nullptr || v->is_null()) {
                        return true;
                    }
                    if (v->kind() != json::Value::Kind::String) {
                        field_error = "json: cannot unmarshal " + json_kind_name(*v) +
                                      " into Go struct field " + key + " of type time.Time";
                        return false;
                    }
                    auto parsed = parse_restore_time(v->str(), &into_offset);
                    if (!parsed) {
                        field_error = parsed.error();
                        return false;
                    }
                    into = parsed->first;
                    into_nanos = parsed->second;
                    return true;
                };
                if (!failed) {
                    field_error = failed.error();
                } else if (!attempts) {
                    field_error = attempts.error();
                } else if (!read_time("since", rec.since, rec.since_nanos, rec.since_offset) ||
                           !read_time("next", rec.next, rec.next_nanos, rec.next_offset)) {
                } else {
                    rec.failed = *failed;
                    rec.attempts = static_cast<int>(*attempts);
                    out.series.emplace_back(name, rec);
                    continue;
                }
                parse_error = field_error;
            } else {
                parse_error = value ? "json: not a JSON object" : "json: " + value.error();
            }
        } else {
            parse_error = "json: " + ovl::sys::stdfs::io_error_text(data.error());
        }
        note_from(kProgramName, "ERROR", "restore state unreadable; the series starts again project=" + name + " error=" + parse_error);
        out.unreadable.push_back(name);
    }
    return out;
}

std::string restore_no_modes_reason(std::string_view commit) {
    return "shadow " + std::string(commit) + ": its record names no modes";
}

namespace {

// Go's UnmarshalTypeError text for one element of the field shadowSnapshot.modes:
// "json: cannot unmarshal <type> into Go struct field shadowSnapshot.modes.<path>
// of type string". <type> is encoding/json's word for the value's first byte
// (decode.go: 'n' null, 't'/'f' bool, '"' string, number otherwise, '[' array,
// '{' object) — json_kind_name's words (measured 2026-12-13, go1.27.1).
std::expected<std::vector<std::pair<std::string, std::string>>, std::string> go_string_map(
    const json::Value &v, std::string_view field_path) {
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto &kv : v.object()) {
        if (kv.second.kind() == json::Value::Kind::String) {
            out.emplace_back(kv.first, kv.second.str());
            continue;
        }
        return std::unexpected("json: cannot unmarshal " + json_kind_name(kv.second) + " into Go struct field " +
                               std::string(field_path) + "." + kv.first + " of type string");
    }
    // encoding/json sorts a map's keys (mapEncoder.encode: slices.SortFunc).
    std::sort(out.begin(), out.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    return out;
}

} // namespace

std::expected<ShadowSnapshot, RestoreRefusal> read_shadow_snapshot(std::string_view commit_name,
                                                                   const std::string &body) {
    // No std::string_view body.substr(0, npos) here (it returns the whole
    // view): a find that fails is tested against npos explicitly.
    // strings.SplitN(body, "\n\n", 3): part 0 is git's header, part 1 the
    // subject line takeShadow writes, and part 2 the record after it.
    std::vector<std::string> parts;
    std::size_t pos = 0;
    while (parts.size() < 2) {
        const std::size_t nl = body.find("\n\n", pos);
        if (nl == std::string_view::npos) {
            break;
        }
        parts.emplace_back(body.substr(pos, nl - pos));
        pos = nl + 2;
    }
    parts.emplace_back(body.substr(pos));
    if (parts.size() < 3) {
        return std::unexpected(
            RestoreRefusal{"shadow " + std::string(commit_name) + ": its record does not parse"});
    }
    auto record = json::parse(parts[2]);
    if (!record || !record->is_object()) {
        return std::unexpected(RestoreRefusal{"shadow " + std::string(commit_name) +
                                              ": its record does not parse (" +
                                              (record ? std::string("not a JSON object") : record.error()) + ")"});
    }
    // Git's shadowSnapshot.WTree: strings.Fields(parts[0])[1], the second word
    // of the commit header's first line. An absent second word is "" (the one
    // caller never plans without it).
    const std::string tree = second_word(first_line(parts[0]));
    // Go's Unmarshal into map[string]string: absent and null leave nil
    // (refused), {} is an empty map (accepted), and any other type fails the
    // Unmarshal with "json: cannot unmarshal ... modes of type map[string]string".
    const json::Value *modes = record->field("modes");
    if (modes != nullptr && !modes->is_null() && !modes->is_object()) {
        return std::unexpected(RestoreRefusal{"shadow " + std::string(commit_name) +
                                              ": its record does not parse (json: cannot unmarshal " +
                                              json_kind_name(*modes) + " into Go struct field shadowSnapshot.modes "
                                              "of type map[string]string)"});
    }
    if (modes == nullptr || modes->is_null()) {
        return std::unexpected(RestoreRefusal{restore_no_modes_reason(commit_name)});
    }
    auto modes_map = go_string_map(*modes, "shadowSnapshot.modes");
    if (!modes_map) {
        return std::unexpected(RestoreRefusal{"shadow " + std::string(commit_name) +
                                              ": its record does not parse (" + modes_map.error() + ")"});
    }
    ShadowSnapshot snap;
    snap.commit = std::string(commit_name);
    snap.head = string_field(*record, "head");
    snap.base = string_field(*record, "base");
    snap.index_tree = string_field(*record, "index_tree");
    snap.taken = string_field(*record, "taken");
    snap.modes = std::move(*modes_map);
    snap.modes_present = true;
    snap.w_tree = tree;
    return snap;
}

} // namespace ws

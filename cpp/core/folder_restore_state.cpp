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

// A Go string field of an unmarshaled record: a JSON string is its value; any
// other type is left at the field's zero value (encoding/json's Unmarshal
// skips a mismatched type). Go's missing field is the zero value too.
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

std::string restore_time_rfc3339(int64_t unix_sec, int32_t nanos) {
    return utc_rfc3339_seconds(unix_sec, nanos);
}

std::expected<std::pair<int64_t, int32_t>, std::string> parse_restore_time(std::string_view text) {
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
    if (text.size() < 20 || text[4] != '-' || text[7] != '-' || (text[10] != 'T' && text[10] != 't') ||
        text[13] != ':' || text[16] != ':') {
        return std::unexpected(quoted);
    }
    const long long y = num(0, 4), mo = num(5, 2), d = num(8, 2);
    const long long h = num(11, 2), mi = num(14, 2), se = num(17, 2);
    if (y < 0 || mo < 0 || d < 0 || h < 0 || mi < 0 || se < 0) {
        return std::unexpected(quoted);
    }
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || se > 60) {
        return std::unexpected(R"(time ")" + std::string(text) + R"(": out of range)");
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
    if (at < text.size() && (text[at] == 'Z' || text[at] == 'z')) {
        ++at;
    } else if (at + 6 == text.size() && (text[at] == '+' || text[at] == '-') && text[at + 3] == ':') {
        const long long oh = num(at + 1, 2), om = num(at + 4, 2);
        if (oh < 0 || om < 0) {
            return std::unexpected(quoted);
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
    // utc_rfc3339_seconds inverts. Go reads second 60 as 59 (time.Parse's
    // leap-second clamp).
    long long yy = y;
    yy -= mo <= 2;
    const long long era = (yy >= 0 ? yy : yy - 399) / 400;
    const long long yoe = yy - era * 400;
    const long long doy = (153 * (mo > 2 ? mo - 3 : mo + 9) + 2) / 5 + d - 1;
    const long long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const long long days = era * 146097 + doe - 719468;
    const long long utc = days * 86400 + h * 3600 + mi * 60 + (se == 60 ? 59 : se) - offset;
    return std::pair<int64_t, int32_t>{utc, static_cast<int32_t>(nanos)};
}

std::string marshal_restore_record(const RestoreState &state) {
    // restoreRecord's field order (storeloss.go:504-509). failed is the only
    // omitempty field; attempts and next are always written.
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("since", json::Value::string(restore_time_rfc3339(state.since, state.since_nanos)));
    if (!state.failed.empty()) {
        fields.emplace_back("failed", json::Value::string(state.failed));
    }
    fields.emplace_back("attempts", json::Value::integer(state.attempts));
    fields.emplace_back("next", json::Value::string(restore_time_rfc3339(state.next, state.next_nanos)));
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
        note("ERROR", "restore state not saved: a daemon restart would forget it project=" + name_text +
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
            note("ERROR", "restore state unreadable path=" + dir + " error=" +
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
                // restoreRecord's fields. failed is Go's string: absent or a
                // wrong type is "". attempts and next are the file's values;
                // a wrong type keeps the zero value and the series still
                // resumes (Go's Unmarshal does not fail a struct on a type
                // mismatch it can skip).
                RestoreState rec;
                std::string time_error;
                const json::Value &obj = *value;
                rec.failed = string_field(obj, "failed");
                if (const json::Value *v = obj.field("attempts");
                    v != nullptr && v->kind() == json::Value::Kind::Int) {
                    rec.attempts = static_cast<int>(v->integer());
                }
                // since and next are Go's time.Time: Go's Unmarshal fails the
                // whole record on one it cannot parse, and loadRestores then
                // logs "restore state unreadable; the series starts again" and
                // skips the entry (measured: z_probe_restore_test.go). A JSON
                // null is time.Time's MarshalJSON zero, 0001-01-01T00:00:00Z,
                // which Go writes for a zero time, so it is accepted as zero.
                auto read_time = [&](const char *key, int64_t &into, int32_t &into_nanos) -> bool {
                    const json::Value *v = obj.field(key);
                    if (v == nullptr || v->kind() == json::Value::Kind::Null) {
                        return true;
                    }
                    if (v->kind() != json::Value::Kind::String) {
                        time_error = "json: cannot unmarshal " + json_kind_name(*v) +
                                     " into Go struct field restoreRecord." + key + " of type time.Time";
                        return false;
                    }
                    auto parsed = parse_restore_time(v->str());
                    if (!parsed) {
                        std::string key_title = key;
                        key_title[0] = static_cast<char>(std::toupper(key_title[0]));
                        time_error = "parsing time " + json::Value::string(v->str()).dump() +
                                     " as \"2006-01-02T15:04:05Z07:00\": cannot parse " +
                                     json::Value::string(v->str()).dump() + " as \"2006\"";
                        return false;
                    }
                    into = parsed->first;
                    into_nanos = parsed->second;
                    return true;
                };
                if (!read_time("since", rec.since, rec.since_nanos) ||
                    !read_time("next", rec.next, rec.next_nanos)) {
                    parse_error = time_error;
                } else {
                    out.series.emplace_back(name, rec);
                    continue;
                }
            }
            parse_error = value ? "restore record is not a JSON object" : value.error();
        } else {
            parse_error = ovl::sys::stdfs::io_error_text(data.error());
        }
        note("ERROR", "restore state unreadable; the series starts again project=" + name + " error=" + parse_error);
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

// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine/workspace.go saveWorkspaceRecord (163) through
// loadWorkspaceRecord (141), and of the path helpers they call. The bytes are
// json.dump(indent=1)'s: one space per level, a final newline, no HTML escaping
// (SetEscapeHTML(false), so <, > and & stand; U+2028 and U+2029 are escaped
// anyway, as encoding/json does).

#include "core/workspace_record.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/control_config.hpp"
#include "core/json_go.hpp"
#include "core/sysx.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

// Go's encoding/json error for a value whose JSON type does not fit the field.
// object is the root struct name encoding/json's UnmarshalTypeError.Struct
// carries, field the JSON-pointer path below it (each segment is the object
// key as the document spelled it), go_type the field's Go type, which fmt
// prints as invalid syntax inside the "%T" of a type value; Error() skips the
// "Go struct field ..." half when the last path segment is all digits. field
// is owned: the decoders replace it with the element path they build.
struct FieldType {
    std::string_view object; // "workspaceRecord"
    std::string field;       // "attachments.0.git" (or the key's own spelling)
    std::string_view go_type;
};

// The JSON names of the record, attachment and cache fields, as the Go struct
// tags declare them. Go's encoding/json over json/v2 (DefaultOptionsV1) matches
// a key against these exactly first, else with strings.EqualFold
// (MatchCaseInsensitiveNames with MatchCaseSensitiveDelimiter: the underscore
// of control_socket must be written as an underscore).
constexpr std::string_view kRecordFieldNames[] = {"name",        "uid",    "unit",           "native",
                                                  "attachments", "caches", "control_socket"};
constexpr std::string_view kAttachmentFieldNames[] = {"kind", "git", "target", "folder"};
constexpr std::string_view kCacheFieldNames[] = {"cache", "target", "socket"};

// One rune's fold used for field matching: ASCII letters fold to lower case;
// U+212A KELVIN SIGN folds to 'k' and U+017F LATIN SMALL LETTER LONG S to 's',
// the only non-ASCII runes whose unicode.SimpleFold set holds an ASCII letter
// (measured on Go 1.27).
unsigned fold_rune(unsigned r) {
    if (r >= 'A' && r <= 'Z') {
        return r + ('a' - 'A');
    }
    if (r == 0x212a) {
        return 'k';
    }
    if (r == 0x017f) {
        return 's';
    }
    return r;
}

// utf8.DecodeRune: one rune at AT, or U+FFFD of width 1 for a malformed byte.
void decode_utf8(std::string_view s, std::size_t at, unsigned &rune, std::size_t &width) {
    const auto lead = static_cast<unsigned char>(s[at]);
    if (lead < 0x80) {
        rune = lead;
        width = 1;
        return;
    }
    std::size_t need = 0;
    if ((lead & 0xe0) == 0xc0) {
        need = 2;
    } else if ((lead & 0xf0) == 0xe0) {
        need = 3;
    } else if ((lead & 0xf8) == 0xf0) {
        need = 4;
    }
    if (need == 0 || at + need > s.size()) {
        rune = 0xfffd;
        width = 1;
        return;
    }
    unsigned cp = lead & (need == 2 ? 0x1f : need == 3 ? 0x0f : 0x07);
    for (std::size_t k = 1; k < need; ++k) {
        const auto next = static_cast<unsigned char>(s[at + k]);
        if ((next & 0xc0) != 0x80) {
            rune = 0xfffd;
            width = 1;
            return;
        }
        cp = (cp << 6) | (next & 0x3f);
    }
    if ((need == 2 && cp < 0x80) || (need == 3 && cp < 0x800) || (need == 4 && cp < 0x10000) ||
        (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) {
        rune = 0xfffd;
        width = 1;
        return;
    }
    rune = cp;
    width = need;
}

// strings.EqualFold(KEY, NAME) for one of the ASCII field names here.
bool equal_fold(std::string_view key, std::string_view name) {
    std::size_t i = 0;
    std::size_t j = 0;
    while (i < key.size() && j < name.size()) {
        unsigned kr = 0;
        std::size_t width = 0;
        decode_utf8(key, i, kr, width);
        if (fold_rune(kr) != fold_rune(static_cast<unsigned char>(name[j]))) {
            return false;
        }
        i += width;
        ++j;
    }
    return i == key.size() && j == name.size();
}

// The field JSON name KEY selects: an exact match wins over a folded one.
template <std::size_t N>
std::string_view match_field(std::string_view key, const std::string_view (&names)[N]) {
    for (const std::string_view &name : names) {
        if (key == name) {
            return name;
        }
    }
    for (const std::string_view &name : names) {
        if (equal_fold(key, name)) {
            return name;
        }
    }
    return {};
}

struct Fail {
    int errno_value = 0;
    std::string text;
    template <typename T>
    operator std::expected<T, IoError>() const {
        return std::unexpected(IoError{errno_value, text});
    }
};

Fail fail(int errno_value, std::string text = {}) { return Fail{errno_value, std::move(text)}; }

std::string join_path(std::string_view base, std::string_view name) {
    std::string out(base);
    if (out.empty() || out.back() != '/') {
        out.push_back('/');
    }
    out.append(name);
    return out;
}

// Go's os.MkdirAll(dir, 0700), as store_loss.cpp holds it: create_dir_all is
// 0777 minus umask, which is not this mode.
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

// time.Since, in whole nanoseconds: the monotonic clock when the two share one,
// which st_mtim does not carry, so the wall clock is what is compared -- the
// same shape as Go's reading of modtime.
int64_t since_ns(int64_t sec, int64_t nsec) {
    using namespace std::chrono;
    const auto now = system_clock::now().time_since_epoch();
    const int64_t now_ns = duration_cast<nanoseconds>(now).count();
    return now_ns - (sec * 1000000000LL + nsec);
}

// The temporary atomic_write names: "." + base + "-" + 8 digits.
bool atomic_temp_name(std::string_view name) {
    const std::size_t dash = name.rfind('-');
    if (dash == std::string_view::npos || dash == 0 || dash == name.size() - 1) {
        return false;
    }
    for (std::size_t i = dash + 1; i < name.size(); ++i) {
        if (name[i] < '0' || name[i] > '9') {
            return false;
        }
    }
    return true;
}

bool has_suffix(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

// plain_json: encoding/json's string encoding with SetEscapeHTML(false), which
// saveWorkspaceRecord sets: the escapes of encode.go's appendString, but "<",
// ">", "&" stand as themselves. U+2028 and U+2029 do not: appendString escapes
// them "unconditionally", the HTML flag only decides about <, > and &, so Go
// writes \u2028 and \u2029 for them even here (measured on Go 1.27).
void plain_string(std::string &out, std::string_view s) {
    static constexpr char kHex[] = "0123456789abcdef";
    out.push_back('"');
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        const auto u = static_cast<unsigned char>(c);
        // U+2028 is E2 80 A8, U+2029 is E2 80 A9. Go escapes the decoded rune,
        // so these bytes only form one when the whole sequence is there.
        if (u == 0xe2 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80 &&
            (static_cast<unsigned char>(s[i + 2]) == 0xa8 || static_cast<unsigned char>(s[i + 2]) == 0xa9)) {
            out.append(s[i + 2] == '\xa8' ? "\\u2028" : "\\u2029");
            i += 2;
            continue;
        }
        switch (c) {
        case '"':
            out.append("\\\"");
            break;
        case '\\':
            out.append("\\\\");
            break;
        case '\b':
            out.append("\\b");
            break;
        case '\f':
            out.append("\\f");
            break;
        case '\n':
            out.append("\\n");
            break;
        case '\r':
            out.append("\\r");
            break;
        case '\t':
            out.append("\\t");
            break;
        default:
            if (u < 0x20) {
                out.append("\\u00");
                out.push_back(kHex[u >> 4]);
                out.push_back(kHex[u & 0xf]);
            } else {
                // Bytes of non-ASCII text pass through: encoding/json replaces
                // an invalid UTF-8 byte, which a field this port writes (all
                // read from files the engine wrote) does not hold.
                out.push_back(c);
            }
        }
    }
    out.push_back('"');
}

void newline_indent(std::string &out, int depth) {
    out.push_back('\n');
    out.append(static_cast<std::size_t>(depth), ' ');
}

void key(std::string &out, int depth, std::string_view name) {
    newline_indent(out, depth);
    plain_string(out, name);
    out.append(": ");
}

void dump_attachment(std::string &out, const WorkspaceAttachment &a) {
    out.push_back('{');
    if (!a.kind.empty()) {
        key(out, 3, "kind");
        plain_string(out, a.kind);
        out.push_back(',');
    }
    key(out, 3, "git");
    plain_string(out, a.git);
    out.push_back(',');
    key(out, 3, "target");
    plain_string(out, a.target);
    out.push_back(',');
    key(out, 3, "folder");
    plain_string(out, a.folder);
    newline_indent(out, 2);
    out.push_back('}');
}

void dump_cache(std::string &out, const WorkspaceCache &c) {
    out.push_back('{');
    key(out, 3, "cache");
    plain_string(out, c.cache);
    out.push_back(',');
    key(out, 3, "target");
    plain_string(out, c.target);
    out.push_back(',');
    key(out, 3, "socket");
    plain_string(out, c.socket);
    newline_indent(out, 2);
    out.push_back('}');
}

// FORMAT of encoding/json's Marshal with SetIndent(" ", ...) (indent.go
// appendIndent): an object or array on one line when it holds nothing or fits,
// and `newline + indentation + element` for each element, with an empty element
// written as "null". Depth is the level the value itself stands at.
void dump_pretty(std::string &out, const json::Value &v, int depth) {
    switch (v.kind()) {
    case json::Value::Kind::Null:
        out.append("null");
        return;
    case json::Value::Kind::Bool:
        out.append(v.boolean() ? "true" : "false");
        return;
    case json::Value::Kind::Int:
        // The number's own JSON text: a RawMessage's bytes keep their literal
        // (fractions, exponents and integers past int64 included).
        out.append(v.number_text());
        return;
    case json::Value::Kind::String:
        plain_string(out, v.str());
        return;
    case json::Value::Kind::Array: {
        out.push_back('[');
        if (v.array().empty()) {
            out.push_back(']');
            return;
        }
        for (std::size_t i = 0; i < v.array().size(); ++i) {
            if (i != 0) {
                out.push_back(',');
            }
            newline_indent(out, depth + 1);
            dump_pretty(out, v.array()[i], depth + 1);
        }
        newline_indent(out, depth);
        out.push_back(']');
        return;
    }
    case json::Value::Kind::Object: {
        out.push_back('{');
        if (v.object().empty()) {
            out.push_back('}');
            return;
        }
        for (std::size_t i = 0; i < v.object().size(); ++i) {
            if (i != 0) {
                out.push_back(',');
            }
            newline_indent(out, depth + 1);
            plain_string(out, v.object()[i].first);
            out.append(": ");
            dump_pretty(out, v.object()[i].second, depth + 1);
        }
        newline_indent(out, depth);
        out.push_back('}');
        return;
    }
    }
}

// Go 1.27 encoding/json's UnmarshalTypeError.Error (v2_decode.go): "<kind>
// into Go struct field <object>.<field> of type <go type>", or "<kind> into
// Go value of type <go type>" when there is no field. The phrase "Go struct
// field " is dropped when the last path segment is all digits (a slice
// element, e.g. workspaceRecord.caches.0), while the root object name stays.
// The type word is "string", "bool", "number", "array", "object" or "null"; a
// number into an int field also carries its text ("number 1.5").
std::string unmarshal_error(const FieldType &f, const json::Value &value) {
    std::string json_type;
    switch (value.kind()) {
    case json::Value::Kind::Null:
        json_type = "null";
        break;
    case json::Value::Kind::Bool:
        json_type = "bool";
        break;
    case json::Value::Kind::Int:
        json_type = "number";
        if (f.go_type == "int") {
            json_type += " " + value.number_text();
        }
        break;
    case json::Value::Kind::String:
        json_type = "string";
        break;
    case json::Value::Kind::Array:
        json_type = "array";
        break;
    case json::Value::Kind::Object:
        json_type = "object";
        break;
    }
    std::string out = "json: cannot unmarshal ";
    out.append(json_type);
    out.append(" into ");
    if (f.field.empty() && f.object.empty()) {
        out.append("Go value of type ");
        out.append(f.go_type);
        return out;
    }
    std::string_view last = f.field;
    const std::size_t dot = last.rfind('.');
    if (dot != std::string_view::npos) {
        last = last.substr(dot + 1);
    }
    const bool numeric_segment =
        !last.empty() && std::all_of(last.begin(), last.end(), [](char c) { return c >= '0' && c <= '9'; });
    if (!numeric_segment) {
        out.append("Go struct field ");
    }
    if (!f.object.empty()) {
        out.append(f.object);
        out.push_back('.');
    }
    out.append(f.field);
    out.append(" of type ");
    out.append(f.go_type);
    return out;
}

// The field path of the N-th element of list: Go's UnmarshalTypeError.Field is
// the JSON-pointer path below the error's Struct, so "attachments.0.git" for
// the git of the first attachment (measured on Go 1.27).
std::string element_field(std::string_view list_key, std::size_t index, std::string_view suffix) {
    std::string out(list_key);
    out.push_back('.');
    out.append(std::to_string(index));
    if (!suffix.empty()) {
        out.push_back('.');
        out.append(suffix);
    }
    return out;
}

// decode_string: one Go string field value. A null leaves it as it was; a
// string is unquoted; any other JSON type is the unmarshal error Go raises
// while the rest of the document still loads.
void decode_string(const json::Value &value, FieldType f, std::string &dst, std::string &type_error) {
    if (value.is_null()) {
        return;
    }
    if (value.kind() != json::Value::Kind::String) {
        if (type_error.empty()) {
            type_error = unmarshal_error(f, value);
        }
        return;
    }
    dst = value.str();
}

// One element object of a list of structs: every member is decoded in the
// order the document gives it (Go's encoding/json decodes each occurrence of a
// key, the last one wins), its JSON name matched case-insensitively, and the
// error path spells the key as the document did.
void decode_attachment(const json::Value &item, std::string_view list_key, std::size_t index, WorkspaceAttachment &a,
                       std::string &type_error) {
    for (const auto &member : item.object()) {
        const std::string_view name = match_field(member.first, kAttachmentFieldNames);
        if (name.empty()) {
            continue;
        }
        std::string *dst = name == "kind"     ? &a.kind
                           : name == "git"     ? &a.git
                           : name == "target"  ? &a.target
                                               : &a.folder;
        decode_string(member.second, {"workspaceRecord", element_field(list_key, index, member.first), "string"}, *dst,
                      type_error);
    }
}

void decode_attachments(const json::Value &list, std::string_view key, WorkspaceRecord &rec, std::string &type_error) {
    if (list.is_null()) {
        rec.attachments.clear(); // Go: null sets the nil slice
        return;
    }
    if (!list.is_array()) {
        if (type_error.empty()) {
            type_error = unmarshal_error({"workspaceRecord", std::string(key), "[]engine.workspaceAttachment"}, list);
        }
        return;
    }
    std::vector<WorkspaceAttachment> out;
    out.reserve(list.array().size());
    // A null element is the element's zero value (Go's null into a struct
    // leaves the fresh element as it is); any other non-object JSON type is
    // the element's type error and contributes a zero element.
    for (std::size_t i = 0; i < list.array().size(); ++i) {
        const json::Value &item = list.array()[i];
        WorkspaceAttachment a;
        if (!item.is_object() && !item.is_null()) {
            if (type_error.empty()) {
                type_error = unmarshal_error({"workspaceRecord", element_field(key, i, ""), "engine.workspaceAttachment"},
                                             item);
            }
        } else if (item.is_object()) {
            decode_attachment(item, key, i, a, type_error);
        }
        out.push_back(std::move(a));
    }
    rec.attachments = std::move(out);
}

void decode_cache(const json::Value &item, std::string_view list_key, std::size_t index, WorkspaceCache &c,
                  std::string &type_error) {
    for (const auto &member : item.object()) {
        const std::string_view name = match_field(member.first, kCacheFieldNames);
        if (name.empty()) {
            continue;
        }
        std::string *dst = name == "cache" ? &c.cache : name == "target" ? &c.target : &c.socket;
        decode_string(member.second, {"workspaceRecord", element_field(list_key, index, member.first), "string"}, *dst,
                      type_error);
    }
}

void decode_caches(const json::Value &list, std::string_view key, WorkspaceRecord &rec, std::string &type_error) {
    if (list.is_null()) {
        rec.caches.clear();
        return;
    }
    if (!list.is_array()) {
        if (type_error.empty()) {
            type_error = unmarshal_error({"workspaceRecord", std::string(key), "[]engine.workspaceCache"}, list);
        }
        return;
    }
    std::vector<WorkspaceCache> out;
    out.reserve(list.array().size());
    for (std::size_t i = 0; i < list.array().size(); ++i) {
        const json::Value &item = list.array()[i];
        WorkspaceCache c;
        // Go: a null element is the zero workspaceCache; any other non-object
        // JSON type is the element's type error and contributes a zero element.
        if (!item.is_object() && !item.is_null()) {
            if (type_error.empty()) {
                type_error = unmarshal_error({"workspaceRecord", element_field(key, i, ""), "engine.workspaceCache"},
                                             item);
            }
        } else if (item.is_object()) {
            decode_cache(item, key, i, c, type_error);
        }
        out.push_back(std::move(c));
    }
    rec.caches = std::move(out);
}

// decode_record: json.Unmarshal of the document into a workspaceRecord. The
// second result is the stored type error ("" when none), which Go returns
// after the document is loaded. Go decodes every occurrence of a key in
// document order, so a duplicate key's last occurrence wins (and a wrong-typed
// occurrence anywhere is an error, while decoding continues); a key matches a
// field case-insensitively as Go's fold does.
std::expected<std::string, std::string> decode_record(std::string_view text, WorkspaceRecord &rec) {
    // json.Unmarshal's syntax and top-level type refusals are encoding/json's
    // own sentences (go_json_members). The value tree below comes from json_go
    // only after that decoder accepted the document.
    std::vector<std::pair<std::string, JsonMember>> members;
    std::string decode_error;
    if (!go_json_members(text, "engine.workspaceRecord", members, decode_error)) {
        return std::unexpected(decode_error);
    }
    auto parsed = json::parse(text);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    if (parsed->is_null()) {
        return std::string(); // encoding/json: null into a struct leaves it zero
    }
    // go_json_members refused every non-object document above, so the tree is
    // the object of fields to load.
    std::string type_error;
    for (const auto &member : parsed->object()) {
        const std::string &key = member.first;
        const json::Value &value = member.second;
        const std::string_view field = match_field(key, kRecordFieldNames);
        if (field.empty()) {
            continue;
        }
        if (field == "name") {
            decode_string(value, {"workspaceRecord", key, "string"}, rec.name, type_error);
        } else if (field == "uid") {
            // uid is an int: encoding/json takes only a JSON number
            // strconv.ParseInt reads in 64 bits (a fraction, an exponent or an
            // out-of-range number is refused with its text); a null leaves it
            // as it was.
            if (value.is_null()) {
                continue;
            }
            if (value.kind() != json::Value::Kind::Int || !go_json_int64_takes(value.number_text())) {
                if (type_error.empty()) {
                    type_error = unmarshal_error({"workspaceRecord", key, "int"}, value);
                }
            } else {
                rec.uid = go_json_int64(value.number_text());
            }
        } else if (field == "unit") {
            decode_string(value, {"workspaceRecord", key, "string"}, rec.unit, type_error);
        } else if (field == "native") {
            // native is json.RawMessage: any value is the document itself. It
            // is held as the indented text a rewrite emits (encoding/json
            // indents a RawMessage's bytes with the encoder's prefix and
            // indent), so the bytes Go writes for a loaded record are the
            // bytes written here.
            rec.native.clear();
            dump_pretty(rec.native, value, 1);
        } else if (field == "attachments") {
            decode_attachments(value, key, rec, type_error);
        } else if (field == "caches") {
            decode_caches(value, key, rec, type_error);
        } else if (field == "control_socket") {
            decode_string(value, {"workspaceRecord", key, "string"}, rec.control_socket, type_error);
        }
    }
    return type_error;
}

// Go's "workspace: container %s: parse its record %s: %w" (workspace.go:155).
std::string parse_record_error(std::string_view name, std::string_view path, std::string_view why) {
    std::string out = "workspace: container ";
    out.append(name);
    out.append(": parse its record ");
    out.append(path);
    out.append(": ");
    out.append(why);
    return out;
}

} // namespace

std::string workspace_record_bytes(const WorkspaceRecord &rec) {
    std::string out;
    out.reserve(256 + rec.native.size());
    out.push_back('{');
    key(out, 1, "name");
    plain_string(out, rec.name);
    out.push_back(',');
    key(out, 1, "uid");
    out.append(std::to_string(rec.uid));
    out.push_back(',');
    key(out, 1, "unit");
    plain_string(out, rec.unit);
    out.push_back(',');
    if (!rec.native.empty()) {
        key(out, 1, "native");
        out.append(rec.native);
        out.push_back(',');
    }
    key(out, 1, "attachments");
    if (rec.attachments.empty()) {
        out.append(rec.attachments_null ? "null" : "[]");
    } else {
        out.push_back('[');
        for (std::size_t i = 0; i < rec.attachments.size(); ++i) {
            if (i != 0) {
                out.push_back(',');
            }
            newline_indent(out, 2);
            dump_attachment(out, rec.attachments[i]);
        }
        newline_indent(out, 1);
        out.push_back(']');
    }
    out.push_back(',');
    key(out, 1, "caches");
    if (rec.caches.empty()) {
        out.append(rec.caches_null ? "null" : "[]");
    } else {
        out.push_back('[');
        for (std::size_t i = 0; i < rec.caches.size(); ++i) {
            if (i != 0) {
                out.push_back(',');
            }
            newline_indent(out, 2);
            dump_cache(out, rec.caches[i]);
        }
        newline_indent(out, 1);
        out.push_back(']');
    }
    if (!rec.control_socket.empty()) {
        out.push_back(',');
        key(out, 1, "control_socket");
        plain_string(out, rec.control_socket);
    }
    newline_indent(out, 0);
    out.push_back('}');
    out.push_back('\n');
    return out;
}

std::expected<std::string, IoError> workspace_state_home() {
    // os.Getenv: an empty value is unset, so an empty XDG_STATE_HOME falls
    // through to the home directory.
    const std::string base = sysx::get_env("XDG_STATE_HOME");
    if (!base.empty()) {
        return base;
    }
    const std::string home = sysx::get_env("HOME");
    if (home.empty()) {
        // os.UserHomeDir is $HOME, and its failure is "the state directory:
        // $HOME is not defined".
        return fail(0, "workspace: the state directory: $HOME is not defined");
    }
    return join_path(join_path(home, ".local"), "state");
}

std::expected<std::string, IoError> workspace_state_dir() {
    auto base = workspace_state_home();
    if (!base) {
        return std::unexpected(base.error());
    }
    const std::string dir = join_path(join_path(*base, "overlayfs-pipeline"), "workspaces");
    if (auto made = mkdir_all_0700(dir); !made) {
        return std::unexpected(made.error());
    }
    return dir;
}

std::expected<std::string, IoError> workspace_record_path(std::string_view name) {
    auto dir = workspace_state_dir();
    if (!dir) {
        return std::unexpected(dir.error());
    }
    return join_path(*dir, std::string(name) + ".json");
}

std::expected<std::optional<WorkspaceRecord>, IoError> load_workspace_record(std::string_view name) {
    auto path = workspace_record_path(name);
    if (!path) {
        return std::unexpected(path.error());
    }
    // os.ReadFile: raw bytes, without read_to_string's UTF-8 validation (Go's
    // decoder accepts invalid UTF-8 and replaces each bad byte with U+FFFD);
    // a missing record is no record, and every other failure is the call's
    // errno, as Go returns it unwrapped.
    auto bytes = ovl::sys::stdfs::read(*path);
    if (!bytes) {
        if (bytes.error() == ENOENT) {
            return std::optional<WorkspaceRecord>{};
        }
        return fail(bytes.error());
    }
    const std::string data(reinterpret_cast<const char *>(bytes->data()), bytes->size());
    WorkspaceRecord rec;
    auto type_error = decode_record(data, rec);
    if (!type_error) {
        return fail(0, parse_record_error(name, *path, type_error.error()));
    }
    if (!type_error->empty()) {
        return fail(0, parse_record_error(name, *path, *type_error));
    }
    return std::optional<WorkspaceRecord>{std::move(rec)};
}

std::expected<void, IoError> save_workspace_record(const WorkspaceRecord &rec) {
    auto path = workspace_record_path(rec.name);
    if (!path) {
        return std::unexpected(path.error());
    }
    // The record's directory is not one the service's sweepAtomicTemps covers,
    // so a killed save's temporary is reclaimed here, before the next write of
    // any record.
    const std::string dir = path->substr(0, path->rfind('/'));
    auto entries = ovl::sys::stdfs::read_dir(dir);
    if (entries) {
        for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
            const std::string &n = entry.name;
            if (!entry.ok() || !S_ISREG(entry.metadata->st_mode) || n.empty() || n.front() != '.' ||
                has_suffix(n, ".lock") || !atomic_temp_name(n)) {
                continue;
            }
            // "." + NAME + ".json" + "-" + <digits>: the temporary of a record.
            if (!has_suffix(n.substr(0, n.rfind('-')), ".json")) {
                continue;
            }
            const auto &st = *entry.metadata;
            if (since_ns(static_cast<int64_t>(st.st_mtim.tv_sec), static_cast<int64_t>(st.st_mtim.tv_nsec)) <
                60000000000LL) {
                continue; // atomicTempAge is one minute: a save in flight
            }
            (void)ovl::sys::stdfs::remove_file(entry.path);
        }
    }
    return atomic_write(*path, workspace_record_bytes(rec));
}

} // namespace ws

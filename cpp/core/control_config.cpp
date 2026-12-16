// SPDX-License-Identifier: GPL-2.0-or-later
//
// The daemon's config file as a request child reads it: loadConfig
// (internal/engine/config.go:238-250), readConfigFile (config.go:253-259),
// parseConfig (config.go:262-274) and validate (config.go:300-417), in Go's
// order and with Go's sentences. The struct is config.go's Config: every key
// of it is known by name here (decoder.DisallowUnknownFields lets those
// through), every typed key is typed AS GO'S FIELD IS (int, int64, uint64,
// string, []string), and the rules of validate are checked in its order so
// several problems join the way Go joins them.
//
// The decode is encoding/json's own: the text is parsed as one value first
// (a syntax error anywhere is the report, scanner.go's sentence), then the
// members are judged in file order, and the FIRST member Go cannot take is
// the refusal. A typed field's refusal is literalStore's: an int/int64 field
// refuses any number strconv.ParseInt cannot read in 64 bits, a uint64 field
// one strconv.ParseUint cannot read (so -1 into min_free_bytes is refused and
// 18446744073709551615 is taken), and the text names the number ("number
// 1.5", "number -1"). A null into any kind is no refusal (Go leaves the
// field's zero). Measured with the w8a5 Go probe f1_types.py on this host.

#include "core/control_config.hpp"

#include <cerrno>
#include <cstring>
#include <cstdio>
#include <string>
#include <string_view>

#include "core/atomic_write.hpp"
#include "core/json_go.hpp"
#include "core/path_util.hpp"
#include "core/sysx.hpp"
#include "sys/stdfs.hpp"

namespace ws {

namespace {

std::string read_file(const std::string &path, int &err) {
    FILE *file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        err = errno;
        return {};
    }
    std::string out;
    char buf[8192];
    for (;;) {
        const std::size_t n = std::fread(buf, 1, sizeof buf, file);
        out.append(buf, n);
        if (n < sizeof buf) {
            break;
        }
    }
    const bool failed = std::ferror(file) != 0;
    const int fail_errno = failed ? errno : 0;
    std::fclose(file);
    err = fail_errno;
    return out;
}

// strconv.Quote (%q for a string). json.Marshal differs for control bytes:
// Go writes NUL as \x00, while JSON writes \u0000.
std::string go_q(std::string_view text) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string out = "\"";
    for (std::size_t at = 0; at < text.size(); ++at) {
        const unsigned char byte = static_cast<unsigned char>(text[at]);
        switch (byte) {
        case '\\': out += "\\\\"; continue;
        case '"': out += "\\\""; continue;
        case '\a': out += "\\a"; continue;
        case '\b': out += "\\b"; continue;
        case '\f': out += "\\f"; continue;
        case '\n': out += "\\n"; continue;
        case '\r': out += "\\r"; continue;
        case '\t': out += "\\t"; continue;
        case '\v': out += "\\v"; continue;
        default: break;
        }
        if (byte < 0x20 || byte == 0x7f) {
            out += "\\x";
            out += hex[byte >> 4];
            out += hex[byte & 15];
        } else if (byte == 0xf4 && at + 3 < text.size() &&
                   static_cast<unsigned char>(text[at + 1]) == 0x8f &&
                   static_cast<unsigned char>(text[at + 2]) == 0xbf &&
                   static_cast<unsigned char>(text[at + 3]) == 0xbf) {
            out += "\\U0010ffff";
            at += 3;
        } else {
            out.push_back(static_cast<char>(byte));
        }
    }
    out.push_back('"');
    return out;
}

// strconv.QuoteRune of ONE code point, as encoding/json's scanner writes the
// byte it broke on: scanner.go's "invalid character %q" takes a rune, and
// %q of a rune quotes it with single quotes, so '1' is '1' and not "1"
// (measured: Go's own workspaced on the w8a5 probe's zero-leading number,
// "invalid character '1' after object key:value pair"). A printable
// character stands for itself, \' and \\ escaped, ' ' is ' ', \t \n \v \f \r
// \a \b have their short forms, and every other byte is \xNN (a multi-byte
// UTF-8 sequence is quoted whole when strconv.IsPrint takes its rune:
// "invalid character 'é' ...", 'U+00E9' in Go's notation).
std::string go_char_quote(std::string_view rune) {
    const auto lead = static_cast<unsigned char>(rune[0]);
    if (rune.size() == 1 && lead < 0x80) {
        switch (lead) {
        case '\\':
            return "'\\\\'";
        case '\'':
            return "'\\''";
        case '\a':
            return "'\\a'";
        case '\b':
            return "'\\b'";
        case '\f':
            return "'\\f'";
        case '\n':
            return "'\\n'";
        case '\r':
            return "'\\r'";
        case '\t':
            return "'\\t'";
        case '\v':
            return "'\\v'";
        default:
            break;
        }
        if (lead >= 0x20 && lead < 0x7f) {
            return std::string("'") + static_cast<char>(lead) + "'";
        }
        char buf[8];
        std::snprintf(buf, sizeof buf, "'\\x%02x'", lead);
        return buf;
    }
    // A UTF-8 sequence (or a malformed byte, written one byte at a time).
    char32_t code = 0;
    std::size_t k = 1;
    if ((lead & 0xe0) == 0xc0) {
        code = lead & 0x1f;
    } else if ((lead & 0xf0) == 0xe0) {
        code = lead & 0x0f;
    } else if ((lead & 0xf8) == 0xf0) {
        code = lead & 0x07;
    } else {
        code = 0;
    }
    if (code != 0) {
        for (; k < rune.size(); ++k) {
            code = (code << 6) | (static_cast<unsigned char>(rune[k]) & 0x3f);
        }
    }
    if (code == 0) { // one malformed byte
        char buf[8];
        std::snprintf(buf, sizeof buf, "'\\x%02x'", lead);
        return buf;
    }
    std::string out = "'";
    if (code < 0x80) {
        out.push_back(static_cast<char>(code));
    } else if (code < 0x10000) {
        char buf[16];
        std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(code));
        out += buf;
    } else {
        char buf[16];
        std::snprintf(buf, sizeof buf, "\\U%08x", static_cast<unsigned>(code));
        out += buf;
    }
    out.push_back('\'');
    return out;
}

// encoding/json's foldName uses ASCII case folding plus the two Unicode simple
// folds that can equal an ASCII field letter: long s (U+017F) and Kelvin sign
// (U+212A). Config's JSON field names are ASCII, so no other Unicode fold can
// match one. The parser has already replaced malformed UTF-8 before this runs.
bool go_fold_equal(std::string_view key, std::string_view field) {
    std::size_t at = 0;
    std::size_t want = 0;
    while (at < key.size() && want < field.size()) {
        unsigned char byte = static_cast<unsigned char>(key[at]);
        char folded = '\0';
        if (byte < 0x80) {
            folded = static_cast<char>(std::tolower(byte));
            ++at;
        } else if (key.substr(at).starts_with("\xC5\xBF")) { // U+017F
            folded = 's';
            at += 2;
        } else if (key.substr(at).starts_with("\xE2\x84\xAA")) { // U+212A
            folded = 'k';
            at += 3;
        } else {
            return false;
        }
        if (folded != field[want++]) {
            return false;
        }
    }
    return at == key.size() && want == field.size();
}

// The keys of config.go's Config struct, which decoder.DisallowUnknownFields
// lets through. A name absent here is not a field of that struct.
bool known_key(std::string_view key) {
    static constexpr std::string_view kKeys[] = {
        "root", "socket", "state", "view", "log_file", "previous_log_file", "log_max_bytes", "log_keep",
        "migrations_log_max_bytes", "service_memory_max_bytes", "line_max_bytes", "checkpoint_depth",
        "min_free_bytes", "default_reservation_bytes", "default_worktree_reservation_bytes", "max_backend_bytes",
        "user_quota", "maintenance_every", "maintenance_min_interval_seconds", "maintenance_interval_seconds",
        "lock_timeout_seconds", "publication_wait_seconds", "cleanup_timeout_seconds", "protect", "projects",
        "control", "project_paths", "shadow_root", "folders", "fuse_overlayfs", "max_clients",
        "max_clients_per_uid", "read_only_clients", "request_timeout_seconds", "reap_interval_seconds",
        "sweep_timeout_seconds", "readonly_plugin_timeout_seconds", "restore_timeout_seconds", "quota_bytes",
    };
    for (std::string_view known : kKeys) {
        if (go_fold_equal(key, known)) {
            return true;
        }
    }
    return false;
}

// absolute (config.go:590): filepath.IsAbs(p) && filepath.Clean(p) == p && p != "/".
bool absolute(std::string_view path) {
    if (path.empty() || path.front() != '/' || path == "/") {
        return false;
    }
    // filepath.Clean: collapse "//" and "/./", drop a trailing "/", and any
    // ".." segment (which Clean would fold) disqualifies the value.
    std::string clean;
    std::size_t at = 0;
    while (at < path.size()) {
        while (at < path.size() && path[at] == '/') {
            ++at;
        }
        std::size_t end = at;
        while (end < path.size() && path[end] != '/') {
            ++end;
        }
        const std::string_view segment = path.substr(at, end - at);
        if (segment == "." || segment == "..") {
            return false;
        }
        if (!segment.empty()) {
            clean.push_back('/');
            clean += segment;
        }
        at = end;
    }
    return clean == path;
}

// The config document's value kinds. The loader keeps the file's members in
// file order with their raw number text, because Go's decoder judges a number
// by its text (strconv.ParseInt/ParseUint of it) and the port's own json layer
// carries integers only: a fraction, an exponent or a 20-digit number is a
// value here, judged by the field's Go type, exactly as encoding/json does.
enum class Kind { Null, Bool, Number, String, Array, Object };

// encoding/json's name of a JSON value's type, for "cannot unmarshal <x>".
std::string json_type_name(Kind kind) {
    switch (kind) {
    case Kind::Null:
        return "null";
    case Kind::Bool:
        return "bool";
    case Kind::Number:
        return "number";
    case Kind::String:
        return "string";
    case Kind::Array:
        return "array";
    case Kind::Object:
        return "object";
    }
    return "value";
}

// The decoder's refusal for a value of KIND at a struct field of GO_TYPE:
// Go's UnmarshalTypeError text at a field ("json: cannot unmarshal number into
// Go struct field Config.root of type string", s4_json.py) and at an array
// element, which names the path and not the struct ("json: cannot unmarshal
// number into Config.protect.0 of type string": Go's own answer on this host
// for the element case, measured with the s9_config.py layout). VALUE names
// the number when it is one the field's type does not take for its value
// ("number 1.5", encoding/json's literalStore: an int field's refusal always
// carries the number's text); empty for every other value.
std::string type_error(Kind kind, std::string_view value, std::string_view field_path, std::string_view go_type,
                       bool struct_field) {
    std::string what = json_type_name(kind);
    if (kind == Kind::Number && !value.empty()) {
        what += " " + std::string(value);
    }
    const bool numeric_field = struct_field && (go_type == "int" || go_type == "int64" || go_type == "uint64");
    if (kind == Kind::Number && !numeric_field) {
        what = json_type_name(kind);
    }
    if (struct_field) {
        return "json: cannot unmarshal " + what + " into Go struct field " + std::string(field_path) + " of type " +
               std::string(go_type);
    }
    return "json: cannot unmarshal " + what + " into Go value of type " + std::string(field_path);
}

// Whether an int64 field of Go takes the number's decimal text: strconv.
// ParseInt(text, 10, 64). A fraction or an exponent never fits (it is not
// base-10 digits), and neither does a magnitude past int64.
bool int64_takes(std::string_view text) {
    std::size_t at = 0;
    bool negative = false;
    if (!text.empty() && (text[0] == '+' || text[0] == '-')) {
        negative = text[0] == '-';
        at = 1;
    }
    if (at == text.size()) {
        return false;
    }
    // |int64 min| is one more than int64 max: the magnitude is held in 128
    // bits so both ends are checked without wrapping.
    unsigned __int128 magnitude = 0;
    for (; at < text.size(); ++at) {
        if (text[at] < '0' || text[at] > '9') {
            return false;
        }
        magnitude = magnitude * 10 + static_cast<unsigned>(text[at] - '0');
        const unsigned __int128 limit = negative ? (static_cast<unsigned __int128>(INT64_MAX) + 1)
                                                 : static_cast<unsigned __int128>(INT64_MAX);
        if (magnitude > limit) {
            return false;
        }
    }
    return true;
}

// Whether a uint64 field of Go takes the number's decimal text: strconv.
// ParseUint(text, 10, 64), which takes no sign at all (a "-0" is refused).
bool uint64_takes(std::string_view text) {
    if (text.empty()) {
        return false;
    }
    unsigned __int128 magnitude = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        magnitude = magnitude * 10 + static_cast<unsigned>(ch - '0');
        if (magnitude > static_cast<unsigned __int128>(UINT64_MAX)) {
            return false;
        }
    }
    return true;
}

// The number TEXT as an int64 field's value, when int64_takes took it.
int64_t int64_value(std::string_view text) {
    bool negative = false;
    if (!text.empty() && (text[0] == '+' || text[0] == '-')) {
        negative = text[0] == '-';
        text.remove_prefix(1);
    }
    unsigned long long magnitude = 0;
    for (const char ch : text) {
        magnitude = magnitude * 10 + static_cast<unsigned long long>(ch - '0');
    }
    if (!negative) {
        return static_cast<int64_t>(magnitude);
    }
    // INT64_MIN's magnitude does not fit a positive int64.
    return magnitude == (1ULL << 63) ? INT64_MIN : -static_cast<int64_t>(magnitude);
}

// The number TEXT as a uint64 field's value, when uint64_takes took it.
uint64_t uint64_value(std::string_view text) {
    uint64_t magnitude = 0;
    for (const char ch : text) {
        magnitude = magnitude * 10 + static_cast<uint64_t>(ch - '0');
    }
    return magnitude;
}

// The struct's JSON type of a key, as Go's field has it: "string",
// "[]string", "int", "int64" or "uint64" (the last two are the Go type names a
// refusal prints; a Go int is int64 here, as int is 64-bit on this host).
constexpr std::string_view kString = "string";
constexpr std::string_view kStrings = "[]string";
constexpr std::string_view kInt = "int";
constexpr std::string_view kInt64 = "int64";
constexpr std::string_view kUint64 = "uint64";

struct KnownField {
    std::string_view key;
    std::string_view go_type;
};

// Every key of config.go's Config whose value the decoder types, with the JSON
// type its Go field takes: the keys the loader reads (known_key has the same
// names) and the ones only the type check reads. A key is absent when its Go
// field takes a struct or a map: none of them is read here, so their values
// are taken as they are (Go refuses a value of another JSON kind for those;
// that one family of refusals is not reproduced). The Go types are config.go's
// Config read field by field (measured with the w8a5 probe f1_types.py: a
// negative into min_free_bytes is "of type uint64", 1.5 into log_max_bytes is
// "of type int64", -9223372036854775809 into log_keep is "of type int").
bool go_type_of(std::string_view key, std::string_view &out) {
    static constexpr KnownField kFields[] = {
        {"root", kString}, {"socket", kString}, {"state", kString}, {"view", kString}, {"control", kString},
        {"projects", kString}, {"shadow_root", kString}, {"previous_log_file", kString}, {"log_file", kString},
        {"user_quota", kString}, {"service_memory_max_bytes", kInt64}, {"line_max_bytes", kInt64},
        {"log_max_bytes", kInt64}, {"log_keep", kInt}, {"migrations_log_max_bytes", kInt64},
        {"checkpoint_depth", kInt}, {"min_free_bytes", kUint64}, {"default_reservation_bytes", kUint64},
        {"default_worktree_reservation_bytes", kUint64}, {"max_backend_bytes", kUint64}, {"maintenance_every", kInt},
        {"maintenance_interval_seconds", kInt}, {"maintenance_min_interval_seconds", kInt},
        {"lock_timeout_seconds", kInt}, {"publication_wait_seconds", kInt}, {"cleanup_timeout_seconds", kInt},
        {"max_clients", kInt}, {"max_clients_per_uid", kInt}, {"read_only_clients", kInt},
        {"request_timeout_seconds", kInt}, {"reap_interval_seconds", kInt}, {"sweep_timeout_seconds", kInt},
        {"readonly_plugin_timeout_seconds", kInt}, {"restore_timeout_seconds", kInt}, {"quota_bytes", kUint64},
        {"project_paths", kStrings}, {"protect", kStrings}, {"folders", kString}, {"fuse_overlayfs", kString},
    };
    // A field whose Go type is a struct or a map refuses every JSON value of
    // another JSON kind with its own type name; none of them is read here.
    for (const KnownField &known : kFields) {
        if (go_fold_equal(key, known.key)) {
            out = known.go_type;
            return true;
        }
    }
    return false;
}

// strings.HasPrefix(a, b+"/") for validate's nesting rule.
bool inside(std::string_view inner, std::string_view outer) { return inner.starts_with(std::string(outer) + "/"); }

struct DocValue {
    Kind kind = Kind::Null;
    bool boolean = false;
    std::string text;  ///< a string's decoded bytes, or a number's text as the file has it
    std::vector<DocValue> items;                              ///< an array's elements
    std::vector<std::pair<std::string, DocValue>> members;    ///< an object's members, in file order
};

// The members of the document BODY (a JSON object) by name, both of the value
// on a failed parse and of the members on a good one. A second reading that
// replaces the port's json layer for this file only.
struct DocReader {
    std::string_view in;
    std::size_t i = 0;
    int depth = 0;
    std::string error; ///< Go's syntax sentence, when the text is not one value

    explicit DocReader(std::string_view text) : in(text) {}

    bool fail(const std::string &why) {
        error = why;
        return false;
    }

    void space() {
        while (i < in.size() && (in[i] == ' ' || in[i] == '\t' || in[i] == '\n' || in[i] == '\r')) {
            ++i;
        }
    }

    // Go's scanner (scanner.go) against the text from the failing byte:
    // "unexpected end of JSON input" when the text ended there, else
    // "invalid character '<c>' <what>". WHAT is the scanner's own phrase for
    // the state the byte broke. The error text is Go's verbatim.
    bool syntax(std::size_t at, const char *what) {
        if (at >= in.size()) {
            return fail("unexpected end of JSON input");
        }
        return fail("invalid character " + go_char_quote(in.substr(at, rune_width(at))) + " " + what);
    }

    // The width of the UTF-8 sequence at AT (one byte for a malformed one).
    std::size_t rune_width(std::size_t at) const {
        const auto lead = static_cast<unsigned char>(in[at]);
        std::size_t need = 0;
        if ((lead & 0xe0) == 0xc0) {
            need = 2;
        } else if ((lead & 0xf0) == 0xe0) {
            need = 3;
        } else if ((lead & 0xf8) == 0xf0) {
            need = 4;
        }
        if (need == 0) {
            return 1;
        }
        if (at + need > in.size()) {
            return in.size() - at;
        }
        char32_t code = lead & (need == 2 ? 0x1f : need == 3 ? 0x0f : 0x07);
        for (std::size_t k = 1; k < need; ++k) {
            const auto next = static_cast<unsigned char>(in[at + k]);
            if ((next & 0xc0) != 0x80) {
                return 1;
            }
            code = (code << 6) | (next & 0x3f);
        }
        // utf8.DecodeRune accepts only shortest encodings, scalar values and
        // code points through U+10FFFF. Its RuneError,size=1 result means each
        // bad byte becomes a separate U+FFFD in encoding/json strings.
        if ((need == 2 && code < 0x80) || (need == 3 && code < 0x800) ||
            (need == 4 && code < 0x10000) || (code >= 0xd800 && code <= 0xdfff) || code > 0x10ffff) {
            return 1;
        }
        return need;
    }

    // One JSON value; Go's scanner errors verbatim otherwise.
    bool value(DocValue &out) {
        space();
        if (i >= in.size()) {
            return syntax(i, "looking for beginning of value");
        }
        const char ch = in[i];
        if (ch == '{') {
            if (++depth > 10000) {
                return fail("exceeded max depth");
            }
            const bool ok = object(out);
            --depth;
            return ok;
        }
        if (ch == '[') {
            if (++depth > 10000) {
                return fail("exceeded max depth");
            }
            const bool ok = array(out);
            --depth;
            return ok;
        }
        if (ch == '"') {
            out.kind = Kind::String;
            return string(out.text);
        }
        if (ch == 'n') {
            return word("null", Kind::Null, out);
        }
        if (ch == 't' || ch == 'f') {
            const bool value = ch == 't';
            if (!word(value ? "true" : "false", Kind::Bool, out)) {
                return false;
            }
            out.boolean = value;
            return true;
        }
        if (ch == '-' || (ch >= '0' && ch <= '9')) {
            return number(out);
        }
        return syntax(i, "looking for beginning of value");
    }

    bool word(std::string_view literal, Kind kind, DocValue &out) {
        for (std::size_t k = 1; k < literal.size(); ++k) {
            if (i + k >= in.size()) {
                return syntax(in.size(), "in literal");
            }
            if (in[i + k] != literal[k]) {
                const std::string what = "in literal " + std::string(literal) + " (expecting '" +
                                         std::string(1, literal[k]) + "')";
                return syntax(i + k, what.c_str());
            }
        }
        i += literal.size();
        out.kind = kind;
        return true;
    }

    // A number as Go's scanner accepts its bytes: '-'? ('0' | [1-9][0-9]*)
    // ('.' [0-9]+)? ([eE] [+-]? [0-9]+)?. Anything else is the scanner's own
    // sentence at the byte it broke on ("invalid character '}' in numeric
    // literal").
    bool number(DocValue &out) {
        const std::size_t start = i;
        if (in[i] == '-') {
            ++i;
            if (i >= in.size()) {
                return syntax(i, "in numeric literal");
            }
        }
        if (in[i] == '0') {
            ++i;
        } else if (in[i] >= '1' && in[i] <= '9') {
            while (i < in.size() && in[i] >= '0' && in[i] <= '9') {
                ++i;
            }
        } else {
            return syntax(i, "in numeric literal");
        }
        if (i < in.size() && in[i] == '.') {
            ++i;
            if (i >= in.size() || in[i] < '0' || in[i] > '9') {
                return syntax(i, "in numeric literal");
            }
            while (i < in.size() && in[i] >= '0' && in[i] <= '9') {
                ++i;
            }
        }
        if (i < in.size() && (in[i] == 'e' || in[i] == 'E')) {
            ++i;
            if (i < in.size() && (in[i] == '+' || in[i] == '-')) {
                ++i;
            }
            // scanner.go's state has one sentence for a number it cannot
            // finish after the exponent's sign too: "invalid character '}'
            // in numeric literal" (Go's own workspaced, w8a5 probe's
            // min-free-exponent-bad), not a phrase of its own.
            if (i >= in.size() || in[i] < '0' || in[i] > '9') {
                return syntax(i, "in numeric literal");
            }
            while (i < in.size() && in[i] >= '0' && in[i] <= '9') {
                ++i;
            }
        }
        out.kind = Kind::Number;
        out.text = std::string(in.substr(start, i - start));
        return true;
    }

    // A string literal (Go's scanner's stepInString), decoded into OUT. Go
    // replaces a bad \u escape with U+FFFD (unquoteBytes keeps scanning), and
    // refuses a raw control byte and a bad escape with its sentence.
    bool string(std::string &out) {
        ++i; // the opening quote
        out.clear();
        while (i < in.size()) {
            const unsigned char c = static_cast<unsigned char>(in[i]);
            if (c == '"') {
                ++i;
                return true;
            }
            if (c < 0x20) {
                return syntax(i, "in string");
            }
            if (c != '\\') {
                const std::size_t width = rune_width(i);
                if (width == 1 && c >= 0x80) {
                    append_utf8(out, 0xfffd);
                } else {
                    out.append(in.substr(i, width));
                }
                i += width;
                continue;
            }
            ++i;
            if (i >= in.size()) {
                return syntax(i, "in string escape code");
            }
            const char e = in[i];
            switch (e) {
            case '"':
            case '\\':
            case '/':
                out.push_back(e);
                ++i;
                continue;
            case 'b':
                out.push_back('\b');
                ++i;
                continue;
            case 'f':
                out.push_back('\f');
                ++i;
                continue;
            case 'n':
                out.push_back('\n');
                ++i;
                continue;
            case 'r':
                out.push_back('\r');
                ++i;
                continue;
            case 't':
                out.push_back('\t');
                ++i;
                continue;
            case 'u':
                break;
            default:
                return fail("invalid escape sequence `\\" + std::string(1, e) + "` in string");
            }
            // \uXXXX: four hex digits, else what encoding/json's unquoteBytes
            // does (a bad one is U+FFFD and the digits are taken as they are).
            ++i;
            unsigned code = 0;
            bool good = i + 4 <= in.size();
            for (std::size_t k = 0; good && k < 4; ++k) {
                const char h = in[i + k];
                code <<= 4;
                if (h >= '0' && h <= '9') {
                    code |= static_cast<unsigned>(h - '0');
                } else if (h >= 'a' && h <= 'f') {
                    code |= static_cast<unsigned>(h - 'a' + 10);
                } else if (h >= 'A' && h <= 'F') {
                    code |= static_cast<unsigned>(h - 'A' + 10);
                } else {
                    good = false;
                }
            }
            if (!good) {
                const std::size_t end = std::min(in.size(), i + 4);
                return fail("invalid escape sequence `\\u" + std::string(in.substr(i, end - i)) + "` in string");
            }
            i += 4;
            if (code >= 0xd800 && code <= 0xdbff && i + 6 <= in.size() && in[i] == '\\' && in[i + 1] == 'u') {
                // A surrogate pair: the low half completes the code point.
                unsigned low = 0;
                bool low_good = true;
                for (std::size_t k = 0; k < 4; ++k) {
                    const char h = in[i + 2 + k];
                    low <<= 4;
                    if (h >= '0' && h <= '9') {
                        low |= static_cast<unsigned>(h - '0');
                    } else if (h >= 'a' && h <= 'f') {
                        low |= static_cast<unsigned>(h - 'a' + 10);
                    } else if (h >= 'A' && h <= 'F') {
                        low |= static_cast<unsigned>(h - 'A' + 10);
                    } else {
                        low_good = false;
                    }
                }
                if (low_good && low >= 0xdc00 && low <= 0xdfff) {
                    code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
                    i += 6;
                }
            }
            append_utf8(out, code);
        }
        return syntax(i, "in string literal");
    }

    static void append_utf8(std::string &out, unsigned code) {
        if (code >= 0xd800 && code <= 0xdfff) {
            code = 0xfffd; // a lone surrogate is the replacement character
        }
        if (code < 0x80) {
            out.push_back(static_cast<char>(code));
        } else if (code < 0x800) {
            out.push_back(static_cast<char>(0xc0 | (code >> 6)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3f)));
        } else if (code < 0x10000) {
            out.push_back(static_cast<char>(0xe0 | (code >> 12)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3f)));
        } else {
            out.push_back(static_cast<char>(0xf0 | (code >> 18)));
            out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3f)));
        }
    }

    bool array(DocValue &out) {
        out.kind = Kind::Array;
        ++i;
        space();
        if (i < in.size() && in[i] == ']') {
            ++i;
            return true;
        }
        for (;;) {
            DocValue item;
            if (!value(item)) {
                return false;
            }
            out.items.push_back(std::move(item));
            space();
            if (i < in.size() && in[i] == ',') {
                ++i;
                continue;
            }
            if (i < in.size() && in[i] == ']') {
                ++i;
                return true;
            }
            return syntax(i, "after array element");
        }
    }

    bool object(DocValue &out) {
        out.kind = Kind::Object;
        ++i;
        space();
        if (i < in.size() && in[i] == '}') {
            ++i;
            return true;
        }
        for (;;) {
            space();
            std::string key;
            if (i >= in.size() || in[i] != '"') {
                return syntax(i, "looking for beginning of object key string");
            }
            if (!string(key)) {
                return false;
            }
            space();
            if (i >= in.size() || in[i] != ':') {
                return syntax(i, "after object key");
            }
            ++i;
            DocValue item;
            if (!value(item)) {
                return false;
            }
            out.members.emplace_back(std::move(key), std::move(item));
            space();
            if (i < in.size() && in[i] == ',') {
                ++i;
                continue;
            }
            if (i < in.size() && in[i] == '}') {
                ++i;
                return true;
            }
            return syntax(i, "after object key:value pair");
        }
    }
};

// json.Unmarshal consumes one value and rejects any remaining non-space text.
// json.Decoder.Decode consumes only its first value. CONFIG_DECODER selects the
// latter contract for loadConfig; project-state parsing keeps Unmarshal's.
bool parse_document(std::string_view text, DocValue &out, std::string &error, bool config_decoder = false) {
    DocReader reader(text);
    if (!reader.value(out)) {
        error = reader.error;
        // json.Decoder.Decode reports EOF for an empty document and unexpected
        // EOF for a partial document, unlike json.Unmarshal's longer sentence.
        if (config_decoder && error == "unexpected end of JSON input") {
            error = text.find_first_not_of(" \t\n\r") == std::string_view::npos ? "EOF" : "unexpected EOF";
        }
        return false;
    }
    if (config_decoder) {
        return true;
    }
    reader.space();
    if (reader.i != text.size()) {
        (void)reader.syntax(reader.i, "after top-level value");
        error = reader.error;
        return false;
    }
    return true;
}

} // namespace

bool go_json_members_impl(std::string_view text, std::string_view go_type,
                          std::vector<std::pair<std::string, JsonMember>> &out, std::string &error,
                          bool decoder) {
    DocValue document;
    if (!parse_document(text, document, error, decoder)) {
        return false;
    }
    if (document.kind == Kind::Null) {
        return true;
    }
    if (document.kind != Kind::Object) {
        error = type_error(document.kind, {}, go_type, go_type, false);
        return false;
    }
    const auto member_of = [&](const auto &self, const DocValue &value) -> JsonMember {
        JsonMember member;
        member.kind = json_type_name(value.kind);
        if (value.kind == Kind::String || value.kind == Kind::Number) {
            member.text = value.text;
        }
        member.boolean = value.boolean;
        for (const DocValue &item : value.items) {
            member.items.push_back(self(self, item));
        }
        return member;
    };
    for (const auto &[key, value] : document.members) {
        out.emplace_back(key, member_of(member_of, value));
    }
    // RawMessage needs the source bytes of each member's JSON value. Parse a
    // second time only to locate token boundaries: values are decoded below by
    // their actual consumer, not parse->dump normalized here.
    DocReader raw_reader(text);
    raw_reader.space();
    ++raw_reader.i; // document.kind is Object, therefore its first byte is '{'.
    raw_reader.space();
    for (auto &[key, member] : out) {
        std::string ignored;
        if (!raw_reader.string(ignored)) return false;
        raw_reader.space();
        ++raw_reader.i; // object parser already proved ':' exists.
        raw_reader.space();
        const std::size_t start = raw_reader.i;
        DocValue raw_value;
        if (!raw_reader.value(raw_value)) return false;
        member.raw = std::string(text.substr(start, raw_reader.i - start));
        raw_reader.space();
        if (raw_reader.i < text.size() && text[raw_reader.i] == ',') {
            ++raw_reader.i;
            raw_reader.space();
        }
    }
    return true;
}

bool go_json_members(std::string_view text, std::string_view go_type,
                     std::vector<std::pair<std::string, JsonMember>> &out, std::string &error) {
    return go_json_members_impl(text, go_type, out, error, false);
}

bool go_json_decode_members(std::string_view text, std::string_view go_type,
                            std::vector<std::pair<std::string, JsonMember>> &out, std::string &error) {
    return go_json_members_impl(text, go_type, out, error, true);
}

std::string go_json_field_type_error(std::string_view kind, std::string_view go_struct, std::string_view field,
                                     std::string_view go_type) {
    const std::string_view name = kind.substr(0, kind.find(' '));
    const Kind named = name == "number"   ? Kind::Number
                       : name == "string" ? Kind::String
                       : name == "array"  ? Kind::Array
                       : name == "object" ? Kind::Object
                       : name == "bool"   ? Kind::Bool
                                          : Kind::Null;
    const std::string_view value = name == "number" ? kind.substr(kind.find(' ') + 1) : std::string_view();
    return type_error(named, value, std::string(go_struct) + "." + std::string(field), go_type, true);
}

bool go_json_int64_takes(std::string_view text) { return int64_takes(text); }

int64_t go_json_int64(std::string_view text) { return int64_value(text); }

std::expected<ControlConfig, std::string> parse_control_config(const std::string &at, std::string_view data,
                                                               bool reject_unknown, bool validate) {
    // json.NewDecoder(...).Decode: the whole text is parsed first, so a
    // syntax error anywhere is reported before any member is judged
    // ("invalid character '}' in numeric literal" for a 1e the scanner could
    // not finish: encoding/json/scanner.go's sentences, this reader's).
    DocValue document;
    std::string syntax_error;
    if (!parse_document(data, document, syntax_error, true)) {
        return std::unexpected("config loader: parse " + at + ": " + syntax_error);
    }
    if (document.kind == Kind::Null) {
        document.members.clear(); // decoding null into *Config leaves its zero fields
    } else if (document.kind != Kind::Object) {
        // Go: "json: cannot unmarshal <type> into Go value of type
        // engine.Config" (the type's package name, not main.Config).
        return std::unexpected("config loader: parse " + at + ": " +
                               type_error(document.kind, {}, "engine.Config", "engine.Config", false));
    }
    const auto &object = document.members;
    // The decode walks the file: the first member Go cannot take is the one
    // reported, whether it is a key the struct does not have or a value its
    // field refuses (measured: an unknown key before a badly typed one is the
    // unknown key, and after it the bad type), and that member's own type
    // text is the report even when a member after it is a worse one (a
    // negative into min_free_bytes, or a 1e2 into log_keep). The walk reads
    // the members by position, not by name: a key twice is two members, and
    // the earlier bad one is still the refusal (measured: a valid log_keep
    // after a bad one is still refused).
    for (const auto &[key, value] : object) {
        if (!known_key(key)) {
            if (reject_unknown) {
                return std::unexpected("config loader: parse " + at + ": json: unknown field " + go_q(key));
            }
            continue;
        }
        std::string_view go_type;
        if (!go_type_of(key, go_type) || value.kind == Kind::Null) {
            continue; // a struct/map field's value, or Go's null: the field keeps its zero
        }
        // encoding/json's literalStore, for the field's Go type: an int/int64
        // field takes a number whose text strconv.ParseInt reads (64 bits), a
        // uint64 field one strconv.ParseUint(..., 64) reads (no sign at all),
        // a string field a string. Every refusal carries the number's text
        // ("number 1.5", "number -1"); the value is judged from the file's
        // byte text, as Go judges it.
        const std::string field = "Config." + key;
        if (go_type == kString) {
            if (value.kind != Kind::String) {
                return std::unexpected("config loader: parse " + at + ": " +
                                       type_error(value.kind, {}, field, go_type, true));
            }
            continue;
        }
        if (go_type == kStrings) {
            if (value.kind != Kind::Array) {
                return std::unexpected("config loader: parse " + at + ": " +
                                       type_error(value.kind, {}, field, go_type, true));
            }
            // An element's refusal names the index and the element's Go type,
            // and not the struct: "json: cannot unmarshal number into
            // Config.protect.0 of type string" (s9_config.py, number-in-list).
            for (std::size_t i = 0; i < value.items.size(); ++i) {
                const DocValue &item = value.items[i];
                if (item.kind != Kind::String && item.kind != Kind::Null) {
                    return std::unexpected("config loader: parse " + at + ": " +
                                           "json: cannot unmarshal " + json_type_name(item.kind) + " into " +
                                           field + "." + std::to_string(i) + " of type string");
                }
            }
            continue;
        }
        const bool takes = value.kind == Kind::Number &&
                           (go_type == kUint64 ? uint64_takes(value.text) : int64_takes(value.text));
        if (!takes) {
            const std::string_view number = value.kind == Kind::Number ? std::string_view(value.text)
                                                                       : std::string_view();
            return std::unexpected("config loader: parse " + at + ": " + type_error(value.kind, number, field, go_type, true));
        }
    }
    // The struct's values: the document's members decoded into their fields,
    // in file order, LAST wins (encoding/json decodes an object member by
    // member, so a key twice is its later value; measured). A null is no
    // value: Go leaves the field's zero and moves on.
    auto last = [&](std::string_view key) -> const DocValue * {
        const DocValue *found = nullptr;
        for (const auto &[member, value] : object) {
            if (go_fold_equal(member, key) && value.kind != Kind::Null) {
                found = &value; // the later a key appears, the later it wins
            }
        }
        return found;
    };
    ControlConfig cfg;
    cfg.path = at;
    cfg.config_json = std::string(data);
    auto text_of = [&](std::string_view key) {
        const DocValue *v = last(key);
        return v != nullptr && v->kind == Kind::String ? v->text : std::string();
    };
    cfg.root = text_of("root");
    cfg.socket = text_of("socket");
    cfg.state = text_of("state");
    cfg.view = text_of("view");
    cfg.control = text_of("control");
    cfg.projects = text_of("projects");
    cfg.shadow_root = text_of("shadow_root");
    cfg.folders = text_of("folders");
    cfg.fuse_overlayfs = text_of("fuse_overlayfs");
    cfg.previous_log_file = text_of("previous_log_file");
    cfg.log_file = text_of("log_file");
    cfg.user_quota = text_of("user_quota");
    auto strings_of = [&](std::string_view key) {
        std::vector<std::string> out;
        const DocValue *v = last(key);
        if (v != nullptr && v->kind == Kind::Array) {
            for (const DocValue &item : v->items) {
                if (item.kind == Kind::String) {
                    out.push_back(item.text);
                } else if (item.kind == Kind::Null) {
                    out.emplace_back(); // Go decodes a null element into ""
                }
            }
        }
        return out;
    };
    cfg.project_paths = strings_of("project_paths");
    cfg.protect = strings_of("protect");
    cfg.protect_present = last("protect") != nullptr;
    cfg.folders = text_of("folders");
    cfg.fuse_overlayfs = text_of("fuse_overlayfs");
    // A key the file does not name is the struct's zero: config.go declares
    // no tag defaults (600 and 60 are initPipeline's write, not the struct's),
    // and validate judges an unnamed key's zero like any other value
    // (all-missing, s9_config.py).
    auto number_of = [&](std::string_view key) -> int64_t {
        const DocValue *v = last(key);
        return v != nullptr && v->kind == Kind::Number ? int64_value(v->text) : 0;
    };
    auto uint_of = [&](std::string_view key) -> uint64_t {
        const DocValue *v = last(key);
        return v != nullptr && v->kind == Kind::Number ? uint64_value(v->text) : 0;
    };
    cfg.log_max_bytes = number_of("log_max_bytes");
    cfg.service_memory_max_bytes = number_of("service_memory_max_bytes");
    cfg.line_max_bytes = number_of("line_max_bytes");
    cfg.log_keep = number_of("log_keep");
    cfg.migrations_log_max_bytes = number_of("migrations_log_max_bytes");
    cfg.checkpoint_depth = number_of("checkpoint_depth");
    cfg.maintenance_every = number_of("maintenance_every");
    cfg.maintenance_interval_seconds = number_of("maintenance_interval_seconds");
    cfg.maintenance_min_interval_seconds = number_of("maintenance_min_interval_seconds");
    cfg.lock_timeout_seconds = number_of("lock_timeout_seconds");
    cfg.publication_wait_seconds = number_of("publication_wait_seconds");
    cfg.max_clients = number_of("max_clients");
    cfg.max_clients_per_uid = number_of("max_clients_per_uid");
    cfg.read_only_clients = number_of("read_only_clients");
    cfg.readonly_plugin_timeout_seconds = number_of("readonly_plugin_timeout_seconds");
    cfg.sweep_timeout_seconds = number_of("sweep_timeout_seconds");
    cfg.restore_timeout_seconds = number_of("restore_timeout_seconds");
    cfg.reap_interval_seconds = number_of("reap_interval_seconds");
    cfg.request_timeout_seconds = number_of("request_timeout_seconds");
    cfg.cleanup_timeout_seconds = number_of("cleanup_timeout_seconds");
    cfg.min_free_bytes = uint_of("min_free_bytes");
    cfg.max_backend_bytes = uint_of("max_backend_bytes");
    cfg.quota_bytes = uint_of("quota_bytes");
    cfg.default_reservation_bytes = uint_of("default_reservation_bytes");
    cfg.default_worktree_reservation_bytes = uint_of("default_worktree_reservation_bytes");

    if (!validate) {
        return cfg;
    }

    // validate (config.go:300-417), rule by rule in its order.
    std::vector<std::string> problems;
    const std::pair<std::string_view, const std::string *> required[] = {
        {"root", &cfg.root}, {"socket", &cfg.socket}, {"state", &cfg.state}, {"view", &cfg.view}};
    for (const auto &[key, value] : required) {
        if (!absolute(*value)) {
            problems.push_back(std::string(key) + " must be an absolute canonical path other than /, got " +
                               go_q(*value));
        }
    }
    if (!absolute(cfg.control)) {
        problems.push_back("control must be an absolute canonical path other than /, got " + go_q(cfg.control));
    }
    for (const std::string &prefix : cfg.project_paths) {
        if (!absolute(prefix)) {
            problems.push_back("project_paths entry " + go_q(prefix) +
                               " must be an absolute canonical path other than /");
        }
    }
    if (!cfg.projects.empty() && !absolute(cfg.projects)) {
        problems.push_back("projects must be absolute or empty, got " + go_q(cfg.projects));
    }
    if (!cfg.shadow_root.empty() && !absolute(cfg.shadow_root)) {
        problems.push_back("shadow_root must be absolute or empty, got " + go_q(cfg.shadow_root));
    }
    if (!cfg.previous_log_file.empty() && !absolute(cfg.previous_log_file)) {
        problems.push_back("previous_log_file must be absolute or empty, got " + go_q(cfg.previous_log_file));
    }
    if (!cfg.log_file.empty() && !absolute(cfg.log_file)) {
        problems.push_back("log_file must be absolute or empty, got " + go_q(cfg.log_file));
    }
    // config.go:328-345: no configured path may lie inside (or equal) another
    // configured directory. The paths and the directories are Go's two
    // slices, walked in their order, so two problems join in Go's order too
    // (view before root: s9_config.py's view-equals-root).
    {
        const std::pair<std::string_view, const std::string *> all[] = {
            {"root", &cfg.root},     {"state", &cfg.state},     {"view", &cfg.view},       {"socket", &cfg.socket},
            {"log_file", &cfg.log_file}, {"projects", &cfg.projects}, {"control", &cfg.control}};
        const std::pair<std::string_view, const std::string *> dirs[] = {
            {"root", &cfg.root}, {"state", &cfg.state}, {"view", &cfg.view}, {"projects", &cfg.projects}};
        for (const auto &[inner_name, inner] : all) {
            for (const auto &[outer_name, outer] : dirs) {
                if (inner_name == outer_name || inner->empty() || outer->empty()) {
                    continue;
                }
                if (*inner == *outer || inside(*inner, *outer)) {
                    problems.push_back(std::string(inner_name) + " " + go_q(*inner) +
                                       " must not be inside or equal to " + std::string(outer_name) + " " +
                                       go_q(*outer));
                }
            }
        }
    }
    if (cfg.log_max_bytes < 4096) {
        problems.push_back("log_max_bytes must be at least 4096");
    }
    if (cfg.service_memory_max_bytes != 0 && cfg.service_memory_max_bytes < (int64_t{1} << 30)) {
        problems.push_back("service_memory_max_bytes must be at least 1 GiB (0: 16 GiB)");
    }
    if (cfg.line_max_bytes < 0) {
        problems.push_back("line_max_bytes must not be negative (0: default, 1 MiB)");
    }
    if (cfg.log_keep < 1) {
        problems.push_back("log_keep must be at least 1");
    }
    if (cfg.migrations_log_max_bytes < 0) {
        problems.push_back("migrations_log_max_bytes must not be negative (0: default)");
    }
    if (cfg.checkpoint_depth < 2) {
        problems.push_back("checkpoint_depth must be at least 2");
    }
    if (cfg.user_quota != "auto" && cfg.user_quota != "required" && cfg.user_quota != "off") {
        problems.push_back("user_quota must be auto, required or off, got " + go_q(cfg.user_quota));
    }
    if (cfg.maintenance_every < 1) {
        problems.push_back("maintenance_every must be at least 1");
    }
    if (cfg.maintenance_interval_seconds < 0) {
        problems.push_back("maintenance_interval_seconds must not be negative (0: the default, 300)");
    }
    if (cfg.maintenance_min_interval_seconds < 0) {
        problems.push_back("maintenance_min_interval_seconds must not be negative");
    }
    if (cfg.lock_timeout_seconds < 1) {
        problems.push_back("lock_timeout_seconds must be at least 1");
    }
    if (cfg.publication_wait_seconds < 1) {
        problems.push_back("publication_wait_seconds must be at least 1");
    }
    if (cfg.max_clients < 1) {
        problems.push_back("max_clients must be at least 1");
    }
    if (cfg.max_clients_per_uid < 0 || cfg.read_only_clients < 0) {
        problems.push_back("max_clients_per_uid and read_only_clients must not be negative");
    }
    if (cfg.readonly_plugin_timeout_seconds < 0) {
        problems.push_back("readonly_plugin_timeout_seconds must not be negative (0 means 10)");
    }
    if (cfg.sweep_timeout_seconds < 1) {
        problems.push_back("sweep_timeout_seconds must be at least 1");
    }
    if (cfg.restore_timeout_seconds < 0) {
        problems.push_back("restore_timeout_seconds must not be negative (0 means 1800)");
    }
    if (cfg.reap_interval_seconds < 1) {
        problems.push_back("reap_interval_seconds must be at least 1");
    }
    if (cfg.request_timeout_seconds < 1) {
        problems.push_back("request_timeout_seconds must be at least 1");
    }
    if (cfg.cleanup_timeout_seconds < 1) {
        problems.push_back("cleanup_timeout_seconds must be at least 1");
    }
    for (const std::string &name : cfg.protect) {
        if (name.empty()) {
            problems.push_back("protect must not contain empty names");
        }
    }
    if (!problems.empty()) {
        std::string joined;
        for (const std::string &problem : problems) {
            if (!joined.empty()) {
                joined += "; ";
            }
            joined += problem;
        }
        return std::unexpected("config loader: " + at + ": " + joined);
    }
    return cfg;
}

std::expected<ControlConfig, std::string> decode_control_config(std::string_view data) {
    // fsReadMain uses json.Unmarshal for RawMessage Config, not Decoder.Decode:
    // unlike a request stream it rejects trailing values and reports an empty
    // input as "unexpected end of JSON input".
    DocValue document;
    std::string error;
    if (!parse_document(data, document, error)) {
        return std::unexpected(error);
    }
    auto decoded = parse_control_config("", data, false, false);
    if (!decoded) {
        constexpr std::string_view prefix = "config loader: parse : ";
        std::string error = decoded.error();
        if (error.starts_with(prefix)) {
            error.erase(0, prefix.size());
        }
        return std::unexpected(error);
    }
    return decoded;
}

std::expected<ControlConfig, std::string> load_control_config(const std::string &path) {
    std::string at = path;
    if (at.empty()) {
        at = sysx::get_env("BUILD_SNAPSHOTTER_CONFIG");
    }
    if (at.empty()) {
        // config.go:243: a usage error, exit 2.
        return std::unexpected("no config: pass -config or set $BUILD_SNAPSHOTTER_CONFIG (create one with `init`)");
    }
    int err = 0;
    const std::string data = read_file(at, err);
    if (err != 0) {
        // os.ReadFile returns an *os.PathError whose Error includes operation
        // and pathname. Go's syscall.Errno.Error supplies the lowercase text.
        return std::unexpected("config loader: read " + at + ": open " + at + ": " + go_errno_text(err));
    }
    return parse_control_config(at, data);
}

} // namespace ws

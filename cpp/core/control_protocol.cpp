// SPDX-License-Identifier: GPL-2.0-or-later
//
// See control_protocol.hpp. The JSON syntax errors are encoding/json's scanner
// (go1.27.1 scanner.go) for a byte that is wrong, and "unexpected end of JSON
// input" when the value is unfinished — that is what Unmarshal returned for
// the truncated inputs measured on 2026-12-14, not the scanner's eof() text.

#include "core/control_protocol.hpp"

#include <fcntl.h>
#include <limits.h>
#include <sys/random.h>
#include <unistd.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <regex>

#include "core/json_go.hpp"

namespace ws::control {
namespace {

constexpr int kClientClip = 64;
constexpr int kScanError = -1;
constexpr int kParseObjectKey = 0;
constexpr int kParseObjectValue = 1;
constexpr int kParseArrayValue = 2;
constexpr int kMaxNesting = 10000;

enum class Step {
    BeginValue,
    BeginStringOrEmpty,
    BeginString,
    BeginValueOrEmpty,
    EndValue,
    EndTop,
    InString,
    InStringEsc,
    InStringEscU,
    InStringEscU1,
    InStringEscU12,
    InStringEscU123,
    Neg,
    State0,
    State1,
    Dot,
    Dot0,
    E,
    ESign,
    E0,
    T,
    Tr,
    Tru,
    F,
    Fa,
    Fal,
    Fals,
    N,
    Nu,
    Nul,
    Error,
};

bool is_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string quote_char(unsigned char c) {
    if (c == '\'') {
        return "'\\''";
    }
    if (c == '"') {
        return "'\"'";
    }
    if (c == '\\') {
        return "'\\\\'";
    }
    if (c == '\n') {
        return "'\\n'";
    }
    if (c == '\r') {
        return "'\\r'";
    }
    if (c == '\t') {
        return "'\\t'";
    }
    if (c >= 0x20 && c < 0x7f) {
        return std::string("'") + static_cast<char>(c) + "'";
    }
    char buf[16];
    std::snprintf(buf, sizeof buf, "'\\x%02x'", c);
    return buf;
}

struct Scanner {
    Step step = Step::BeginValue;
    std::vector<int> parse;
    bool end_top = false;
    std::string err;

    void fail(unsigned char c, const char *context) {
        step = Step::Error;
        err = "invalid character " + quote_char(c) + " " + context;
    }

    int push(unsigned char c, int state) {
        parse.push_back(state);
        if (static_cast<int>(parse.size()) <= kMaxNesting) {
            return 0;
        }
        fail(c, "exceeded max depth");
        return kScanError;
    }

    void pop() {
        parse.pop_back();
        if (parse.empty()) {
            step = Step::EndTop;
            end_top = true;
        } else {
            step = Step::EndValue;
        }
    }

    int end_value(unsigned char c);
    int begin_value(unsigned char c);
    int on(unsigned char c);
};

int Scanner::end_value(unsigned char c) {
    if (parse.empty()) {
        step = Step::EndTop;
        end_top = true;
        if (!is_space(c)) {
            fail(c, "after top-level value");
        }
        return 0;
    }
    if (is_space(c)) {
        step = Step::EndValue;
        return 0;
    }
    switch (parse.back()) {
    case kParseObjectKey:
        if (c == ':') {
            parse.back() = kParseObjectValue;
            step = Step::BeginValue;
            return 0;
        }
        fail(c, "after object key");
        return kScanError;
    case kParseObjectValue:
        if (c == ',') {
            parse.back() = kParseObjectKey;
            step = Step::BeginString;
            return 0;
        }
        if (c == '}') {
            pop();
            return 0;
        }
        fail(c, "after object key:value pair");
        return kScanError;
    case kParseArrayValue:
        if (c == ',') {
            step = Step::BeginValue;
            return 0;
        }
        if (c == ']') {
            pop();
            return 0;
        }
        fail(c, "after array element");
        return kScanError;
    default:
        fail(c, "");
        return kScanError;
    }
}

int Scanner::begin_value(unsigned char c) {
    if (is_space(c)) {
        return 0;
    }
    switch (c) {
    case '{':
        step = Step::BeginStringOrEmpty;
        return push(c, kParseObjectKey);
    case '[':
        step = Step::BeginValueOrEmpty;
        return push(c, kParseArrayValue);
    case '"':
        step = Step::InString;
        return 0;
    case '-':
        step = Step::Neg;
        return 0;
    case '0':
        step = Step::State0;
        return 0;
    case 't':
        step = Step::T;
        return 0;
    case 'f':
        step = Step::F;
        return 0;
    case 'n':
        step = Step::N;
        return 0;
    default:
        break;
    }
    if (c >= '1' && c <= '9') {
        step = Step::State1;
        return 0;
    }
    fail(c, "looking for beginning of value");
    return kScanError;
}

int Scanner::on(unsigned char c) {
    if (step == Step::Error) {
        return kScanError;
    }
    switch (step) {
    case Step::BeginValue:
        return begin_value(c);
    case Step::BeginValueOrEmpty:
        if (is_space(c)) {
            return 0;
        }
        if (c == ']') {
            return end_value(c);
        }
        return begin_value(c);
    case Step::BeginStringOrEmpty:
        if (is_space(c)) {
            return 0;
        }
        if (c == '}') {
            parse.back() = kParseObjectValue;
            return end_value(c);
        }
        step = Step::BeginString;
        return on(c);
    case Step::BeginString:
        if (is_space(c)) {
            return 0;
        }
        if (c == '"') {
            step = Step::InString;
            return 0;
        }
        fail(c, "looking for beginning of object key string");
        return kScanError;
    case Step::EndValue:
        return end_value(c);
    case Step::EndTop:
        if (!is_space(c)) {
            fail(c, "after top-level value");
        }
        return 0;
    case Step::InString:
        if (c == '"') {
            step = Step::EndValue;
            return 0;
        }
        if (c == '\\') {
            step = Step::InStringEsc;
            return 0;
        }
        if (c < 0x20) {
            fail(c, "in string literal");
            return kScanError;
        }
        return 0;
    case Step::InStringEsc:
        switch (c) {
        case 'b':
        case 'f':
        case 'n':
        case 'r':
        case 't':
        case '\\':
        case '/':
        case '"':
            step = Step::InString;
            return 0;
        case 'u':
            step = Step::InStringEscU;
            return 0;
        default:
            fail(c, "in string escape code");
            return kScanError;
        }
    case Step::InStringEscU:
    case Step::InStringEscU1:
    case Step::InStringEscU12:
    case Step::InStringEscU123:
        if (std::isxdigit(c) != 0) {
            if (step == Step::InStringEscU123) {
                step = Step::InString;
            } else if (step == Step::InStringEscU) {
                step = Step::InStringEscU1;
            } else if (step == Step::InStringEscU1) {
                step = Step::InStringEscU12;
            } else {
                step = Step::InStringEscU123;
            }
            return 0;
        }
        fail(c, "in \\u hexadecimal character escape");
        return kScanError;
    case Step::Neg:
        if (c == '0') {
            step = Step::State0;
            return 0;
        }
        if (c >= '1' && c <= '9') {
            step = Step::State1;
            return 0;
        }
        fail(c, "in numeric literal");
        return kScanError;
    case Step::State1:
        if (c >= '0' && c <= '9') {
            return 0;
        }
        step = Step::State0;
        return on(c);
    case Step::State0:
        if (c == '.') {
            step = Step::Dot;
            return 0;
        }
        if (c == 'e' || c == 'E') {
            step = Step::E;
            return 0;
        }
        return end_value(c);
    case Step::Dot:
        if (c >= '0' && c <= '9') {
            step = Step::Dot0;
            return 0;
        }
        fail(c, "after decimal point in numeric literal");
        return kScanError;
    case Step::Dot0:
        if (c >= '0' && c <= '9') {
            return 0;
        }
        if (c == 'e' || c == 'E') {
            step = Step::E;
            return 0;
        }
        return end_value(c);
    case Step::E:
        if (c == '+' || c == '-') {
            step = Step::ESign;
            return 0;
        }
        step = Step::ESign;
        return on(c);
    case Step::ESign:
        if (c >= '0' && c <= '9') {
            step = Step::E0;
            return 0;
        }
        // scanner.go has one sentence for a number it cannot finish, after
        // the exponent's sign included ("invalid character ']' in numeric
        // literal"): the phrase is not state-specific.
        fail(c, "in numeric literal");
        return kScanError;
    case Step::E0:
        if (c >= '0' && c <= '9') {
            return 0;
        }
        return end_value(c);
    case Step::T:
        if (c == 'r') {
            step = Step::Tr;
            return 0;
        }
        fail(c, "in literal true (expecting 'r')");
        return kScanError;
    case Step::Tr:
        if (c == 'u') {
            step = Step::Tru;
            return 0;
        }
        fail(c, "in literal true (expecting 'u')");
        return kScanError;
    case Step::Tru:
        if (c == 'e') {
            step = Step::EndValue;
            return 0;
        }
        fail(c, "in literal true (expecting 'e')");
        return kScanError;
    case Step::F:
        if (c == 'a') {
            step = Step::Fa;
            return 0;
        }
        fail(c, "in literal false (expecting 'a')");
        return kScanError;
    case Step::Fa:
        if (c == 'l') {
            step = Step::Fal;
            return 0;
        }
        fail(c, "in literal false (expecting 'l')");
        return kScanError;
    case Step::Fal:
        if (c == 's') {
            step = Step::Fals;
            return 0;
        }
        fail(c, "in literal false (expecting 's')");
        return kScanError;
    case Step::Fals:
        if (c == 'e') {
            step = Step::EndValue;
            return 0;
        }
        fail(c, "in literal false (expecting 'e')");
        return kScanError;
    case Step::N:
        if (c == 'u') {
            step = Step::Nu;
            return 0;
        }
        fail(c, "in literal null (expecting 'u')");
        return kScanError;
    case Step::Nu:
        if (c == 'l') {
            step = Step::Nul;
            return 0;
        }
        fail(c, "in literal null (expecting 'l')");
        return kScanError;
    case Step::Nul:
        if (c == 'l') {
            step = Step::EndValue;
            return 0;
        }
        fail(c, "in literal null (expecting 'l')");
        return kScanError;
    case Step::Error:
        return kScanError;
    }
    return kScanError;
}

// Unmarshal's visible syntax error. A wrong byte keeps the scanner's text. An
// unfinished value is "unexpected end of JSON input", including a literal the
// scanner would finish by feeding a space and then reject (measured: "tru").
std::string syntax_error(std::string_view text) {
    Scanner s;
    for (unsigned char c : text) {
        s.on(c);
        if (!s.err.empty()) {
            return s.err;
        }
    }
    if (s.end_top) {
        return {};
    }
    Scanner finished = s;
    finished.on(' ');
    if (finished.end_top && finished.err.empty()) {
        return {};
    }
    return "unexpected end of JSON input";
}

const char *kind_name(json::Value::Kind kind) {
    switch (kind) {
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

std::string type_error(const char *what, const char *field, const char *type) {
    return std::string("json: cannot unmarshal ") + what + " into Go struct field controlRequest." +
           field + " of type " + type;
}

const json::Value *last_field(const json::Value &object, std::string_view key) {
    const json::Value *found = nullptr;
    if (!object.is_object()) {
        return nullptr;
    }
    for (const auto &field : object.object()) {
        if (field.first == key) {
            found = &field.second;
        }
    }
    return found;
}

bool full_match(const std::string &pattern, std::string_view text) {
    try {
        return std::regex_match(text.begin(), text.end(), std::regex(pattern, std::regex::ECMAScript));
    } catch (const std::regex_error &) {
        return false;
    }
}

std::string clip_client(std::string_view text) {
    if (text.size() <= static_cast<std::size_t>(kClientClip)) {
        return std::string(text);
    }
    std::size_t n = kClientClip;
    while (n > 0 && (static_cast<unsigned char>(text[n]) & 0xc0) == 0x80) {
        --n;
    }
    return std::string(text.substr(0, n)) + "...(" + std::to_string(text.size() - n) + " more bytes)";
}

std::string format_extras(const std::vector<int> &extra) {
    std::string out = "[";
    for (std::size_t i = 0; i < extra.size(); ++i) {
        if (i != 0) {
            out.push_back(' ');
        }
        out += std::to_string(extra[i]);
    }
    out.push_back(']');
    return out;
}

const std::string kAllowed =
    "up down ps config logs explain project status list head sweep folder";

const std::string kProject = "^[a-z0-9][a-z0-9-]{0,63}$";
const std::string kOid = "^([0-9a-f]{40}|[0-9a-f]{64})$";
const std::string kFd3 = "^3$";
const std::string kFd4 = "^4$";
const std::string kFd5 = "^5$";
const std::string kKind = "^(git|overlay)$";
const std::string kDigits = "^[0-9]+$";
const std::string kSha = "^[0-9a-f]{64}$";
const std::string kRequestId = "^[0-9a-f]{12}$";
const std::string kSnapshot = "^[A-Za-z0-9][A-Za-z0-9._-]{0,200}$";
const std::string kFolderId = "^[a-z0-9][a-z0-9-]{0,47}$";
const std::string kFolderOp = "^(create|release|ls|rechain|status|undelete|lease|unlease)$";
const std::string kPid = "^[1-9][0-9]{0,9}$";
const std::string kLabel = "^[A-Za-z0-9._:@/-]{1,128}$";

enum class Positional { None, Logs, Explain, Sweep, Folder };

struct Schema {
    std::vector<std::string> bools;
    std::vector<std::pair<std::string, std::string>> values;
    std::vector<std::string> needs;
    std::vector<int> extra;
    std::vector<std::string> fd_flags;
    Positional positional = Positional::None;
};

const Schema *schema_for(std::string_view command) {
    static const Schema kUp{{},
                            {{"file-fd", kFd3},
                             {"objects-fd", kFd4},
                             {"modules-fd", kFd5},
                             {"tip", kOid},
                             {"kind", kKind},
                             {"tar-fd", kFd4},
                             {"tar-bytes", kDigits},
                             {"tar-sha256", kSha}},
                            {"file-fd"},
                            {1, 2, 3, 4},
                            {},
                            Positional::None};
    static const Schema kDown{{"purge"}, {{"project", kProject}}, {"project"}, {}, {}, Positional::None};
    static const Schema kEmpty{};
    static const Schema kConfig{{}, {{"project", kProject}}, {}, {}, {}, Positional::None};
    static const Schema kLogs{{"full-argv"}, {{"project", kProject}}, {}, {}, {}, Positional::Logs};
    static const Schema kExplain{{"full-argv"}, {}, {}, {}, {}, Positional::Explain};
    static const Schema kStatus{{"json"}, {}, {}, {}, {}, Positional::None};
    static const Schema kList{{"usage"}, {}, {}, {}, {}, Positional::None};
    static const Schema kSweep{{}, {}, {}, {}, {}, Positional::Sweep};
    static const Schema kFolder{{"json"},
                                {{"op", kFolderOp},
                                 {"project", kProject},
                                 {"id", kFolderId},
                                 {"base", kOid},
                                 {"objects-fd", kFd3},
                                 {"pid", kPid},
                                 {"label", kLabel}},
                                {"op"},
                                {0, 1, 2},
                                {"objects-fd"},
                                Positional::Folder};
    if (command == "up") {
        return &kUp;
    }
    if (command == "down") {
        return &kDown;
    }
    if (command == "ps" || command == "head") {
        return &kEmpty;
    }
    if (command == "config" || command == "project") {
        return &kConfig;
    }
    if (command == "logs") {
        return &kLogs;
    }
    if (command == "explain") {
        return &kExplain;
    }
    if (command == "status") {
        return &kStatus;
    }
    if (command == "list") {
        return &kList;
    }
    if (command == "sweep") {
        return &kSweep;
    }
    if (command == "folder") {
        return &kFolder;
    }
    return nullptr;
}

bool contains_name(const std::vector<std::string> &names, std::string_view name) {
    for (const std::string &one : names) {
        if (one == name) {
            return true;
        }
    }
    return false;
}

const std::string *value_pattern(const Schema &schema, std::string_view name) {
    for (const auto &pair : schema.values) {
        if (pair.first == name) {
            return &pair.second;
        }
    }
    return nullptr;
}

bool folder_path_ok(std::string_view path) {
    if (path.empty() || path.size() > 1024) {
        return false;
    }
    const auto first = static_cast<unsigned char>(path[0]);
    if (first == '/' || first < 0x20 || first == '-') {
        return false;
    }
    for (unsigned char c : path) {
        if (c < 0x20) {
            return false;
        }
    }
    return true;
}

std::string folder_paths_impl(const std::vector<std::string> &args) {
    if (args.size() > 64) {
        return "at most 64 paths, got " + std::to_string(args.size());
    }
    for (const std::string &path : args) {
        if (!folder_path_ok(path)) {
            return "path " + go_quote(clip_client(path)) + " must be relative and must not start with '-'";
        }
        std::size_t begin = 0;
        while (begin <= path.size()) {
            const std::size_t slash = path.find('/', begin);
            const std::string part = path.substr(begin, slash == std::string::npos ? std::string::npos : slash - begin);
            if (part.empty() || part == "." || part == "..") {
                return "path " + go_quote(clip_client(path)) + " has an empty, '.' or '..' component";
            }
            if (slash == std::string::npos) {
                break;
            }
            begin = slash + 1;
        }
    }
    return {};
}

std::string positional(Positional kind, const std::string &command, const std::vector<std::string> &args) {
    switch (kind) {
    case Positional::None:
        if (!args.empty()) {
            return command + " takes no arguments through the control socket (not allowed)";
        }
        return {};
    case Positional::Logs:
        if (args.size() > 1 || (args.size() == 1 && !full_match(kRequestId, args[0]))) {
            return command + ": takes at most one request id (12 hex digits) (not allowed through the control socket)";
        }
        return {};
    case Positional::Explain:
        if (args.size() != 1 || !(full_match(kRequestId, args[0]) || full_match(kOid, args[0]))) {
            return command +
                   ": takes one request id (12 hex digits), or one full commit id (not allowed through the control socket)";
        }
        return {};
    case Positional::Sweep:
        if (args.size() > 64) {
            return command + ": expects 0 to 64 root arguments, got " + std::to_string(args.size()) +
                   " (not allowed through the control socket)";
        }
        for (const std::string &arg : args) {
            if (!full_match(kSnapshot, arg)) {
                return command + ": root " + go_quote(clip_client(arg)) + " must match " + kSnapshot +
                       " (not allowed through the control socket)";
            }
        }
        return {};
    case Positional::Folder: {
        const std::string why = folder_paths(args);
        if (!why.empty()) {
            return command + ": " + why + " (not allowed through the control socket)";
        }
        return {};
    }
    }
    return {};
}

std::string json_string_array(const json::Value &value, const char *field, std::vector<std::string> &out) {
    if (value.is_null()) {
        return {};
    }
    if (!value.is_array()) {
        return type_error(kind_name(value.kind()), field, "[]string");
    }
    for (std::size_t i = 0; i < value.array().size(); ++i) {
        const json::Value &item = value.array()[i];
        if (item.kind() != json::Value::Kind::String) {
            return "json: cannot unmarshal " + std::string(kind_name(item.kind())) + " into controlRequest." +
                   field + "." + std::to_string(i) + " of type string";
        }
        out.push_back(item.str());
    }
    return {};
}

} // namespace

std::string folder_paths(const std::vector<std::string> &args) {
    return folder_paths_impl(args);
}

std::string go_quote(std::string_view text) {
    std::string out = "\"";
    for (std::size_t i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        if (c == '\n') {
            out += "\\n";
            ++i;
            continue;
        }
        if (c == '\r') {
            out += "\\r";
            ++i;
            continue;
        }
        if (c == '\t') {
            out += "\\t";
            ++i;
            continue;
        }
        if (c < 0x20 || c == 0x7f) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\x%02x", c);
            out += buf;
            ++i;
            continue;
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        // fmt's %q renders the Unicode line separators as Go escapes.
        if (c == 0xE2 && i + 2 < text.size() && static_cast<unsigned char>(text[i + 1]) == 0x80 &&
            (static_cast<unsigned char>(text[i + 2]) == 0xA8 || static_cast<unsigned char>(text[i + 2]) == 0xA9)) {
            out += static_cast<unsigned char>(text[i + 2]) == 0xA8 ? "\\u2028" : "\\u2029";
            i += 3;
            continue;
        }
        // fmt's %q escapes an invalid UTF-8 byte; raw bytes would later become
        // U+FFFD when slog's JSON handler encodes the enclosing message.
        const auto continuation = [](unsigned char byte) { return (byte & 0xC0) == 0x80; };
        int width = 0;
        if (c >= 0xC2 && c <= 0xDF && i + 1 < text.size() && continuation(static_cast<unsigned char>(text[i + 1]))) {
            width = 2;
        } else if (c >= 0xE0 && c <= 0xEF && i + 2 < text.size() && continuation(static_cast<unsigned char>(text[i + 1])) &&
                   continuation(static_cast<unsigned char>(text[i + 2]))) {
            width = 3;
        } else if (c >= 0xF0 && c <= 0xF4 && i + 3 < text.size() && continuation(static_cast<unsigned char>(text[i + 1])) &&
                   continuation(static_cast<unsigned char>(text[i + 2])) && continuation(static_cast<unsigned char>(text[i + 3]))) {
            width = 4;
        }
        if (width == 0) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\x%02x", c);
            out += buf;
            ++i;
            continue;
        }
        out.append(text.substr(i, static_cast<std::size_t>(width)));
        i += static_cast<std::size_t>(width);
    }
    out.push_back('"');
    return out;
}

std::string marshal_reply(const Reply &reply) {
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("exit", json::Value::integer(reply.exit_code));
    if (!reply.error.empty()) {
        fields.emplace_back("error", json::Value::string(reply.error));
    }
    if (!reply.request.empty()) {
        fields.emplace_back("request", json::Value::string(reply.request));
    }
    return json::Value::object(std::move(fields)).dump();
}

std::expected<Request, std::string> parse_request(std::string_view line) {
    const std::string syntax = syntax_error(line);
    if (!syntax.empty()) {
        return std::unexpected("parse request: " + syntax);
    }
    auto parsed = json::parse(line);
    if (!parsed) {
        return std::unexpected("parse request: " + parsed.error());
    }
    if (!parsed->is_object()) {
        return std::unexpected("parse request: json: cannot unmarshal " + std::string(kind_name(parsed->kind())) +
                               " into Go value of type engine.controlRequest");
    }
    Request req;
    if (const json::Value *argv = last_field(*parsed, "argv")) {
        if (const std::string err = json_string_array(*argv, "argv", req.argv); !err.empty()) {
            return std::unexpected("parse request: " + err);
        }
    }
    if (const json::Value *quiet = last_field(*parsed, "quiet")) {
        if (quiet->is_null()) {
            req.quiet = false;
        } else if (quiet->kind() != json::Value::Kind::Bool) {
            return std::unexpected("parse request: " + type_error(kind_name(quiet->kind()), "quiet", "bool"));
        } else {
            req.quiet = quiet->boolean();
        }
    }
    if (const json::Value *tips = last_field(*parsed, "tips")) {
        if (const std::string err = json_string_array(*tips, "tips", req.tips); !err.empty()) {
            return std::unexpected("parse request: " + err);
        }
    }
    return req;
}

std::string check_request(const std::vector<std::string> &argv, int extra) {
    if (argv.empty()) {
        return "empty request";
    }
    const Schema *schema = schema_for(argv[0]);
    if (schema == nullptr) {
        return "command " + go_quote(clip_client(argv[0])) +
               " is not allowed through the control socket (allowed: " + kAllowed +
               "); operators run it as the service user with -config";
    }
    bool extra_ok = false;
    if (schema->extra.empty()) {
        extra_ok = extra == 0;
    } else {
        for (int allowed : schema->extra) {
            if (allowed == extra) {
                extra_ok = true;
            }
        }
    }
    if (!extra_ok) {
        return argv[0] + " through the control socket takes " + format_extras(schema->extra) +
               " descriptors after stdio, got " + std::to_string(extra) + " (not allowed)";
    }
    std::vector<std::string> seen;
    std::vector<std::string> args(argv.begin() + 1, argv.end());
    while (!args.empty() && args[0].starts_with("-")) {
        const std::string arg = args[0];
        args.erase(args.begin());
        std::string name = arg;
        if (name.starts_with("-")) {
            name.erase(0, 1);
        }
        if (name.starts_with("-")) {
            name.erase(0, 1);
        }
        if (name.empty()) {
            return argv[0] + ": \"--\" is not allowed here through the control socket";
        }
        const std::string *pattern = value_pattern(*schema, name);
        if (contains_name(schema->bools, name)) {
            // A bool flag takes no value (daemon.go:156).
        } else if (pattern != nullptr) {
            if (args.empty() || !full_match(*pattern, args[0])) {
                return argv[0] + ": -" + name + " needs a value matching " + *pattern + " (not allowed otherwise)";
            }
            args.erase(args.begin());
        } else {
            return argv[0] + ": flag " + go_quote(clip_client(arg)) + " is not allowed through the control socket";
        }
        if (contains_name(seen, name)) {
            return argv[0] + ": -" + name + " given twice (not allowed)";
        }
        seen.push_back(name);
    }
    for (const std::string &need : schema->needs) {
        if (!contains_name(seen, need)) {
            return argv[0] + " requires -" + need + " (not allowed without it)";
        }
    }
    if (!schema->fd_flags.empty()) {
        int n = 0;
        for (const std::string &name : schema->fd_flags) {
            if (contains_name(seen, name)) {
                ++n;
            }
        }
        if (n != extra) {
            return argv[0] + ": " + std::to_string(extra) + " descriptors sent for " + std::to_string(n) +
                   " descriptor flags (not allowed)";
        }
    }
    return positional(schema->positional, argv[0], args);
}

bool read_only_command(std::string_view command) {
    return command == "status" || command == "ps" || command == "logs" || command == "config" || command == "list" ||
           command == "head" || command == "project";
}

std::string new_request_id() {
    unsigned char bytes[6] = {};
    if (::getrandom(bytes, sizeof bytes, 0) != static_cast<ssize_t>(sizeof bytes)) {
        const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd < 0 || ::read(fd, bytes, sizeof bytes) != static_cast<ssize_t>(sizeof bytes)) {
            if (fd >= 0) {
                ::close(fd);
            }
            std::abort();
        }
        ::close(fd);
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string id(12, '0');
    for (int i = 0; i < 6; ++i) {
        id[static_cast<std::size_t>(i * 2)] = kHex[bytes[i] >> 4];
        id[static_cast<std::size_t>(i * 2 + 1)] = kHex[bytes[i] & 0xf];
    }
    return id;
}

bool is_live_socket(std::string_view path) {
    if (path == kLiveSocket) {
        return true;
    }
    char resolved[PATH_MAX];
    if (::realpath(std::string(path).c_str(), resolved) == nullptr) {
        return false;
    }
    return std::string_view(resolved) == kLiveSocket;
}

std::string busy_unread_uid(unsigned uid, int held, int cap) {
    return "busy: uid " + std::to_string(uid) + " has " + std::to_string(held) +
           " connections whose request is not read yet (max_clients_per_uid=" + std::to_string(cap) +
           " per uid); retry";
}

std::string busy_unread_total(int held) {
    return "busy: " + std::to_string(held) +
           " connections whose request is not read yet (max_clients + read_only_clients); retry";
}

std::string busy_running_uid(unsigned uid, int held, int cap) {
    return "busy: uid " + std::to_string(uid) + " runs " + std::to_string(held) +
           " requests (max_clients_per_uid=" + std::to_string(cap) + " per uid); retry";
}

std::string busy_running_total(int held) {
    return "busy: " + std::to_string(held) + " requests are running (max_clients); retry";
}

} // namespace ws::control

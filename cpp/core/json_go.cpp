// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/json_go.hpp"

#include <cctype>
#include <cstdio>
#include <exception>
#include <string>

namespace ws::json {
namespace {

void append_hex4(std::string &out, unsigned code) {
    char buf[8];
    std::snprintf(buf, sizeof buf, "\\u%04x", code);
    out.append(buf);
}

// UTF-8 encoding of one code point, as Go's utf8.EncodeRune. A surrogate
// passed in by the caller is already the replacement code point.
void append_utf8(std::string &out, unsigned cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else {
        out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
}

void append_replacement(std::string &out) { out.append("\xef\xbf\xbd"); }

// Four hex digits at AT decoded as a UTF-16 code unit; false when they are
// not all hex or lie past the input.
bool hex4_at(std::string_view in, std::size_t at, unsigned &out) {
    if (at + 4 > in.size()) {
        return false;
    }
    unsigned cp = 0;
    for (std::size_t k = 0; k < 4; ++k) {
        const char h = in[at + k];
        cp <<= 4;
        if (h >= '0' && h <= '9') {
            cp |= static_cast<unsigned>(h - '0');
        } else if (h >= 'a' && h <= 'f') {
            cp |= static_cast<unsigned>(h - 'a' + 10);
        } else if (h >= 'A' && h <= 'F') {
            cp |= static_cast<unsigned>(h - 'A' + 10);
        } else {
            return false;
        }
    }
    out = cp;
    return true;
}

// utf8.DecodeRune: the width of a well-formed UTF-8 sequence at AT (shortest
// encoding, scalar value, at most U+10FFFF), else 1 for a malformed byte.
std::size_t utf8_rune_width(std::string_view in, std::size_t at) {
    const auto lead = static_cast<unsigned char>(in[at]);
    std::size_t need = 0;
    if ((lead & 0xe0) == 0xc0) {
        need = 2;
    } else if ((lead & 0xf0) == 0xe0) {
        need = 3;
    } else if ((lead & 0xf8) == 0xf0) {
        need = 4;
    }
    if (need == 0 || at + need > in.size()) {
        return 1;
    }
    char32_t cp = lead & (need == 2 ? 0x1f : need == 3 ? 0x0f : 0x07);
    for (std::size_t k = 1; k < need; ++k) {
        const auto next = static_cast<unsigned char>(in[at + k]);
        if ((next & 0xc0) != 0x80) {
            return 1;
        }
        cp = (cp << 6) | (next & 0x3f);
    }
    if ((need == 2 && cp < 0x80) || (need == 3 && cp < 0x800) || (need == 4 && cp < 0x10000) ||
        (cp >= 0xd800 && cp <= 0xdfff) || cp > 0x10ffff) {
        return 1;
    }
    return need;
}

// encoding/json appendString, HTML escaping on (the default). U+2028 and
// U+2029 are escaped too: Go does that so a document is safe in a <script>.
void append_string(std::string &out, std::string_view s) {
    out.push_back('"');
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        if (c == '\b') {
            out.append("\\b");
            ++i;
            continue;
        }
        if (c == '\f') {
            out.append("\\f");
            ++i;
            continue;
        }
        if (c == '\n') {
            out.append("\\n");
            ++i;
            continue;
        }
        if (c == '\r') {
            out.append("\\r");
            ++i;
            continue;
        }
        if (c == '\t') {
            out.append("\\t");
            ++i;
            continue;
        }
        if (c < 0x20 || c == '<' || c == '>' || c == '&') {
            append_hex4(out, c);
            ++i;
            continue;
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        // One UTF-8 sequence, emitted raw unless it is U+2028 or U+2029.
        std::size_t need = 0;
        char32_t cp = 0;
        if ((c & 0xe0) == 0xc0 && i + 1 < s.size()) {
            need = 2;
            cp = c & 0x1f;
        } else if ((c & 0xf0) == 0xe0 && i + 2 < s.size()) {
            need = 3;
            cp = c & 0x0f;
        } else if ((c & 0xf8) == 0xf0 && i + 3 < s.size()) {
            need = 4;
            cp = c & 0x07;
        }
        bool ok = need != 0;
        for (std::size_t k = 1; ok && k < need; ++k) {
            const auto cont = static_cast<unsigned char>(s[i + k]);
            if ((cont & 0xc0) != 0x80) {
                ok = false;
                break;
            }
            cp = (cp << 6) | (cont & 0x3f);
        }
        if (!ok) {
            append_hex4(out, c);
            ++i;
            continue;
        }
        if (cp == 0x2028 || cp == 0x2029) {
            append_hex4(out, static_cast<unsigned>(cp));
        } else {
            out.append(s.substr(i, need));
        }
        i += need;
    }
    out.push_back('"');
}

struct Parser {
    std::string_view in;
    std::size_t i = 0;
    std::string error;

    explicit Parser(std::string_view text) : in(text) {}

    bool fail(const char *why) {
        error = "json: byte " + std::to_string(i) + ": " + why;
        return false;
    }

    void skip_ws() {
        while (i < in.size() &&
               (in[i] == ' ' || in[i] == '\t' || in[i] == '\n' || in[i] == '\r')) {
            ++i;
        }
    }

    bool parse_value(Value &out);

    bool parse_string(std::string &out) {
        if (i >= in.size() || in[i] != '"') {
            return fail("expected a string");
        }
        ++i;
        out.clear();
        while (i < in.size()) {
            const char c = in[i];
            if (c == '"') {
                ++i;
                return true;
            }
            if (c == '\\') {
                if (i + 1 >= in.size()) {
                    return fail("truncated escape");
                }
                const char e = in[++i];
                ++i;
                switch (e) {
                case '"':
                case '\\':
                case '/':
                    out.push_back(e);
                    break;
                case 'b':
                    out.push_back('\b');
                    break;
                case 'f':
                    out.push_back('\f');
                    break;
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                case 'u': {
                    if (i + 4 > in.size()) {
                        return fail("truncated \\u escape");
                    }
                    unsigned cp = 0;
                    if (!hex4_at(in, i, cp)) {
                        // Report at the offending digit, as the old loop did.
                        for (std::size_t k = 0; k < 4; ++k) {
                            i++;
                            const char h = in[i - 1];
                            if (!((h >= '0' && h <= '9') || (h >= 'a' && h <= 'f') || (h >= 'A' && h <= 'F'))) {
                                break;
                            }
                        }
                        return fail("bad \\u hex");
                    }
                    i += 4;
                    // utf16.DecodeRune, as Go's unquoteBytes applies it: a
                    // high surrogate followed by a \u low halves combines into
                    // one code point; any other surrogate half becomes U+FFFD
                    // and a following escape stays for the next iteration.
                    if (cp >= 0xd800 && cp <= 0xdfff) {
                        unsigned low = 0;
                        if (cp <= 0xdbff && i + 6 <= in.size() && in[i] == '\\' && in[i + 1] == 'u' &&
                            hex4_at(in, i + 2, low) && low >= 0xdc00 && low <= 0xdfff) {
                            cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                            i += 6;
                        } else {
                            cp = 0xfffd;
                        }
                    }
                    append_utf8(out, cp);
                    break;
                }
                default:
                    return fail("unknown escape");
                }
                continue;
            }
            const auto u = static_cast<unsigned char>(c);
            if (u < 0x20) {
                return fail("raw control character in a string");
            }
            if (u < 0x80) {
                out.push_back(c);
                ++i;
                continue;
            }
            // Raw bytes: Go's unquoteBytes coerces each malformed byte to one
            // U+FFFD (utf8.DecodeRune width 1) and keeps well-formed sequences.
            const std::size_t width = utf8_rune_width(in, i);
            if (width == 1) {
                append_replacement(out);
            } else {
                out.append(in.substr(i, width));
            }
            i += width;
        }
        return fail("unterminated string");
    }

    bool parse_number(Value &out) {
        const std::size_t start = i;
        if (i < in.size() && in[i] == '-') {
            ++i;
        }
        if (i >= in.size() || !std::isdigit(static_cast<unsigned char>(in[i]))) {
            return fail("expected a digit");
        }
        if (in[i] == '0' && i + 1 < in.size() && std::isdigit(static_cast<unsigned char>(in[i + 1]))) {
            return fail("leading zero");
        }
        while (i < in.size() && std::isdigit(static_cast<unsigned char>(in[i]))) {
            ++i;
        }
        if (i < in.size() && in[i] == '.') {
            ++i;
            const std::size_t fraction = i;
            while (i < in.size() && std::isdigit(static_cast<unsigned char>(in[i]))) {
                ++i;
            }
            if (i == fraction) {
                return fail("expected a digit after decimal point");
            }
        }
        if (i < in.size() && (in[i] == 'e' || in[i] == 'E')) {
            ++i;
            if (i < in.size() && (in[i] == '+' || in[i] == '-')) {
                ++i;
            }
            const std::size_t exponent = i;
            while (i < in.size() && std::isdigit(static_cast<unsigned char>(in[i]))) {
                ++i;
            }
            if (i == exponent) {
                return fail("expected an exponent digit");
            }
        }
        const std::string digits(in.substr(start, i - start));
        if (digits.find_first_of(".eE") != std::string::npos) {
            out = Value::number(digits);
            return true;
        }
        // JSON documents can contain numbers outside int64 (a uint64 past
        // int64, or a negative magnitude past int64 min) in fields an
        // individual helper does not consume. Keep those exact numeric tokens
        // instead of rejecting the entire document; a typed consumer judges
        // the text, as encoding/json does for an int field.
        bool out_of_int64 = false;
        if (digits.front() == '-') {
            const std::string_view magnitude = std::string_view(digits).substr(1);
            out_of_int64 = magnitude.size() > 19 ||
                           (magnitude.size() == 19 && magnitude > "9223372036854775808");
        } else {
            out_of_int64 = digits.size() > 19 || (digits.size() == 19 && digits > "9223372036854775807");
        }
        if (out_of_int64) {
            out = Value::number(digits);
            return true;
        }
        try {
            std::size_t used = 0;
            const long long v = std::stoll(digits, &used, 10);
            if (used != digits.size()) {
                return fail("integer did not fit");
            }
            out = Value::integer(static_cast<int64_t>(v));
            return true;
        } catch (const std::exception &) {
            return fail("integer out of int64 range");
        }
    }
};

bool Parser::parse_value(Value &out) {
    skip_ws();
    if (i >= in.size()) {
        return fail("expected a value");
    }
    const char c = in[i];
    if (c == 'n') {
        if (in.substr(i, 4) != "null") {
            return fail("expected null");
        }
        i += 4;
        out = Value::null();
        return true;
    }
    if (c == 't') {
        if (in.substr(i, 4) != "true") {
            return fail("expected true");
        }
        i += 4;
        out = Value::boolean(true);
        return true;
    }
    if (c == 'f') {
        if (in.substr(i, 5) != "false") {
            return fail("expected false");
        }
        i += 5;
        out = Value::boolean(false);
        return true;
    }
    if (c == '"') {
        std::string s;
        if (!parse_string(s)) {
            return false;
        }
        out = Value::string(std::move(s));
        return true;
    }
    if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
        return parse_number(out);
    }
    if (c == '[') {
        ++i;
        std::vector<Value> items;
        skip_ws();
        if (i < in.size() && in[i] == ']') {
            ++i;
            out = Value::array(std::move(items));
            return true;
        }
        for (;;) {
            Value item;
            if (!parse_value(item)) {
                return false;
            }
            items.push_back(std::move(item));
            skip_ws();
            if (i < in.size() && in[i] == ',') {
                ++i;
                continue;
            }
            if (i < in.size() && in[i] == ']') {
                ++i;
                out = Value::array(std::move(items));
                return true;
            }
            return fail("expected ',' or ']'");
        }
    }
    if (c == '{') {
        ++i;
        std::vector<std::pair<std::string, Value>> fields;
        skip_ws();
        if (i < in.size() && in[i] == '}') {
            ++i;
            out = Value::object(std::move(fields));
            return true;
        }
        for (;;) {
            skip_ws();
            std::string key;
            if (!parse_string(key)) {
                return false;
            }
            skip_ws();
            if (i >= in.size() || in[i] != ':') {
                return fail("expected ':'");
            }
            ++i;
            Value item;
            if (!parse_value(item)) {
                return false;
            }
            fields.emplace_back(std::move(key), std::move(item));
            skip_ws();
            if (i < in.size() && in[i] == ',') {
                ++i;
                continue;
            }
            if (i < in.size() && in[i] == '}') {
                ++i;
                out = Value::object(std::move(fields));
                return true;
            }
            return fail("expected ',' or '}'");
        }
    }
    return fail("expected a value");
}

void dump_into(std::string &out, const Value &v) {
    switch (v.kind()) {
    case Value::Kind::Null:
        out.append("null");
        return;
    case Value::Kind::Bool:
        out.append(v.boolean() ? "true" : "false");
        return;
    case Value::Kind::Int:
        out.append(v.number_text());
        return;
    case Value::Kind::String:
        append_string(out, v.str());
        return;
    case Value::Kind::Array: {
        out.push_back('[');
        bool first = true;
        for (const Value &item : v.array()) {
            if (!first) {
                out.push_back(',');
            }
            first = false;
            dump_into(out, item);
        }
        out.push_back(']');
        return;
    }
    case Value::Kind::Object: {
        out.push_back('{');
        bool first = true;
        for (const auto &field : v.object()) {
            if (!first) {
                out.push_back(',');
            }
            first = false;
            append_string(out, field.first);
            out.push_back(':');
            dump_into(out, field.second);
        }
        out.push_back('}');
        return;
    }
    }
}

void indent_newline(std::string &out, std::string_view prefix, std::string_view indent, int depth) {
    out.push_back('\n');
    out.append(prefix);
    for (int i = 0; i < depth; ++i) {
        out.append(indent);
    }
}

// encoding/json Indent of a value, not of a byte stream: empty containers stay
// on one line, a colon gains one space, and a nested value is indented one
// step deeper than its parent. The same bytes MarshalIndent emits for the
// compact dump of this value.
void indent_into(std::string &out, const Value &v, std::string_view prefix, std::string_view indent, int depth) {
    switch (v.kind()) {
    case Value::Kind::Null:
        out.append("null");
        return;
    case Value::Kind::Bool:
        out.append(v.boolean() ? "true" : "false");
        return;
    case Value::Kind::Int:
        out.append(std::to_string(v.integer()));
        return;
    case Value::Kind::String:
        append_string(out, v.str());
        return;
    case Value::Kind::Array: {
        if (v.array().empty()) {
            out.append("[]");
            return;
        }
        out.push_back('[');
        for (std::size_t i = 0; i < v.array().size(); ++i) {
            indent_newline(out, prefix, indent, depth + 1);
            indent_into(out, v.array()[i], prefix, indent, depth + 1);
            if (i + 1 != v.array().size()) {
                out.push_back(',');
            }
        }
        indent_newline(out, prefix, indent, depth);
        out.push_back(']');
        return;
    }
    case Value::Kind::Object: {
        if (v.object().empty()) {
            out.append("{}");
            return;
        }
        out.push_back('{');
        for (std::size_t i = 0; i < v.object().size(); ++i) {
            indent_newline(out, prefix, indent, depth + 1);
            append_string(out, v.object()[i].first);
            out.append(": ");
            indent_into(out, v.object()[i].second, prefix, indent, depth + 1);
            if (i + 1 != v.object().size()) {
                out.push_back(',');
            }
        }
        indent_newline(out, prefix, indent, depth);
        out.push_back('}');
        return;
    }
    }
}

} // namespace

Value Value::null() { return Value{}; }

Value Value::boolean(bool v) {
    Value out;
    out.kind_ = Kind::Bool;
    out.bool_ = v;
    return out;
}

Value Value::integer(int64_t v) {
    Value out;
    out.kind_ = Kind::Int;
    out.int_ = v;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%lld", static_cast<long long>(v));
    out.number_ = buf;
    return out;
}

Value Value::number(std::string text) {
    Value out;
    out.kind_ = Kind::Int;
    out.number_ = std::move(text);
    return out;
}

Value Value::string(std::string v) {
    Value out;
    out.kind_ = Kind::String;
    out.string_ = std::move(v);
    return out;
}

Value Value::array(std::vector<Value> v) {
    Value out;
    out.kind_ = Kind::Array;
    out.array_ = std::move(v);
    return out;
}

Value Value::strings(const std::vector<std::string> &v) {
    std::vector<Value> items;
    items.reserve(v.size());
    for (const std::string &s : v) {
        items.push_back(string(s));
    }
    return array(std::move(items));
}

Value Value::object(std::vector<std::pair<std::string, Value>> v) {
    Value out;
    out.kind_ = Kind::Object;
    out.object_ = std::move(v);
    return out;
}

const Value *Value::field(std::string_view key) const {
    if (kind_ != Kind::Object) {
        return nullptr;
    }
    for (const auto &f : object_) {
        if (f.first == key) {
            return &f.second;
        }
    }
    return nullptr;
}

std::string Value::dump() const {
    std::string out;
    dump_into(out, *this);
    return out;
}

std::string Value::dump_indent(std::string_view prefix, std::string_view indent) const {
    std::string out;
    indent_into(out, *this, prefix, indent, 0);
    return out;
}

std::expected<Value, std::string> parse(std::string_view text) {
    Parser p(text);
    Value v;
    if (!p.parse_value(v)) {
        return std::unexpected(p.error);
    }
    p.skip_ws();
    if (p.i != p.in.size()) {
        p.fail("trailing junk after the value");
        return std::unexpected(p.error);
    }
    return v;
}

} // namespace ws::json

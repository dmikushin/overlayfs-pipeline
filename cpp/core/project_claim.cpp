// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine git_source.go claim (762-843): the claim path, what
// a project file claims, the reader (JSON array of directories, the legacy
// worktree refusal), the scan over <projects>/*.claim, the overlap refusal
// and the write through atomic_write under the projects lock.

#include "core/project_claim.hpp"

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdint>
#include <optional>

#include "core/json_go.hpp"
#include "core/lock.hpp"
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

// Go's os.MkdirAll(dir, 0700): the mode is applied before umask.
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

// filepath.Base: the last element, "/" for the root, "." for an empty path.
std::string file_base(std::string_view path) {
    if (path.empty()) {
        return ".";
    }
    const std::size_t end = path.find_last_not_of('/');
    if (end == std::string_view::npos) {
        return "/";
    }
    const std::size_t slash = path.find_last_of('/', end);
    const std::size_t start = slash == std::string_view::npos ? 0 : slash + 1;
    return std::string(path.substr(start, end - start + 1));
}

// The byte length of the UTF-8 sequence starting at S[I]: N when S[I..I+N) is
// one complete sequence, 0 when it is an incomplete or invalid one.
std::size_t utf8_len(std::string_view s, std::size_t i) {
    const auto c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
        return 1;
    }
    std::size_t need = 0;
    std::uint32_t cp = 0;
    if ((c & 0xe0) == 0xc0) {
        need = 2;
        cp = c & 0x1fu;
    } else if ((c & 0xf0) == 0xe0) {
        need = 3;
        cp = c & 0x0fu;
    } else if ((c & 0xf8) == 0xf0) {
        need = 4;
        cp = c & 0x07u;
    } else {
        return 0;
    }
    if (i + need > s.size()) {
        return 0;
    }
    for (std::size_t k = 1; k < need; ++k) {
        const auto cont = static_cast<unsigned char>(s[i + k]);
        if ((cont & 0xc0) != 0x80) {
            return 0;
        }
        cp = (cp << 6) | (cont & 0x3fu);
    }
    if ((need == 2 && cp < 0x80) || (need == 3 && cp < 0x800) || (need == 4 && cp < 0x10000) ||
        cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) {
        return 0;
    }
    return need;
}

// strings.ToValidUTF8(s, "\uFFFD"): each run of invalid bytes becomes ONE
// replacement character, not one per byte.
std::string to_valid_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const std::size_t n = utf8_len(s, i);
        if (n != 0) {
            out.append(s.substr(i, n));
            i += n;
            continue;
        }
        out.append("\xef\xbf\xbd");
        ++i;
        while (i < s.size() && utf8_len(s, i) == 0) {
            ++i;
        }
    }
    return out;
}

// jsonSize (project.go:205): the bytes S takes inside a JSON string
// (encoding/json escapes quotes, backslashes, controls, '<', '>' and '&').
std::size_t json_size(std::string_view s) {
    const std::string quoted = json::Value::string(std::string(s)).dump();
    return quoted.size() - 2;
}

// cutJSON (project.go:191): the longest prefix whose JSON size is <= N, cut
// on a rune boundary after invalid sequences became U+FFFD.
std::string cut_json(std::string_view s, std::size_t n) {
    const std::string valid = to_valid_utf8(s);
    std::size_t size = 0;
    std::size_t i = 0;
    while (i < valid.size()) {
        const std::size_t rune = utf8_len(valid, i);
        size += json_size(std::string_view(valid).substr(i, rune));
        if (size > n) {
            return valid.substr(0, i);
        }
        i += rune;
    }
    return valid;
}

// cutUTF8 (argv.go:291-302): the valid form of S, or its longest prefix of at
// most N bytes ending on a rune start. A valid form shorter than N is returned
// whole, which is why the caller must not index it at N.
std::string cut_utf8(std::string_view s, std::size_t n) {
    const std::string valid = to_valid_utf8(s);
    if (valid.size() <= n) {
        return valid;
    }
    while (n > 0 && (static_cast<unsigned char>(valid[n]) & 0xc0) == 0x80) {
        --n;
    }
    return valid.substr(0, n);
}

// Go's %q for a string (fmt/format.go): the whole value quoted, an ordinary
// printable rune as itself, ' and " escaped inside double quotes (which is
// none, for these entries), and Go's own escapes for \a \b \f \n \r \t \v \\,
// \xXX for other bytes below 0x20 and 0x7f, and U+00A0 and above as \uXXXX
// (or \UXXXXXXXX past the BMP). Measured on go1.27.1.
std::string go_quote(std::string_view s) {
    std::string out = "\"";
    for (std::size_t i = 0; i < s.size();) {
        const std::size_t n = utf8_len(s, i);
        if (n == 0) {
            out += "\\x";
            char buf[3];
            std::snprintf(buf, sizeof buf, "%02x", static_cast<unsigned char>(s[i]));
            out += buf;
            ++i;
            continue;
        }
        const auto c = static_cast<unsigned char>(s[i]);
        if (n > 1) {
            // Decode the rune: the valid form of this sequence is itself.
            char32_t cp = n == 2 ? (c & 0x1fu) : n == 3 ? (c & 0x0fu) : (c & 0x07u);
            for (std::size_t k = 1; k < n; ++k) {
                cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3fu);
            }
            char buf[16];
            if (cp > 0xffff) {
                std::snprintf(buf, sizeof buf, "\\U%08x", static_cast<unsigned>(cp));
            } else {
                std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(cp));
            }
            out += buf;
            i += n;
            continue;
        }
        switch (c) {
        case '\a': out += "\\a"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        case '\v': out += "\\v"; break;
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        default:
            if (c >= 0x20 && c < 0x7f) {
                out.push_back(static_cast<char>(c));
            } else {
                char buf[5];
                std::snprintf(buf, sizeof buf, "\\x%02x", c);
                out += buf;
            }
        }
        ++i;
    }
    out.push_back('"');
    return out;
}

// The decoder of parse_claim: a port of encoding/json's checkValid plus the
// one `literalStore` case a []string takes. It walks the ORIGINAL bytes in
// order, as Go's scanner does, so the error it reports is the first one Go
// reports. Every message is go1.27.1's text, measured in
// internal/engine/format_corpus_test.go's claim_legacy_test.go neighbourhood:
// see cpp/tests/project_claim_test.cpp, which pins each one.
class ClaimDecoder {
public:
    explicit ClaimDecoder(std::string_view text) : s_(text) {}

    /// The claim, or Go's error text.
    std::expected<std::vector<std::string>, std::string> run() {
        skip_ws();
        if (at_end()) {
            return err("unexpected end of JSON input");
        }
        std::vector<std::string> dirs;
        if (peek() == '[') {
            ++i_;
            if (!array(dirs)) {
                return std::unexpected(error_);
            }
        } else if (s_.substr(i_, 4) == "null") {
            // json.Unmarshal of null into a slice leaves a nil slice: no error.
            i_ += 4;
        } else {
            // Not an array: Go decodes the value's kind first, then refuses the
            // whole of it, which is reported the same as an element's.
            const std::string_view start = s_.substr(i_);
            std::optional<std::string> type;
            if (value_type(start, type) && type) {
                return err("json: cannot unmarshal " + *type + " into Go value of type []string");
            }
            return std::unexpected(error_);
        }
        skip_ws();
        if (!at_end()) {
            return err("invalid character " + quoted_char(i_) + " after top-level value");
        }
        if (bad_) {
            return err("json: cannot unmarshal " + bad_type_ + " into ." + std::to_string(bad_index_) +
                       " of type string");
        }
        return dirs;
    }

private:
    bool at_end() const { return i_ >= s_.size(); }
    char peek() const { return s_[i_]; }

    void skip_ws() {
        while (!at_end() && (peek() == ' ' || peek() == '\t' || peek() == '\n' || peek() == '\r')) {
            ++i_;
        }
    }

    std::expected<std::vector<std::string>, std::string> err(std::string text) {
        error_ = std::move(text);
        return std::unexpected(error_);
    }

    // Go's scanner: at end of input every unfinished construct is this one
    // message, so a truncated document never names a character.
    bool unfinished() {
        error_ = "unexpected end of JSON input";
        return false;
    }

    // Go's scanner quotes the offending byte with %q of a one-byte string:
    // 'x' for a printable ASCII byte, '\n' for an escape, '\xff' otherwise,
    // and the whole (multi-byte) character as %q for a rune above ASCII.
    std::string quoted_char(std::size_t at) const {
        if (at >= s_.size()) {
            return "''";
        }
        // encoding/json's quoteChar (scanner.go:600), verbatim: the two quote
        // bytes have their own forms, everything else is strconv.Quote's body
        // inside single quotes. For a byte >= 0x80 strconv.Quote of the
        // one-byte string emits \xXX (the byte is not valid UTF-8 alone), so
        // that path needs no rune decoding.
        const auto c = static_cast<unsigned char>(s_[at]);
        if (c == '\'') {
            return "'\\''";
        }
        if (c == '"') {
            return "'\"'";
        }
        const std::string quoted = go_quote(s_.substr(at, 1));
        return "'" + quoted.substr(1, quoted.size() - 2) + "'";
    }

    bool bad_char(std::string_view where) {
        error_ = "invalid character " + quoted_char(i_) + " " + std::string(where);
        return false;
    }

    // isSpace in encoding/json: the four JSON whitespace bytes only.
    static bool space(unsigned char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

    // scanArray elements of a []string: strings are stored, every other value
    // is scanned for validity and its type is remembered for the first one the
    // slice cannot take. A later bad element does not replace the first.
    bool array(std::vector<std::string> &dirs) {
        std::size_t index = 0;
        skip_ws();
        if (at_end()) {
            return unfinished();
        }
        if (peek() == ']') {
            ++i_;
            return true; // an empty literal is an empty (not nil) slice
        }
        for (;;) {
            string_slot_.clear();
            is_string_ = false;
            is_null_ = false;
            skip_ws();
            std::optional<std::string> type;
            if (!value(type)) {
                return false;
            }
            if (is_null_) {
                is_string_ = true; // "" : the slice element a null decodes to
            }
            if (!bad_ && !is_string_) {
                bad_ = true;
                bad_index_ = index;
                bad_type_ = *type;
            }
            if (!bad_ && is_string_) {
                dirs.push_back(std::move(string_slot_));
            }
            ++index;
            skip_ws();
            if (at_end()) {
                return unfinished();
            }
            const char c = peek();
            if (c == ',') {
                ++i_;
                continue;
            }
            if (c == ']') {
                ++i_;
                return true;
            }
            return bad_char("after array element");
        }
    }

    // value scans one complete JSON value. A string's text lands in
    // string_slot_ with is_string_ set; every other kind sets TYPE.
    bool value(std::optional<std::string> &type) {
        is_null_ = false;
        is_string_ = false;
        skip_ws();
        if (at_end()) {
            return unfinished();
        }
        switch (peek()) {
        case '"':
            type = "string";
            is_string_ = true;
            return str(string_slot_);
        case '[':
            type = "array";
            return skip_array();
        case '{':
            type = "object";
            return skip_object();
        case 't':
            type = "bool";
            return literal("true");
        case 'f':
            type = "bool";
            return literal("false");
        case 'n':
            // A null VALUE: json.Unmarshal into a string leaves "" and no
            // error (measured: ["a",null] gives {"a",""}), so no type is set
            // and the element is taken as an empty string. The top level's
            // null is special-cased in run(), before any of this.
            type = "null";
            is_null_ = true;
            return literal("null");
        default:
            // checkValid requires a digit or '-' here: it is a number's start
            // or the "looking for beginning of value" refusal. Go does not go
            // through scanNumber, which is why the message is that one.
            if (peek() == '-' || digit()) {
                type = "number";
                return number();
            }
            return bad_char("looking for beginning of value");
        }
    }

    bool literal(std::string_view word) {
        for (char c : word) {
            if (at_end()) {
                return unfinished();
            }
            if (peek() != c) {
                // Measured: Go writes the literal bare and the expected byte
                // with %q of a rune: "in literal true (expecting 'e')".
                return bad_char("in literal " + std::string(word) + " (expecting '" + std::string(1, c) + "')");
            }
            ++i_;
        }
        return true;
    }

    bool digit() const { return !at_end() && peek() >= '0' && peek() <= '9'; }

    // Number grammar of encoding/json's scanner, with its wording for a
    // character that cannot continue the literal.
    bool number() {
        if (peek() == '-') {
            ++i_;
            if (at_end()) {
                return unfinished();
            }
        }
        if (peek() == '0') {
            ++i_;
        } else if (digit()) {
            while (digit()) {
                ++i_;
            }
        } else {
            return bad_char("in numeric literal");
        }
        // Go's scanNumber resumes its loop after each of these and names the
        // stopping byte "in numeric literal" (measured: "[1.]" and "[1ex]").
        // A '.' stops the first segment and Go's scanNumber routine resumes
        // there (its rescanCode label), so a byte it cannot use is named after
        // that loop: measured, "[1.]" is "']' in numeric literal" and
        // "[1ex]" is "'x' in numeric literal".
        if (std::getenv("WS_CLAIM_DEBUG") != nullptr) {
            std::fprintf(stderr, "number: at %zu of %zu, peek=%d\n", i_, s_.size(),
                         at_end() ? -1 : static_cast<int>(peek()));
        }
        if (!at_end() && peek() == '.') {
            ++i_;
            while (digit()) {
                ++i_;
            }
            if (!at_end() && (peek() == 'e' || peek() == 'E')) {
                ++i_;
                if (!at_end() && (peek() == '+' || peek() == '-')) {
                    ++i_;
                }
                while (digit()) {
                    ++i_;
                }
            }
            return true;
        }
        // Without a fraction the exponent is read by the same runtime routine
        // (the case 'e' arm), which a '.' before it would have rejected.
        if (!at_end() && (peek() == 'e' || peek() == 'E')) {
            ++i_;
            while (digit()) {
                ++i_;
            }
        }
        return true;
    }

    // A string, decoded into OUT. Invalid UTF-8 and lone surrogates become
    // U+FFFD, as encoding/json's unquoteBytes leaves them.
    bool str(std::string &out) {
        ++i_; // the opening quote
        for (;;) {
            if (at_end()) {
                return unfinished();
            }
            const auto c = static_cast<unsigned char>(peek());
            if (c == '"') {
                ++i_;
                return true;
            }
            if (c == '\\') {
                if (!escape(out)) {
                    return false;
                }
                continue;
            }
            if (c < 0x20) {
                return bad_char("in string");
            }
            const std::size_t n = utf8_len(s_, i_);
            if (n == 0) {
                out.append("\xef\xbf\xbd");
                ++i_;
                continue;
            }
            out.append(s_.substr(i_, n));
            i_ += n;
        }
    }

    bool escape(std::string &out) {
        // Go's position: the backslash is at I; the next byte is the escape.
        ++i_;
        if (at_end()) {
            return unfinished();
        }
        const char e = peek();
        switch (e) {
        case '"': out.push_back('"'); ++i_; return true;
        case '\\': out.push_back('\\'); ++i_; return true;
        case '/': out.push_back('/'); ++i_; return true;
        case 'b': out.push_back('\b'); ++i_; return true;
        case 'f': out.push_back('\f'); ++i_; return true;
        case 'n': out.push_back('\n'); ++i_; return true;
        case 'r': out.push_back('\r'); ++i_; return true;
        case 't': out.push_back('\t'); ++i_; return true;
        case 'u': {
            const std::size_t start = i_ - 1; // the backslash
            ++i_;
            std::uint32_t cp = 0;
            bool ok = true;
            for (int k = 0; k < 4; ++k) {
                if (at_end()) {
                    return unfinished();
                }
                const char h = peek();
                std::uint32_t v = 0;
                if (h >= '0' && h <= '9') {
                    v = static_cast<std::uint32_t>(h - '0');
                } else if (h >= 'a' && h <= 'f') {
                    v = static_cast<std::uint32_t>(h - 'a' + 10);
                } else if (h >= 'A' && h <= 'F') {
                    v = static_cast<std::uint32_t>(h - 'A' + 10);
                } else {
                    ok = false;
                    break;
                }
                cp = (cp << 4) | v;
                ++i_;
            }
            if (!ok) {
                // Go quotes from the backslash: four bytes, cut at the closing
                // quote. Measured: `"\u12"` gives `\u12"]`.
                std::size_t end = start;
                while (end < s_.size() && end < start + 4 && s_[end] != '"') {
                    ++end;
                }
                // Go quotes with %q of a rune in BACKQUOTES: `\u12"]`.
                error_ = "invalid escape sequence `" + std::string(s_.substr(start, end)) + "` in string";
                return false;
            }
            append_rune(out, cp);
            return true;
        }
        default:
            // Measured: `\q`, two bytes, in backquotes.
            error_ = "invalid escape sequence `" + std::string(s_.substr(i_ - 1, 2)) + "` in string";
            return false;
        }
    }

    // append_rune: a surrogate half becomes U+FFFD, as Go's unquoteBytes does.
    static void append_rune(std::string &out, std::uint32_t cp) {
        if (cp >= 0xd800 && cp <= 0xdfff) {
            out.append("\xef\xbf\xbd");
            return;
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else {
            out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        }
    }

    // A nested array or object: scanned for validity only, its elements not
    // kept. The wording of every refusal is the scanner's.
    bool skip_array() {
        ++i_;
        skip_ws();
        if (at_end()) {
            return unfinished();
        }
        if (peek() == ']') {
            ++i_;
            return true;
        }
        for (;;) {
            std::optional<std::string> inner;
            if (!value(inner)) {
                return false;
            }
            skip_ws();
            if (at_end()) {
                return unfinished();
            }
            if (peek() == ',') {
                ++i_;
                continue;
            }
            if (peek() == ']') {
                ++i_;
                return true;
            }
            return bad_char("after array element");
        }
    }

    bool skip_object() {
        ++i_;
        skip_ws();
        if (at_end()) {
            return unfinished();
        }
        if (peek() == '}') {
            ++i_;
            return true;
        }
        for (;;) {
            skip_ws();
            if (at_end()) {
                return unfinished();
            }
            if (peek() != '"') {
                return bad_char("looking for beginning of object key string");
            }
            std::string key;
            if (!str(key)) {
                return false;
            }
            skip_ws();
            if (at_end()) {
                return unfinished();
            }
            if (peek() != ':') {
                return bad_char("after object key");
            }
            ++i_;
            std::optional<std::string> inner;
            if (!value(inner)) {
                return false;
            }
            skip_ws();
            if (at_end()) {
                return unfinished();
            }
            if (peek() == ',') {
                ++i_;
                continue;
            }
            if (peek() == '}') {
                ++i_;
                return true;
            }
            return bad_char("after object key:value pair");
        }
    }

    // value_type classifies the value at I without moving I: used for a
    // document whose top level is not an array, which Go scans whole first.
    bool value_type(std::string_view start, std::optional<std::string> &type) {
        ClaimDecoder probe(start);
        std::optional<std::string> t;
        if (!probe.value(t)) {
            error_ = probe.error_;
            return false;
        }
        type = t;
        return true;
    }

    std::string_view s_;
    std::size_t i_ = 0;
    std::string error_;
    std::string string_slot_;
    bool is_string_ = false;
    /// The value just scanned was a null literal, which a string element
    /// takes as "".
    bool is_null_ = false;
    bool bad_ = false;
    std::size_t bad_index_ = 0;
    std::string bad_type_;
};

} // namespace

std::string clean_path(std::string_view path) {
    if (path.empty()) {
        return ".";
    }
    const bool rooted = path.front() == '/';
    std::vector<std::string_view> parts;
    std::size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') {
            ++i;
        }
        const std::size_t start = i;
        while (i < path.size() && path[i] != '/') {
            ++i;
        }
        if (i == start) {
            continue;
        }
        const std::string_view part = path.substr(start, i - start);
        if (part == ".") {
            continue;
        }
        if (part == "..") {
            if (!parts.empty() && parts.back() != "..") {
                parts.pop_back();
                continue;
            }
            if (rooted) {
                continue; // "/.." is "/"
            }
        }
        parts.push_back(part);
    }
    std::string out;
    if (rooted) {
        out.push_back('/');
    }
    for (std::size_t k = 0; k < parts.size(); ++k) {
        if (k != 0) {
            out.push_back('/');
        }
        out.append(parts[k]);
    }
    if (out.empty()) {
        return rooted ? "/" : ".";
    }
    return out;
}

std::string clip_client(std::string_view text) {
    // clipClient (argv.go:284-289): the length test is on the ORIGINAL string,
    // and "more bytes" counts the ORIGINAL length minus the cut's length.
    if (text.size() <= kClientClip) {
        return std::string(text);
    }
    const std::string cut = cut_utf8(text, kClientClip);
    return cut + "...(" + std::to_string(text.size() - cut.size()) + " more bytes)";
}

std::string claim_path(const Layout &layout, std::string_view name) {
    return join_path(layout.projects, std::string(name) + ".claim");
}

std::vector<std::string> claim_claims(std::string_view path) {
    if (path.empty()) {
        return {};
    }
    return {clean_path(path)};
}

std::string claim_body(const std::vector<std::string> &mine) {
    // claims() returns a nil slice for a project with no path, and
    // json.Marshal writes a nil slice as `null` (measured on go1.27.1).
    if (mine.empty()) {
        return "null";
    }
    return json::Value::strings(mine).dump();
}

bool overlaps_dir(std::string_view a, std::string_view b) {
    if (a == b) {
        return true;
    }
    return a.starts_with(std::string(b) + "/") || b.starts_with(std::string(a) + "/");
}

std::string join_problems(const std::vector<std::string> &problems) {
    std::string out;
    std::size_t size = 0;
    std::size_t listed = 0;
    for (const std::string &problem : problems) {
        std::size_t cost = json_size(problem) + (listed > 0 ? 2u : 0u);
        if (listed == kMaxProblems || (listed > 0 && size + cost > kProblemsBudget)) {
            break;
        }
        std::string text = problem;
        if (listed == 0 && cost > kProblemsBudget) {
            // One problem may quote several clipped values (a path, a root,
            // a pattern): the first is listed cut to the budget.
            static constexpr std::string_view kCut = "...(cut)";
            text = cut_json(problem, kProblemsBudget - kCut.size()) + std::string(kCut);
            cost = json_size(text);
        }
        if (listed > 0) {
            out += "; ";
        }
        out += text;
        size += cost;
        ++listed;
    }
    if (problems.size() > listed) {
        out += "; and " + std::to_string(problems.size() - listed) + " more";
    }
    return out;
}

std::expected<std::vector<std::string>, std::string> parse_claim(std::string_view text) {
    return ClaimDecoder(text).run();
}

std::expected<ClaimFile, IoError> read_claim(std::string_view path) {
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (!data) {
        return fail(data.error());
    }
    auto parsed = parse_claim(*data);
    if (!parsed) {
        return fail(EINVAL, "up: read the claim " + std::string(path) + ": " + parsed.error());
    }
    ClaimFile out;
    out.base = file_base(path);
    out.dirs = std::move(*parsed);
    for (const std::string &entry : out.dirs) {
        if (entry.starts_with(kLegacyWorktreeClaimPrefix)) {
            // "holds %q": the whole entry, not the clip (claim_legacy_test.go
            // checks the entry appears verbatim).
            return fail(EINVAL, "up: the claim " + out.base + " holds " + go_quote(entry) +
                                    ", an entry of the retired worktree mode; no command writes it any "
                                    "more: remove that entry from the file (it names no directory a project "
                                    "may claim), then run up again");
        }
    }
    return out;
}

std::expected<std::vector<ClaimFile>, IoError> list_claims(const Layout &layout) {
    std::vector<ClaimFile> out;
    if (layout.projects.empty()) {
        return out; // filepath.Glob of an empty pattern matches nothing
    }
    auto entries = ovl::sys::stdfs::read_dir(layout.projects);
    if (!entries) {
        // filepath.Glob reports no error for an unreadable directory: it
        // matches nothing (measured on go1.27.1 for a <projects> that is a
        // regular file, ENOTDIR). The up then fails at the write, as in Go.
        return out;
    }
    std::vector<std::string> paths;
    static constexpr std::string_view kSuffix = ".claim";
    for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
        // filepath.Match's '*' matches a leading dot: measured on go1.27.1,
        // <dir>/*.claim matches ".hidden.claim".
        if (entry.name.size() <= kSuffix.size() ||
            entry.name.compare(entry.name.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
            continue;
        }
        paths.push_back(entry.path);
    }
    // Glob returns the matches in lexical order.
    std::sort(paths.begin(), paths.end());
    for (const std::string &path : paths) {
        auto claim = read_claim(path);
        if (!claim) {
            return std::unexpected(claim.error());
        }
        out.push_back(std::move(*claim));
    }
    return out;
}

std::expected<std::vector<std::string>, IoError> claim_overlaps(
    const std::vector<std::string> &mine, const std::vector<ClaimFile> &claimed,
    const std::vector<ClaimedProject> &js, std::string_view project) {
    std::vector<ClaimFile> all = claimed;
    for (const ClaimedProject &recorded : js) {
        const std::string base = recorded.first + ".claim";
        const bool present = std::any_of(all.begin(), all.end(),
                                         [&base](const ClaimFile &f) { return f.base == base; });
        if (!present) {
            all.push_back(ClaimFile{base, recorded.second});
        }
    }
    std::vector<std::string> problems;
    for (const ClaimFile &other : all) {
        std::string other_name = other.base;
        static constexpr std::string_view kSuffix = ".claim";
        if (other_name.ends_with(kSuffix)) {
            other_name.resize(other_name.size() - kSuffix.size());
        }
        if (other_name == project) {
            continue;
        }
        for (const std::string &dir : mine) {
            for (const std::string &their : other.dirs) {
                if (overlaps_dir(dir, their)) {
                    problems.push_back(clip_client(dir) + " overlaps the claim of project " +
                                       clip_client(other_name) + ": " + clip_client(their));
                }
            }
        }
    }
    return problems;
}

std::expected<void, IoError> claim(const Layout &layout, const std::vector<ClaimedProject> &js,
                                   std::string_view project, std::string_view path,
                                   std::chrono::milliseconds lock_timeout) {
    const std::string locks = join_path(layout.state, "locks");
    if (auto made = mkdir_all_0700(locks); !made) {
        return std::unexpected(made.error());
    }
    auto lock = ovl::sys::stdfs::open(join_path(locks, "projects.lock"), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (!lock) {
        return fail(lock.error(), "open projects lock: " + ovl::sys::stdfs::io_error_text(lock.error()));
    }
    if (auto held = lock_within(lock->as_raw_fd(), LockMode::Exclusive, lock_timeout, "projects",
                                join_path(locks, "projects.lock"));
        !held) {
        return std::unexpected(held.error());
    }
    auto claimed = list_claims(layout);
    if (!claimed) {
        return std::unexpected(claimed.error());
    }
    const std::vector<std::string> mine = claim_claims(path);
    auto problems = claim_overlaps(mine, *claimed, js, project);
    if (!problems) {
        return std::unexpected(problems.error());
    }
    if (!problems->empty()) {
        return fail(EINVAL, "up: " + join_problems(*problems));
    }
    const std::string body = claim_body(mine);
    if (auto wrote = atomic_write(claim_path(layout, project), body); !wrote) {
        // atomic_write reports the bare errno; Go's os.CreateTemp returns
        // *PathError, so the up reports "open <dir>/.<base>-<digits>: ...".
        // Measured on go1.27.1 with <projects> a regular file:
        // "open .../.demo.claim-931453568: not a directory".
        const std::string path_at = claim_path(layout, project);
        const std::string dir = path_at.substr(0, path_at.rfind('/'));
        return fail(wrote.error().errno_value,
                    "open " + dir + "/." + std::string(project) + ".claim-" + std::string(kTempDigits, '0') + ": " +
                        ovl::sys::stdfs::io_error_text(wrote.error().errno_value));
    }
    return {};
}

} // namespace ws

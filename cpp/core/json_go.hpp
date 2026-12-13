// SPDX-License-Identifier: GPL-2.0-or-later
//
// A compact encoding/json for the journal documents (Go's encoding/json
// Marshal/Unmarshal, the bytes tests/formats records). Field order is the
// order the caller inserts object keys: a Go struct emits fields in
// declaration order, a Go map emits keys sorted. No spaces. Strings use
// Go's default HTML escaping (& < >), \u2028/\u2029 (escaped unconditionally,
// as Go does) and \u00XX for bytes below 0x20.
// Numbers are integers, never doubles: a folder stamp is 18 digits, past
// the exact range of IEEE-754 binary64.

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ws::json {

class Value {
public:
    enum class Kind { Null, Bool, Int, String, Array, Object };

    static Value null();
    static Value boolean(bool v);
    static Value integer(int64_t v);
    /// A number of digits TEXT places exactly as given, no quotes: a uint64 past
    /// int64's range (Go's uint64 marshals its digits), or a float64's
    /// encoding/json text. TEXT is the caller's; this does not check it.
    static Value number(std::string text);
    static Value string(std::string v);
    static Value array(std::vector<Value> v);
    static Value strings(const std::vector<std::string> &v);
    static Value object(std::vector<std::pair<std::string, Value>> v);

    Kind kind() const { return kind_; }
    bool is_null() const { return kind_ == Kind::Null; }
    bool is_object() const { return kind_ == Kind::Object; }
    bool is_array() const { return kind_ == Kind::Array; }

    bool boolean() const { return bool_; }
    int64_t integer() const { return int_; }
    const std::string &number_text() const { return number_; }
    const std::string &str() const { return string_; }
    const std::vector<Value> &array() const { return array_; }
    const std::vector<std::pair<std::string, Value>> &object() const { return object_; }

    /// The value of KEY, or nullptr when KEY is absent. Go's Unmarshal leaves
    /// the field zero in that case; the caller decides.
    const Value *field(std::string_view key) const;

    /// Compact encoding/json text of this value. Object keys in insertion order.
    std::string dump() const;

    /// encoding/json MarshalIndent: prefix before each indent step, indent
    /// repeated by depth. Empty objects and arrays stay {} and []. A colon is
    /// followed by one space. Same escaping as dump().
    std::string dump_indent(std::string_view prefix, std::string_view indent) const;

private:
    Kind kind_ = Kind::Null;
    bool bool_ = false;
    int64_t int_ = 0;
    std::string number_;
    std::string string_;
    std::vector<Value> array_;
    std::vector<std::pair<std::string, Value>> object_;
};

/// Parse one JSON value. Trailing whitespace is allowed (Go's Unmarshal
/// accepts the newline writeAtomic appends). Anything else after the value
/// is an error. The error text names the byte offset and the reason.
std::expected<Value, std::string> parse(std::string_view text);

} // namespace ws::json

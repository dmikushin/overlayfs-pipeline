// SPDX-License-Identifier: GPL-2.0-or-later
#include "core/goflag.hpp"

#include "core/path_util.hpp"

#include <algorithm>
#include <charconv>
#include <climits>
#include <limits>

namespace ws::goflag {
namespace {

std::optional<bool> parse_bool(std::string_view s) {
    if (s == "1" || s == "t" || s == "T" || s == "TRUE" || s == "true" || s == "True") return true;
    if (s == "0" || s == "f" || s == "F" || s == "FALSE" || s == "false" || s == "False") return false;
    return std::nullopt;
}

bool underscores_ok(std::string_view s) {
    if (s.empty()) return false;
    bool previous_digit = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '_') {
            if (!previous_digit || i + 1 == s.size()) return false;
            previous_digit = false;
        } else {
            previous_digit = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        }
    }
    return true;
}

std::optional<uint64_t> parse_uint(std::string_view text, int base, bool &range) {
    range = false;
    if (text.empty() || text.front() == '-' || text.front() == '+' || !underscores_ok(text)) return {};
    std::string s;
    s.reserve(text.size());
    for (char c : text) if (c != '_') s.push_back(c);
    int actual = base;
    std::size_t at = 0;
    if (actual == 0) {
        actual = 10;
        if (s.size() > 1 && s[0] == '0') {
            actual = 8;
            if (s.size() > 2 && (s[1] == 'x' || s[1] == 'X')) actual = 16, at = 2;
            else if (s.size() > 2 && (s[1] == 'b' || s[1] == 'B')) actual = 2, at = 2;
            else if (s.size() > 2 && (s[1] == 'o' || s[1] == 'O')) actual = 8, at = 2;
        }
    }
    if (at == s.size()) return {};
    uint64_t out = 0;
    const auto [end, ec] = std::from_chars(s.data() + at, s.data() + s.size(), out, actual);
    if (ec == std::errc::result_out_of_range) range = true;
    if (ec != std::errc{} || end != s.data() + s.size()) return {};
    return out;
}

bool parse_signed(std::string_view text, int bits, int64_t &out, std::string &why) {
    if (text.empty() || text.front() == ' ' || text.front() == '\t') { why = "parse error"; return false; }
    bool neg = text.front() == '-';
    if (text.front() == '+' || neg) text.remove_prefix(1);
    bool range = false;
    const auto number = parse_uint(text, 0, range);
    if (!number) {
        why = range ? "value out of range" : "parse error";
        if (range) out = neg ? (bits == 64 ? INT64_MIN : -(int64_t{1} << (bits - 1))) : (bits == 64 ? INT64_MAX : (int64_t{1} << (bits - 1)) - 1);
        return false;
    }
    const uint64_t max = bits == 64 ? uint64_t(INT64_MAX) : uint64_t((uint64_t{1} << (bits - 1)) - 1);
    const uint64_t min_abs = max + 1;
    if ((!neg && *number > max) || (neg && *number > min_abs)) { out = neg ? (bits == 64 ? INT64_MIN : -(int64_t{1} << (bits - 1))) : (bits == 64 ? INT64_MAX : (int64_t{1} << (bits - 1)) - 1); why = "value out of range"; return false; }
    out = neg ? (*number == min_abs ? (bits == 64 ? INT64_MIN : -static_cast<int64_t>(min_abs)) : -static_cast<int64_t>(*number)) : static_cast<int64_t>(*number);
    return true;
}

bool parse_duration(std::string_view text, int64_t &out, std::string &why) {
    // time.ParseDuration accepts a signed sequence of decimal number+unit terms.
    if (text.empty()) { why = "time: invalid duration " + go_quote(text); return false; }
    bool neg = false;
    if (text.front() == '+' || text.front() == '-') { neg = text.front() == '-'; text.remove_prefix(1); }
    if (text == "0") { out = 0; return true; }
    __int128 total = 0;
    while (!text.empty()) {
        std::size_t n = 0;
        bool dot = false;
        while (n < text.size() && ((text[n] >= '0' && text[n] <= '9') || (!dot && text[n] == '.'))) { dot = dot || text[n] == '.'; ++n; }
        if (n == 0 || n == text.size()) { why = "time: invalid duration " + go_quote(neg ? "-" + std::string(text) : std::string(text)); return false; }
        std::string_view number = text.substr(0, n); text.remove_prefix(n);
        int64_t scale = 0;
        if (text.starts_with("ns")) scale = 1, text.remove_prefix(2);
        else if (text.starts_with("us")) scale = 1000, text.remove_prefix(2);
        else if (text.starts_with("ms")) scale = 1000000, text.remove_prefix(2);
        else if (text.starts_with("s")) scale = 1000000000, text.remove_prefix(1);
        else if (text.starts_with("m")) scale = 60000000000LL, text.remove_prefix(1);
        else if (text.starts_with("h")) scale = 3600000000000LL, text.remove_prefix(1);
        else { why = "time: unknown unit " + go_quote(std::string(text)) + " in duration " + go_quote(std::string(number) + std::string(text)); return false; }
        const auto dot_at = number.find('.');
        uint64_t whole = 0, fraction = 0; bool range = false;
        if (dot_at != std::string_view::npos) { if (!parse_uint(number.substr(0, dot_at).empty() ? "0" : number.substr(0, dot_at), 10, range) || !parse_uint(number.substr(dot_at + 1).empty() ? "0" : number.substr(dot_at + 1), 10, range)) { why = "time: invalid duration"; return false; } whole = *parse_uint(number.substr(0, dot_at).empty() ? "0" : number.substr(0, dot_at), 10, range); fraction = *parse_uint(number.substr(dot_at + 1).empty() ? "0" : number.substr(dot_at + 1), 10, range); uint64_t divisor = 1; for (std::size_t j = dot_at + 1; j < number.size(); ++j) divisor *= 10; total += __int128(whole) * scale + (__int128(fraction) * scale) / divisor; }
        else { auto parsed = parse_uint(number, 10, range); if (!parsed) { why = "time: invalid duration"; return false; } total += __int128(*parsed) * scale; }
        if (total > __int128(INT64_MAX) + neg) { why = "time: invalid duration " + go_quote(std::string(number)); return false; }
    }
    out = neg ? -static_cast<int64_t>(total) : static_cast<int64_t>(total); return true;
}

std::string duration_text(int64_t ns) {
    if (ns == 0) return "0s";
    const bool neg = ns < 0;
    uint64_t n = neg ? uint64_t(-(ns + 1)) + 1 : uint64_t(ns);
    const auto decimal = [](uint64_t value, uint64_t scale, std::string_view suffix) {
        const uint64_t whole = value / scale, remainder = value % scale;
        if (remainder == 0) return std::to_string(whole) + std::string(suffix);
        std::string fractional = std::to_string(remainder + scale).substr(1);
        while (fractional.back() == '0') fractional.pop_back();
        return std::to_string(whole) + "." + fractional + std::string(suffix);
    };
    std::string out;
    if (n >= 3600000000000ULL) {
        out = std::to_string(n / 3600000000000ULL) + "h";
        n %= 3600000000000ULL;
        out += std::to_string(n / 60000000000ULL) + "m";
        out += decimal(n % 60000000000ULL, 1000000000ULL, "s");
    } else if (n >= 60000000000ULL) {
        out = std::to_string(n / 60000000000ULL) + "m" + decimal(n % 60000000000ULL, 1000000000ULL, "s");
    } else if (n >= 1000000000ULL) out = decimal(n, 1000000000ULL, "s");
    else if (n >= 1000000ULL) out = decimal(n, 1000000ULL, "ms");
    else if (n >= 1000ULL) out = decimal(n, 1000ULL, "us");
    else out = std::to_string(n) + "ns";
    return neg ? "-" + out : out;
}

// flag.go UnquoteUsage: a back-quoted word in the usage string replaces the
// type name and loses its quotes; otherwise the type name is the Value's
// type, and empty for a bool flag.
std::pair<std::string, std::string> unquote_usage(const Flag &flag) {
    std::string usage = flag.usage;
    for (std::size_t i = 0; i < usage.size(); ++i) {
        if (usage[i] != '`') continue;
        for (std::size_t j = i + 1; j < usage.size(); ++j) {
            if (usage[j] != '`') continue;
            const std::string name = usage.substr(i + 1, j - i - 1);
            usage = usage.substr(0, i) + name + usage.substr(j + 1);
            return {name, usage};
        }
        break; // Only one back quote; use the type name.
    }
    std::string name = "value";
    switch (flag.type) {
    case Type::Bool: name = ""; break;
    case Type::Duration: name = "duration"; break;
    case Type::Int:
    case Type::Int64: name = "int"; break;
    case Type::String: name = "string"; break;
    case Type::Uint: name = "uint"; break;
    case Type::StringList: break;
    }
    return {name, usage};
}

} // namespace

FlagSet::FlagSet(std::string name, ErrorHandling) : name_(std::move(name)) {}
void FlagSet::add(std::string name, Type type, std::string value, std::string usage) { flags_.push_back({name, type, usage, value}); values_[std::move(name)] = std::move(value); }
void FlagSet::Bool(std::string n, bool v, std::string u) { add(std::move(n), Type::Bool, v ? "true" : "false", std::move(u)); }
void FlagSet::String(std::string n, std::string v, std::string u) { add(std::move(n), Type::String, std::move(v), std::move(u)); }
void FlagSet::Int(std::string n, int v, std::string u) { add(std::move(n), Type::Int, std::to_string(v), std::move(u)); }
void FlagSet::Int64(std::string n, int64_t v, std::string u) { add(std::move(n), Type::Int64, std::to_string(v), std::move(u)); }
void FlagSet::Uint(std::string n, uint64_t v, std::string u) { add(std::move(n), Type::Uint, std::to_string(v), std::move(u)); }
void FlagSet::Duration(std::string n, int64_t v, std::string u) { add(std::move(n), Type::Duration, duration_text(v), std::move(u)); }
void FlagSet::StringList(std::string n, std::string u) { add(std::move(n), Type::StringList, "", std::move(u)); }
const Flag *FlagSet::find(std::string_view n) const { for (const auto &f : flags_) if (f.name == n) return &f; return nullptr; }
Flag *FlagSet::find(std::string_view n) { for (auto &f : flags_) if (f.name == n) return &f; return nullptr; }

bool FlagSet::Parse(const std::vector<std::string> &argv) {
    args_.clear(); error_.clear(); help_ = false;
    const auto fail = [&](std::string message, std::size_t suffix) {
        error_ = std::move(message);
        args_.assign(argv.begin() + static_cast<ptrdiff_t>(suffix), argv.end());
        return false;
    };
    for (std::size_t i = 0; i < argv.size(); ++i) {
        const std::string &arg = argv[i];
        if (arg == "--") { args_.assign(argv.begin() + static_cast<ptrdiff_t>(i + 1), argv.end()); return true; }
        if (arg.size() < 2 || arg[0] != '-' || arg == "-") { args_.assign(argv.begin() + static_cast<ptrdiff_t>(i), argv.end()); return true; }
        std::string word = arg.substr(1); if (!word.empty() && word[0] == '-') word.erase(0, 1);
        if (word.empty() || word[0] == '-' || word[0] == '=') return fail("bad flag syntax: " + arg, i);
        const auto equal = word.find('='); std::string name = word.substr(0, equal); bool supplied = equal != std::string::npos; std::string value = supplied ? word.substr(equal + 1) : "";
        Flag *flag = find(name);
        if (!flag) { if (name == "h" || name == "help") { help_ = true; return fail("flag: help requested", i + 1); } return fail("flag provided but not defined: -" + name, i + 1); }
        if (flag->type == Type::Bool) {
            if (!supplied) value = "true";
            const auto parsed = parse_bool(value);
            if (!parsed) return fail("invalid boolean value " + go_quote(value) + " for -" + name + ": parse error", i + 1);
            values_[name] = *parsed ? "true" : "false"; continue;
        }
        if (!supplied) { if (++i == argv.size()) return fail("flag needs an argument: -" + name, i); value = argv[i]; }
        std::string why; int64_t signed_value = 0;
        if (flag->type == Type::Int || flag->type == Type::Int64) {
            if (!parse_signed(value, 64, signed_value, why)) {
                values_[name] = std::to_string(signed_value);
                return fail("invalid value " + go_quote(value) + " for flag -" + name + ": " + why, i + 1);
            }
            values_[name] = std::to_string(signed_value);
        } else if (flag->type == Type::Uint) {
            bool range = false; const auto number = parse_uint(value, 0, range);
            if (!number) {
                values_[name] = range ? std::to_string(UINT64_MAX) : "0";
                return fail("invalid value " + go_quote(value) + " for flag -" + name + ": " + (range ? "value out of range" : "parse error"), i + 1);
            }
            values_[name] = std::to_string(*number);
        } else if (flag->type == Type::Duration) {
            int64_t duration = 0;
            if (!parse_duration(value, duration, why)) {
                // time.Duration.Set writes the parsed zero value before
                // flag.Value.Set returns its error; flag.go maps that error.
                values_[name] = duration_text(duration);
                return fail("invalid value " + go_quote(value) + " for flag -" + name + ": " +
                    (why == "value out of range" ? "value out of range" : "parse error"), i + 1);
            }
            values_[name] = duration_text(duration);
        } else if (flag->type == Type::StringList) {
            list_values_[name].push_back(value);
        } else {
            values_[name] = value;
        }
    }
    return true;
}
std::string FlagSet::StringValue(std::string_view n) const { auto it=values_.find(std::string(n)); return it==values_.end()?"":it->second; }
int64_t FlagSet::Int64Value(std::string_view n, int64_t fallback) const { auto it=values_.find(std::string(n)); if(it==values_.end()) return fallback; int64_t v; std::string why; return parse_signed(it->second,64,v,why)?v:fallback; }
uint64_t FlagSet::UintValue(std::string_view n, uint64_t fallback) const { auto it=values_.find(std::string(n)); if(it==values_.end())return fallback; bool range; auto v=parse_uint(it->second,10,range);return v?*v:fallback; }
int64_t FlagSet::DurationValue(std::string_view n, int64_t fallback) const { auto it=values_.find(std::string(n)); if(it==values_.end())return fallback; int64_t v; std::string why; return parse_duration(it->second,v,why)?v:fallback; }
bool FlagSet::BoolValue(std::string_view n, bool fallback) const { auto v=parse_bool(StringValue(n));return v?*v:fallback; }
std::vector<std::string> FlagSet::StringListValue(std::string_view n) const { auto it = list_values_.find(std::string(n)); return it == list_values_.end() ? std::vector<std::string>{} : it->second; }
std::string FlagSet::PrintDefaults() const {
    std::vector<const Flag *> sorted;
    for (auto const &f : flags_) sorted.push_back(&f);
    std::sort(sorted.begin(), sorted.end(), [](auto a, auto b) { return a->name < b->name; });
    std::string out = "Usage of " + name_ + ":\n";
    for (const Flag *f : sorted) {
        std::string b = "  -" + f->name;
        const auto [type_name, usage] = unquote_usage(*f);
        if (!type_name.empty()) {
            b += " ";
            b += type_name;
        }
        // A bool flag of one ASCII letter puts its usage on the same line.
        if (b.size() <= 4) b += "\t";
        else b += "\n    \t";
        for (const char c : usage) {
            if (c == '\n') b += "\n    \t";
            else b += c;
        }
        const std::string &value = f->default_value;
        bool zero = false;
        switch (f->type) {
        case Type::Bool: zero = value == "false"; break;
        case Type::String: zero = value.empty(); break;
        case Type::Int:
        case Type::Int64:
        case Type::Uint: zero = value == "0"; break;
        case Type::Duration: zero = value == "0s"; break;
        case Type::StringList: zero = value.empty(); break;
        }
        if (!zero) b += " (default " + (f->type == Type::String ? go_quote(value) : value) + ")";
        out += b;
        out += '\n';
    }
    return out;
}
} // namespace ws::goflag

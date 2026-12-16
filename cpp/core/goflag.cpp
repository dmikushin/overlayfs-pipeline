// SPDX-License-Identifier: GPL-2.0-or-later
#include "core/goflag.hpp"

#include "core/path_util.hpp"

#include <algorithm>
#include <charconv>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace ws::goflag {
namespace {

std::optional<bool> parse_bool(std::string_view s) {
    if (s == "1" || s == "t" || s == "T" || s == "TRUE" || s == "true" || s == "True") return true;
    if (s == "0" || s == "f" || s == "F" || s == "FALSE" || s == "false" || s == "False") return false;
    return std::nullopt;
}

char lower_ascii(char c) { return static_cast<char>(static_cast<unsigned char>(c) | 0x20); }

// strconv underscoreOK: an underscore must appear only between digits or
// between a base prefix and a digit.
bool underscore_ok(std::string_view s) {
    char saw = '^';
    if (!s.empty() && (s[0] == '-' || s[0] == '+')) s.remove_prefix(1);
    bool hex = false;
    std::size_t i = 0;
    if (s.size() >= 2 && s[0] == '0' && (lower_ascii(s[1]) == 'b' || lower_ascii(s[1]) == 'o' || lower_ascii(s[1]) == 'x')) {
        i = 2;
        saw = '0'; // base prefix counts as a digit for "underscore as digit separator"
        hex = lower_ascii(s[1]) == 'x';
    }
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if ((c >= '0' && c <= '9') || (hex && lower_ascii(c) >= 'a' && lower_ascii(c) <= 'f')) {
            saw = '0';
            continue;
        }
        if (c == '_') {
            if (saw != '0') return false;
            saw = '_';
            continue;
        }
        if (saw == '_') return false;
        saw = '!';
    }
    return saw != '_';
}

struct UintParse {
    bool ok = false;
    uint64_t value = 0;
    bool range = false;
};

// strconv.ParseUint with bitSize 64 and base 0 or 10.  Underscores are
// accepted only for base 0 and validated by underscoreOK on the original
// text.  Syntax errors report value 0; range errors report UINT64_MAX.
UintParse parse_uint(std::string_view s, int base) {
    if (s.empty()) return {};
    const bool base0 = base == 0;
    const std::string_view s0 = s;
    if (base0) {
        base = 10;
        if (s[0] == '0') {
            if (s.size() >= 3 && lower_ascii(s[1]) == 'b') {
                base = 2;
                s.remove_prefix(2);
            } else if (s.size() >= 3 && lower_ascii(s[1]) == 'o') {
                base = 8;
                s.remove_prefix(2);
            } else if (s.size() >= 3 && lower_ascii(s[1]) == 'x') {
                base = 16;
                s.remove_prefix(2);
            } else {
                base = 8;
                s.remove_prefix(1);
            }
        }
    }
    const uint64_t max_val = UINT64_MAX;
    const uint64_t cutoff = max_val / static_cast<uint64_t>(base) + 1;
    bool underscores = false;
    uint64_t n = 0;
    for (const char raw : s) {
        const unsigned char c = static_cast<unsigned char>(raw);
        uint64_t d = 0;
        if (c == '_' && base0) {
            underscores = true;
            continue;
        } else if (c >= '0' && c <= '9') {
            d = c - '0';
        } else if (lower_ascii(raw) >= 'a' && lower_ascii(raw) <= 'z') {
            d = static_cast<uint64_t>(lower_ascii(raw) - 'a' + 10);
        } else {
            return {};
        }
        if (d >= static_cast<uint64_t>(base)) return {};
        if (n >= cutoff) return {false, max_val, true};
        n *= static_cast<uint64_t>(base);
        const uint64_t n1 = n + d;
        if (n1 < n) return {false, max_val, true};
        n = n1;
    }
    if (underscores && !underscore_ok(s0)) return {};
    return {true, n, false};
}

// strconv.ParseInt(s, 0, 64) and flag.go numError: a syntax error leaves 0,
// a range error returns INT64_MAX or INT64_MIN.
bool parse_signed(std::string_view text, int64_t &out, std::string &why) {
    out = 0;
    if (text.empty()) {
        why = "parse error";
        return false;
    }
    bool neg = false;
    if (text.front() == '+') {
        text.remove_prefix(1);
    } else if (text.front() == '-') {
        neg = true;
        text.remove_prefix(1);
    }
    const UintParse parsed = parse_uint(text, 0);
    if (!parsed.ok && !parsed.range) {
        why = "parse error";
        return false;
    }
    const uint64_t cutoff = uint64_t{1} << 63;
    if (!neg && parsed.value >= cutoff) {
        out = INT64_MAX;
        why = "value out of range";
        return false;
    }
    if (neg && parsed.value > cutoff) {
        out = INT64_MIN;
        why = "value out of range";
        return false;
    }
    out = neg ? (parsed.value == cutoff ? INT64_MIN : -static_cast<int64_t>(parsed.value))
              : static_cast<int64_t>(parsed.value);
    return true;
}

bool leading_int(std::string_view s, uint64_t &x, std::string_view &rem) {
    x = 0;
    std::size_t i = 0;
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (c < '0' || c > '9') break;
        if (x > (uint64_t{1} << 63) / 10) return false;
        x = x * 10 + static_cast<uint64_t>(c - '0');
        if (x > (uint64_t{1} << 63)) return false;
    }
    rem = s.substr(i);
    return true;
}

void leading_fraction(std::string_view s, uint64_t &x, double &scale, std::string_view &rem) {
    x = 0;
    scale = 1;
    std::size_t i = 0;
    bool overflow = false;
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (c < '0' || c > '9') break;
        if (overflow) continue;
        if (x > ((uint64_t{1} << 63) - 1) / 10) {
            overflow = true;
            continue;
        }
        const uint64_t y = x * 10 + static_cast<uint64_t>(c - '0');
        if (y > (uint64_t{1} << 63)) {
            overflow = true;
            continue;
        }
        x = y;
        scale *= 10;
    }
    rem = s.substr(i);
}

bool duration_unit(std::string_view u, uint64_t &ns) {
    if (u == "ns") { ns = 1; return true; }
    if (u == "us" || u == "\xc2\xb5s" || u == "\xce\xbcs") { ns = 1000; return true; }
    if (u == "ms") { ns = 1000000; return true; }
    if (u == "s") { ns = 1000000000ULL; return true; }
    if (u == "m") { ns = 60000000000ULL; return true; }
    if (u == "h") { ns = 3600000000000ULL; return true; }
    return false;
}

// time.ParseDuration, returned as an error to flag.go, which maps every
// ParseDuration error to "parse error" and stores the returned zero value.
bool parse_duration(std::string_view orig, int64_t &out) {
    out = 0;
    std::string_view s = orig;
    uint64_t d = 0;
    bool neg = false;
    if (!s.empty()) {
        const char c = s[0];
        if (c == '-' || c == '+') {
            neg = c == '-';
            s.remove_prefix(1);
        }
    }
    if (s == "0") return true;
    if (s.empty()) return false;
    constexpr uint64_t limit = uint64_t{1} << 63;
    while (!s.empty()) {
        if (!(s[0] == '.' || (s[0] >= '0' && s[0] <= '9'))) return false;
        const std::size_t before_int = s.size();
        uint64_t v = 0;
        std::string_view rem;
        if (!leading_int(s, v, rem)) return false;
        s = rem;
        const bool pre = before_int != s.size();
        uint64_t f = 0;
        double scale = 1;
        bool post = false;
        if (!s.empty() && s[0] == '.') {
            s.remove_prefix(1);
            const std::size_t before_frac = s.size();
            leading_fraction(s, f, scale, rem);
            s = rem;
            post = before_frac != s.size();
        }
        if (!pre && !post) return false;
        std::size_t i = 0;
        for (; i < s.size(); ++i) {
            const char c = s[i];
            if (c == '.' || (c >= '0' && c <= '9')) break;
        }
        if (i == 0) return false;
        uint64_t unit = 0;
        if (!duration_unit(s.substr(0, i), unit)) return false;
        s.remove_prefix(i);
        if (v > limit / unit) return false;
        v *= unit;
        if (f > 0) {
            v += static_cast<uint64_t>(static_cast<double>(f) * (static_cast<double>(unit) / scale));
            if (v > limit) return false;
        }
        d += v;
        if (d > limit) return false;
    }
    if (neg) {
        out = d == limit ? INT64_MIN : -static_cast<int64_t>(d);
        return true;
    }
    if (d > limit - 1) return false;
    out = static_cast<int64_t>(d);
    return true;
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
    else if (n >= 1000ULL) out = decimal(n, 1000ULL, "\xc2\xb5s");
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
void FlagSet::add(std::string name, Type type, std::string value, std::string usage) {
    // flag.go FlagSet.Var: a name beginning with - or containing = panics.
    if (name.starts_with('-') || name.find('=') != std::string::npos) {
        std::fprintf(stderr, "flag %s %s\n", ws::go_quote(name).c_str(),
                     name.starts_with('-') ? "begins with -" : "contains =");
        std::abort();
    }
    if (find(name) != nullptr) {
        // flag.go FlagSet.Var: a redefined flag panics with this message
        // (f.sprintf prints it to the FlagSet's output before the panic).
        const std::string message = (name_.empty() ? std::string() : name_ + " ") + "flag redefined: " + name;
        std::fprintf(stderr, "%s\n", message.c_str());
        std::abort();
    }
    flags_.push_back({name, type, usage, value});
    values_[std::move(name)] = std::move(value);
}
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
    args_.clear(); error_.clear(); help_ = false; set_names_.clear();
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
        if (flag != nullptr) { set_names_.insert(name); }
        if (!flag) { if (name == "h" || name == "help") { help_ = true; return fail("flag: help requested", i + 1); } return fail("flag provided but not defined: -" + name, i + 1); }
        if (flag->type == Type::Bool) {
            if (!supplied) value = "true";
            const auto parsed = parse_bool(value);
            if (!parsed) {
                // boolValue.Set writes the value ParseBool returned, false.
                values_[name] = "false";
                return fail("invalid boolean value " + go_quote(value) + " for -" + name + ": parse error", i + 1);
            }
            values_[name] = *parsed ? "true" : "false"; continue;
        }
        if (!supplied) { if (++i == argv.size()) return fail("flag needs an argument: -" + name, i); value = argv[i]; }
        std::string why; int64_t signed_value = 0;
        if (flag->type == Type::Int || flag->type == Type::Int64) {
            if (!parse_signed(value, signed_value, why)) {
                values_[name] = std::to_string(signed_value);
                return fail("invalid value " + go_quote(value) + " for flag -" + name + ": " + why, i + 1);
            }
            values_[name] = std::to_string(signed_value);
        } else if (flag->type == Type::Uint) {
            const UintParse number = parse_uint(value, 0);
            if (!number.ok) {
                values_[name] = std::to_string(number.value);
                return fail("invalid value " + go_quote(value) + " for flag -" + name + ": " +
                    (number.range ? "value out of range" : "parse error"), i + 1);
            }
            values_[name] = std::to_string(number.value);
        } else if (flag->type == Type::Duration) {
            int64_t duration = 0;
            if (!parse_duration(value, duration)) {
                // time.ParseDuration returns the zero Duration with its
                // error, durationValue.Set stores it, and flag.go maps every
                // ParseDuration error to "parse error".
                values_[name] = duration_text(duration);
                return fail("invalid value " + go_quote(value) + " for flag -" + name + ": parse error", i + 1);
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
bool FlagSet::IsSet(std::string_view n) const { return set_names_.count(std::string(n)) != 0; }
int64_t FlagSet::Int64Value(std::string_view n, int64_t fallback) const { auto it=values_.find(std::string(n)); if(it==values_.end()) return fallback; int64_t v; std::string why; return parse_signed(it->second,v,why)?v:fallback; }
uint64_t FlagSet::UintValue(std::string_view n, uint64_t fallback) const { auto it=values_.find(std::string(n)); if(it==values_.end())return fallback; auto v=parse_uint(it->second,10);return v.ok?v.value:fallback; }
int64_t FlagSet::DurationValue(std::string_view n, int64_t fallback) const { auto it=values_.find(std::string(n)); if(it==values_.end())return fallback; int64_t v; return parse_duration(it->second,v)?v:fallback; }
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

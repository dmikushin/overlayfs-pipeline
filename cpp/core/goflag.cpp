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
    if (!number) { why = range ? "value out of range" : "parse error"; return false; }
    const uint64_t max = bits == 64 ? uint64_t(INT64_MAX) : uint64_t((uint64_t{1} << (bits - 1)) - 1);
    const uint64_t min_abs = max + 1;
    if ((!neg && *number > max) || (neg && *number > min_abs)) { why = "value out of range"; return false; }
    out = neg ? (*number == min_abs ? (bits == 64 ? INT64_MIN : -static_cast<int64_t>(min_abs)) : -static_cast<int64_t>(*number)) : static_cast<int64_t>(*number);
    return true;
}

std::string duration_text(int64_t ns) {
    if (ns == 0) return "0s";
    const bool neg = ns < 0;
    uint64_t n = neg ? uint64_t(-(ns + 1)) + 1 : uint64_t(ns);
    const auto unit = [&](uint64_t scale, std::string_view suffix) {
        if (n % scale == 0) return std::to_string(n / scale) + std::string(suffix);
        return std::to_string(n) + "ns";
    };
    std::string out = n >= 3600000000000ULL ? unit(3600000000000ULL, "h") : n >= 60000000000ULL ? unit(60000000000ULL, "m") : n >= 1000000000ULL ? unit(1000000000ULL, "s") : n >= 1000000ULL ? unit(1000000ULL, "ms") : n >= 1000ULL ? unit(1000ULL, "us") : std::to_string(n) + "ns";
    return neg ? "-" + out : out;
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
const Flag *FlagSet::find(std::string_view n) const { for (const auto &f : flags_) if (f.name == n) return &f; return nullptr; }
Flag *FlagSet::find(std::string_view n) { for (auto &f : flags_) if (f.name == n) return &f; return nullptr; }

bool FlagSet::Parse(const std::vector<std::string> &argv) {
    args_.clear(); error_.clear(); help_ = false;
    for (std::size_t i = 0; i < argv.size(); ++i) {
        const std::string &arg = argv[i];
        if (arg == "--") { args_.assign(argv.begin() + static_cast<ptrdiff_t>(i + 1), argv.end()); return true; }
        if (arg.size() < 2 || arg[0] != '-' || arg == "-") { args_.assign(argv.begin() + static_cast<ptrdiff_t>(i), argv.end()); return true; }
        std::string word = arg.substr(1); if (!word.empty() && word[0] == '-') word.erase(0, 1);
        if (word.empty() || word[0] == '-' || word[0] == '=') { error_ = "bad flag syntax: " + arg; return false; }
        const auto equal = word.find('='); std::string name = word.substr(0, equal); bool supplied = equal != std::string::npos; std::string value = supplied ? word.substr(equal + 1) : "";
        Flag *flag = find(name);
        if (!flag) { if (name == "h" || name == "help") { help_ = true; return false; } error_ = "flag provided but not defined: -" + name; return false; }
        if (flag->type == Type::Bool) {
            if (!supplied) value = "true";
            const auto parsed = parse_bool(value);
            if (!parsed) { error_ = "invalid boolean value " + go_quote(value) + " for -" + name + ": parse error"; return false; }
            values_[name] = *parsed ? "true" : "false"; continue;
        }
        if (!supplied) { if (++i == argv.size()) { error_ = "flag needs an argument: -" + name; return false; } value = argv[i]; }
        std::string why; int64_t signed_value = 0;
        if (flag->type == Type::Int || flag->type == Type::Int64) {
            if (!parse_signed(value, flag->type == Type::Int ? int(sizeof(int) * CHAR_BIT) : 64, signed_value, why)) { error_ = "invalid value " + go_quote(value) + " for flag -" + name + ": " + why; return false; }
            values_[name] = std::to_string(signed_value);
        } else if (flag->type == Type::Uint) {
            bool range = false; const auto number = parse_uint(value, 0, range);
            if (!number) { error_ = "invalid value " + go_quote(value) + " for flag -" + name + ": " + (range ? "value out of range" : "parse error"); return false; }
            values_[name] = std::to_string(*number);
        } else { values_[name] = value; }
    }
    return true;
}
std::string FlagSet::StringValue(std::string_view n) const { auto it=values_.find(std::string(n)); return it==values_.end()?"":it->second; }
int64_t FlagSet::Int64Value(std::string_view n, int64_t fallback) const { auto it=values_.find(std::string(n)); if(it==values_.end()) return fallback; int64_t v; std::string why; return parse_signed(it->second,64,v,why)?v:fallback; }
uint64_t FlagSet::UintValue(std::string_view n, uint64_t fallback) const { auto it=values_.find(std::string(n)); if(it==values_.end())return fallback; bool range; auto v=parse_uint(it->second,10,range);return v?*v:fallback; }
bool FlagSet::BoolValue(std::string_view n, bool fallback) const { auto v=parse_bool(StringValue(n));return v?*v:fallback; }
std::string FlagSet::PrintDefaults() const { std::vector<const Flag*> sorted; for(auto const &f:flags_) sorted.push_back(&f); std::sort(sorted.begin(),sorted.end(),[](auto a,auto b){return a->name<b->name;}); std::string out="Usage of "+name_+":\n"; for(const Flag *f:sorted) { out+="  -"+f->name; if(f->name.size()>1) { if(f->type==Type::String) out+=" string"; else if(f->type==Type::Int) out+=" int"; else if(f->type==Type::Int64) out+=" int"; else if(f->type==Type::Uint) out+=" uint"; else if(f->type==Type::Duration) out+=" duration"; } out+="\n    \t"+f->usage; const auto value=values_.at(f->name); const bool zero=(f->type==Type::Bool&&value=="false") || (f->type==Type::String&&value.empty()) || ((f->type==Type::Int||f->type==Type::Int64||f->type==Type::Uint||f->type==Type::Duration)&&value=="0"); if(!zero) out+=" (default "+value+")"; out+='\n'; } return out; }
} // namespace ws::goflag

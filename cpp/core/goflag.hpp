// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace ws::goflag {

enum class ErrorHandling { ContinueOnError };
enum class Type { Bool, String, Int, Int64, Uint, Duration, StringList };

struct Flag {
    std::string name;
    Type type;
    std::string usage;
    std::string default_value;
};

/// A direct, process-local port of Go flag.FlagSet.  Parse never writes: its
/// caller owns the Go program's Usage destination and error sequencing.
class FlagSet {
public:
    explicit FlagSet(std::string name, ErrorHandling handling = ErrorHandling::ContinueOnError);

    void Bool(std::string name, bool value, std::string usage);
    void String(std::string name, std::string value, std::string usage);
    void Int(std::string name, int value, std::string usage);
    void Int64(std::string name, int64_t value, std::string usage);
    void Uint(std::string name, uint64_t value, std::string usage);
    void Duration(std::string name, int64_t nanoseconds, std::string usage);
    void StringList(std::string name, std::string usage);

    /// Go FlagSet.Parse.  false means ErrHelp or a refusal; error() is
    /// "flag: help requested" for ErrHelp and args() always contains the
    /// unparsed suffix.
    bool Parse(const std::vector<std::string> &argv);
    const std::string &error() const { return error_; }
    bool help() const { return help_; }
    const std::vector<std::string> &args() const { return args_; }
    std::string StringValue(std::string_view name) const;
    /// Go flag.FlagSet.Visit's membership: NAME appeared in the parsed argv.
    bool IsSet(std::string_view name) const;
    int64_t Int64Value(std::string_view name, int64_t fallback = 0) const;
    uint64_t UintValue(std::string_view name, uint64_t fallback = 0) const;
    int64_t DurationValue(std::string_view name, int64_t fallback = 0) const;
    bool BoolValue(std::string_view name, bool fallback = false) const;
    std::vector<std::string> StringListValue(std::string_view name) const;
    std::string PrintDefaults() const;

private:
    void add(std::string name, Type type, std::string value, std::string usage);
    const Flag *find(std::string_view name) const;
    Flag *find(std::string_view name);
    std::string name_;
    std::vector<Flag> flags_;
    std::map<std::string, std::string> values_;
    std::map<std::string, std::vector<std::string>> list_values_;
    std::set<std::string> set_names_;
    std::vector<std::string> args_;
    std::string error_;
    bool help_ = false;
};

} // namespace ws::goflag

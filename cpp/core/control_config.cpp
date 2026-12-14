// SPDX-License-Identifier: GPL-2.0-or-later
//
// The daemon's config file as a request child reads it: loadConfig
// (internal/engine/config.go:238-250), readConfigFile (config.go:253-259),
// parseConfig (config.go:262-274) and validate (config.go:300-417), in Go's
// order and with Go's sentences. The struct is config.go's Config: every key
// of it is known by name here (decoder.DisallowUnknownFields lets those
// through), the keys the sweep reads are typed, and the rules of validate are
// checked in its order so several problems join the way Go joins them.
//
// The type refusals are Go's encoder texts: "cannot unmarshal <type> into Go
// struct field Config.<key> of type <go type>", one problem per decode, the
// FIRST in the file's order (Go stops at the first one). Measured with the
// w8a Go probe s4_json.py: a null into a string is no refusal (Go leaves the
// zero value), and a number that is not an integer is named in full ("cannot
// unmarshal number 1.5 into ...").

#include "core/control_config.hpp"

#include <cerrno>
#include <cstdio>
#include <string>
#include <string_view>

#include "core/atomic_write.hpp"
#include "core/json_go.hpp"
#include "core/sysx.hpp"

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

// Go's %q for the values a refusal names (validate uses it for every path
// and for user_quota).
std::string go_q(std::string_view text) { return json::Value::string(std::string(text)).dump(); }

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
        if (known == key) {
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

// The number of digits a float64 holds exactly (2^53). A JSON integer beyond
// it decodes into an int field as whatUnmarshalTypeError's value text is
// strconv.FormatFloat(..., 'g', -1, 64) of: the same number, rounded.
constexpr int64_t kFloatExact = int64_t{1} << 53;

// encoding/json's name of a JSON value's type, for "cannot unmarshal <x>".
std::string json_type_name(const json::Value &value) {
    switch (value.kind()) {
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

// The text Go puts after "cannot unmarshal " for a JSON number decoded into
// an int field: "number 1.5" names the value, a number of any other shape is
// "number" (encoding/json stores an int field's out-of-range error with its
// value text only when the number is not an integer).
std::string number_text(const json::Value &value) {
    if (value.kind() != json::Value::Kind::Int) {
        return "number";
    }
    const int64_t v = value.integer();
    if (v <= kFloatExact && v >= -kFloatExact) {
        return "number";
    }
    return "number " + json::Value::number(std::to_string(v)).dump();
}

// The decoder's refusal for VALUE at a struct field of GO_TYPE: Go's
// UnmarshalTypeError text at a field ("json: cannot unmarshal number into Go
// struct field Config.root of type string", s4_json.py) and at an array
// element, which names the path and not the struct ("json: cannot unmarshal
// number into Config.protect.0 of type string": Go's own answer on this host
// for the element case, measured with the s9_config.py layout).
std::string type_error(const json::Value &value, std::string_view field_path, std::string_view go_type,
                       bool struct_field) {
    const std::string what = value.kind() == json::Value::Kind::Int ? number_text(value) : json_type_name(value);
    return "json: cannot unmarshal " + what + (struct_field ? " into Go struct field " : " into ") +
           std::string(field_path) + " of type " + std::string(go_type);
}

// The struct's JSON type of a key: "string", "[]string" or "int".
constexpr std::string_view kString = "string";
constexpr std::string_view kStrings = "[]string";
constexpr std::string_view kInt = "int";

struct KnownField {
    std::string_view key;
    std::string_view go_type;
};

// Every key of config.go's Config whose value the decoder types, with the JSON
// type its Go field takes: the keys the loader reads (known_key has the same
// names) and the ones only the type check reads. A key is absent when its Go
// field takes a struct or a map: none of them is read here, so their values
// are taken as they are (Go refuses a value of another JSON kind for those;
// that one family of refusals is not reproduced).
bool go_type_of(std::string_view key, std::string_view &out) {
    static constexpr KnownField kFields[] = {
        {"root", kString}, {"socket", kString}, {"state", kString}, {"view", kString}, {"control", kString},
        {"projects", kString}, {"shadow_root", kString}, {"previous_log_file", kString}, {"log_file", kString},
        {"user_quota", kString}, {"service_memory_max_bytes", kInt}, {"line_max_bytes", kInt},
        {"log_max_bytes", kInt}, {"log_keep", kInt}, {"migrations_log_max_bytes", kInt},
        {"checkpoint_depth", kInt}, {"min_free_bytes", kInt}, {"default_reservation_bytes", kInt},
        {"default_worktree_reservation_bytes", kInt}, {"max_backend_bytes", kInt}, {"maintenance_every", kInt},
        {"maintenance_interval_seconds", kInt}, {"maintenance_min_interval_seconds", kInt},
        {"lock_timeout_seconds", kInt}, {"publication_wait_seconds", kInt}, {"cleanup_timeout_seconds", kInt},
        {"max_clients", kInt}, {"max_clients_per_uid", kInt}, {"read_only_clients", kInt},
        {"request_timeout_seconds", kInt}, {"reap_interval_seconds", kInt}, {"sweep_timeout_seconds", kInt},
        {"readonly_plugin_timeout_seconds", kInt}, {"restore_timeout_seconds", kInt}, {"quota_bytes", kInt},
        {"project_paths", kStrings}, {"protect", kStrings}, {"folders", kStrings}, {"fuse_overlayfs", kStrings},
    };
    // A field whose Go type is a struct or a map refuses every JSON value of
    // another JSON kind with its own type name; none of them is read here.
    for (const KnownField &known : kFields) {
        if (known.key == key) {
            out = known.go_type;
            return true;
        }
    }
    return false;
}

// strings.HasPrefix(a, b+"/") for validate's nesting rule.
bool inside(std::string_view inner, std::string_view outer) { return inner.starts_with(std::string(outer) + "/"); }

// Whether TEXT is a well-formed JSON value as encoding/json reads it. The
// port's own json layer refuses fractions and exponents (its use is the
// store's exact integers) and Go's decoder does not, and a config file may
// carry either; the shape is checked here, and the typed decode in the loader
// judges what Go's decoder would make of each value.
class WellFormed {
public:
    explicit WellFormed(std::string_view text) : text_(text) {}

    // Whether the text holds one value and nothing but whitespace after it.
    bool document() {
        space();
        if (!one()) {
            return false;
        }
        space();
        return at_ == text_.size();
    }

private:
    void space() {
        while (at_ < text_.size() &&
               (text_[at_] == ' ' || text_[at_] == '\t' || text_[at_] == '\r' || text_[at_] == '\n')) {
            ++at_;
        }
    }

    bool literal(std::string_view word) {
        if (text_.substr(at_, word.size()) != word) {
            return false;
        }
        at_ += word.size();
        return true;
    }

    bool one() {
        if (at_ >= text_.size()) {
            return false;
        }
        const char ch = text_[at_];
        if (ch == '{') {
            ++at_;
            space();
            if (at_ < text_.size() && text_[at_] == '}') {
                ++at_;
                return true;
            }
            for (;;) {
                space();
                if (!string()) {
                    return false;
                }
                space();
                if (at_ >= text_.size() || text_[at_] != ':') {
                    return false;
                }
                ++at_;
                space();
                if (!one()) {
                    return false;
                }
                space();
                if (at_ < text_.size() && text_[at_] == ',') {
                    ++at_;
                    continue;
                }
                if (at_ < text_.size() && text_[at_] == '}') {
                    ++at_;
                    return true;
                }
                return false;
            }
        }
        if (ch == '[') {
            ++at_;
            space();
            if (at_ < text_.size() && text_[at_] == ']') {
                ++at_;
                return true;
            }
            for (;;) {
                space();
                if (!one()) {
                    return false;
                }
                space();
                if (at_ < text_.size() && text_[at_] == ',') {
                    ++at_;
                    continue;
                }
                if (at_ < text_.size() && text_[at_] == ']') {
                    ++at_;
                    return true;
                }
                return false;
            }
        }
        if (ch == '"') {
            return string();
        }
        if (ch == 't') {
            return literal("true");
        }
        if (ch == 'f') {
            return literal("false");
        }
        if (ch == 'n') {
            return literal("null");
        }
        return number();
    }

    bool string() {
        if (at_ >= text_.size() || text_[at_] != '"') {
            return false;
        }
        ++at_;
        while (at_ < text_.size()) {
            const unsigned char c = static_cast<unsigned char>(text_[at_]);
            if (c == '"') {
                ++at_;
                return true;
            }
            if (c < 0x20) {
                return false;
            }
            if (c == '\\') {
                if (at_ + 1 >= text_.size()) {
                    return false;
                }
                const char e = text_[at_ + 1];
                if (e == 'u') {
                    for (std::size_t k = 2; k < 6; ++k) {
                        if (at_ + k >= text_.size() ||
                            std::isxdigit(static_cast<unsigned char>(text_[at_ + k])) == 0) {
                            return false;
                        }
                    }
                    at_ += 6;
                    continue;
                }
                if (e != '"' && e != '\\' && e != '/' && e != 'b' && e != 'f' && e != 'n' && e != 'r' && e != 't') {
                    return false;
                }
                at_ += 2;
                continue;
            }
            ++at_;
        }
        return false;
    }

    bool number() {
        const std::size_t start = at_;
        if (at_ < text_.size() && text_[at_] == '-') {
            ++at_;
        }
        if (at_ >= text_.size() || std::isdigit(static_cast<unsigned char>(text_[at_])) == 0) {
            at_ = start;
            return false;
        }
        if (text_[at_] == '0') {
            ++at_;
        } else {
            while (at_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[at_]))) {
                ++at_;
            }
        }
        if (at_ < text_.size() && text_[at_] == '.') {
            ++at_;
            if (at_ >= text_.size() || std::isdigit(static_cast<unsigned char>(text_[at_])) == 0) {
                return false;
            }
            while (at_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[at_]))) {
                ++at_;
            }
        }
        if (at_ < text_.size() && (text_[at_] == 'e' || text_[at_] == 'E')) {
            ++at_;
            if (at_ < text_.size() && (text_[at_] == '+' || text_[at_] == '-')) {
                ++at_;
            }
            if (at_ >= text_.size() || std::isdigit(static_cast<unsigned char>(text_[at_])) == 0) {
                return false;
            }
            while (at_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[at_]))) {
                ++at_;
            }
        }
        return true;
    }

    std::string_view text_;
    std::size_t at_ = 0;
};

} // namespace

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
        return std::unexpected("config loader: read " + at + ": " + IoError{err}.to_string());
    }
    if (!WellFormed(data).document()) {
        // Go's decoder refuses a text that is not one value: "invalid
        // character ..." at the byte it first fails on (syntax checks the
        // port's own parser also catches stay its own).
        if (auto strict = json::parse(data); !strict) {
            return std::unexpected("config loader: parse " + at + ": " + strict.error());
        }
        return std::unexpected("config loader: parse " + at + ": invalid character in the config");
    }
    auto parsed = json::parse(data);
    if (!parsed) {
        // Well-formed, but holding a number the port's own layer does not
        // carry (a fraction, an exponent or an integer past int64). No case
        // of this port reads such a config, and inventing Go's report for
        // one would be a guess: it is refused as unsupported.
        return std::unexpected("config loader: parse " + at + ": " + parsed.error());
    }
    if (!parsed->is_object()) {
        // Go: "json: cannot unmarshal <type> into Go value of type
        // engine.Config" (the type's package name, not main.Config).
        return std::unexpected("config loader: parse " + at + ": " + type_error(*parsed, "engine.Config", "engine.Config", false));
    }
    // The document's members in file order: the keys, whose values are taken
    // by name (Value::field) at each use.
    std::vector<std::string> members;
    for (const auto &[key, value] : parsed->object()) {
        (void)value;
        members.push_back(key);
    }
    // The decode walks the file: the first member Go cannot take is the one
    // reported, whether it is a key the struct does not have or a value its
    // field refuses (measured: an unknown key before a badly typed one is the
    // unknown key, and after it the bad type). The walk reads the ordered
    // object by position, not by name: Value::field answers only the FIRST
    // occurrence of a key, so a member reached by name is the wrong one when
    // a key appears twice (measured: a valid log_keep after a bad one is
    // still refused, and an unknown key after a bad value still is that
    // unknown key).
    const auto &object = parsed->object();
    for (std::size_t index = 0; index < object.size(); ++index) {
        const std::string &key = object[index].first;
        const json::Value *value = &object[index].second;
        if (!known_key(key)) {
            return std::unexpected("config loader: parse " + at + ": json: unknown field " + go_q(key));
        }
        std::string_view go_type;
        const bool typed = go_type_of(key, go_type);
        if (!typed || value->kind() == json::Value::Kind::Null) {
            continue;
        }
        // A value the field's Go type does not take: a string field refuses
        // every kind but string, an int field every kind but a number.
        const bool refused = (go_type == kString && value->kind() != json::Value::Kind::String) ||
                             (go_type == kInt && value->kind() != json::Value::Kind::Int);
        if (refused) {
            return std::unexpected("config loader: parse " + at + ": " +
                                   type_error(*value, "Config." + std::string(key), go_type, true));
        }
        if (go_type == kStrings) {
            if (value->kind() != json::Value::Kind::Array) {
                return std::unexpected("config loader: parse " + at + ": " +
                                       type_error(*value, "Config." + std::string(key), go_type, true));
            }
            // An element's refusal names the index and the element's Go type,
            // and not the struct: "json: cannot unmarshal number into
            // Config.protect.0 of type string" (s9_config.py, number-in-list).
            const auto &items = value->array();
            for (std::size_t i = 0; i < items.size(); ++i) {
                if (items[i].kind() != json::Value::Kind::String && items[i].kind() != json::Value::Kind::Null) {
                    return std::unexpected("config loader: parse " + at + ": " +
                                           type_error(items[i], "Config." + std::string(key) + "." + std::to_string(i), kString, false));
                }
            }
        }
    }
    // The struct's values: the document's members decoded into their fields,
    // in file order, LAST wins (encoding/json decodes an object member by
    // member, so a key twice is its later value; measured). A null is no
    // value: Go leaves the field's zero and moves on.
    auto last = [&](std::string_view key) -> const json::Value * {
        const json::Value *found = nullptr;
        for (const auto &[member, value] : object) {
            if (member == key && !value.is_null()) {
                found = &value; // the later a key appears, the later it wins
            }
        }
        return found;
    };
    ControlConfig cfg;
    cfg.path = at;
    auto text_of = [&](std::string_view key) {
        const json::Value *v = last(key);
        return v != nullptr && v->kind() == json::Value::Kind::String ? v->str() : std::string();
    };
    cfg.root = text_of("root");
    cfg.socket = text_of("socket");
    cfg.state = text_of("state");
    cfg.view = text_of("view");
    cfg.control = text_of("control");
    cfg.projects = text_of("projects");
    cfg.shadow_root = text_of("shadow_root");
    cfg.previous_log_file = text_of("previous_log_file");
    cfg.log_file = text_of("log_file");
    cfg.user_quota = text_of("user_quota");
    auto strings_of = [&](std::string_view key) {
        std::vector<std::string> out;
        const json::Value *v = last(key);
        if (v != nullptr && v->is_array()) {
            for (const json::Value &item : v->array()) {
                if (item.kind() == json::Value::Kind::String) {
                    out.push_back(item.str());
                } else if (item.kind() == json::Value::Kind::Null) {
                    out.emplace_back(); // Go decodes a null element into ""
                }
            }
        }
        return out;
    };
    cfg.project_paths = strings_of("project_paths");
    cfg.protect = strings_of("protect");
    // A key the file does not name is the struct's zero: config.go declares
    // no tag defaults (600 and 60 are initPipeline's write, not the struct's),
    // and validate judges an unnamed key's zero like any other value
    // (all-missing, s9_config.py).
    auto number_of = [&](std::string_view key) -> int64_t {
        const json::Value *v = last(key);
        return v != nullptr && v->kind() == json::Value::Kind::Int ? v->integer() : 0;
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

} // namespace ws

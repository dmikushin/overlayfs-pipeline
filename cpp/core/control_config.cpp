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

const json::Value *field(const json::Value &doc, std::string_view key) { return doc.field(key); }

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

// The decoder's refusal for VALUE at a struct field of GO_TYPE: Go's
// UnmarshalTypeError text ("json: cannot unmarshal number into Go struct
// field Config.root of type string", s4_json.py).
std::string type_error(const json::Value &value, std::string_view key, std::string_view go_type) {
    return "json: cannot unmarshal " + json_type_name(value) + " into Go struct field Config." + std::string(key) +
           " of type " + std::string(go_type);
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

// The first value of the document that the decoder cannot put into the
// struct, as Go reports it: Go decodes in the FILE's order and stops at the
// first such value, so the object's entries are taken in the document's order,
// not the map's. Returns empty when every value fits.
std::string decode_type_error(const json::Value &doc) {
    for (const auto &[key, value] : doc.object()) {
        std::string_view go_type;
        if (!go_type_of(key, go_type)) {
            continue; // a key of the struct whose value the sweep never reads
        }
        if (value.kind() == json::Value::Kind::Null) {
            continue; // Go's decoder leaves the zero value for a null
        }
        if (go_type == kString) {
            if (value.kind() != json::Value::Kind::String) {
                return type_error(value, key, go_type);
            }
            continue;
        }
        if (go_type == kInt) {
            if (value.kind() != json::Value::Kind::Int) {
                // A fraction is json_go's own refusal before this runs (no
                // JSON number of this parser is a float64); every other kind
                // names only its type.
                return type_error(value, key, go_type);
            }
            continue;
        }
        if (go_type == kStrings) {
            if (value.kind() != json::Value::Kind::Array) {
                return type_error(value, key, go_type);
            }
            // An element's refusal names its index and the ELEMENT's Go type,
            // not the struct: "json: cannot unmarshal number into
            // Config.protect.0 of type string" (s9_config.py, number-in-list).
            const auto &items = value.array();
            for (std::size_t i = 0; i < items.size(); ++i) {
                if (items[i].kind() != json::Value::Kind::String && items[i].kind() != json::Value::Kind::Null) {
                    return "json: cannot unmarshal " + json_type_name(items[i]) + " into Config." + std::string(key) +
                           "." + std::to_string(i) + " of type string";
                }
            }
        }
    }
    return {};
}

// A string field's value: absent, null and a non-string are "" (Go's decoder
// refuses a non-string before this runs; a null leaves "").
std::string string_field(const json::Value &doc, std::string_view key) {
    if (const json::Value *v = field(doc, key); v != nullptr && v->kind() == json::Value::Kind::String) {
        return v->str();
    }
    return {};
}

// An int field's value. Go's Default on an absent key: FALLBACK, which is the
// struct's tag or the value initPipeline writes; the rules of validate then
// apply to it exactly as to a value the file names.
int64_t int_field(const json::Value &doc, std::string_view key, int64_t fallback) {
    if (const json::Value *v = field(doc, key); v != nullptr && v->kind() == json::Value::Kind::Int) {
        return v->integer();
    }
    return fallback;
}

std::vector<std::string> strings_field(const json::Value &doc, std::string_view key) {
    std::vector<std::string> out;
    if (const json::Value *v = field(doc, key); v != nullptr && v->is_array()) {
        for (const json::Value &item : v->array()) {
            if (item.kind() == json::Value::Kind::String) {
                out.push_back(item.str());
            } else if (item.kind() == json::Value::Kind::Null) {
                out.emplace_back();
            }
        }
    }
    return out;
}

// strings.HasPrefix(a, b+"/") for validate's nesting rule.
bool inside(std::string_view inner, std::string_view outer) { return inner.starts_with(std::string(outer) + "/"); }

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
    auto parsed = json::parse(data);
    if (!parsed) {
        // encoding/json's syntax text (json_go.cpp), as parseConfig's %w
        // carries it.
        return std::unexpected("config loader: parse " + at + ": " + parsed.error());
    }
    if (!parsed->is_object()) {
        // Go: "json: cannot unmarshal <type> into Go value of type
        // engine.Config" (the type's package name, not main.Config).
        return std::unexpected("config loader: parse " + at + ": json: cannot unmarshal " +
                               json_type_name(*parsed) + " into Go value of type engine.Config");
    }
    // DisallowUnknownFields (config.go:264) is checked while Go decodes, so
    // an unknown key found before a badly typed value is reported first; the
    // document's order is what Go walks.
    for (const auto &[key, value] : parsed->object()) {
        (void)value;
        if (!known_key(key)) {
            return std::unexpected("config loader: parse " + at + ": json: unknown field " + go_q(key));
        }
    }
    if (const std::string type_error_text = decode_type_error(*parsed); !type_error_text.empty()) {
        return std::unexpected("config loader: parse " + at + ": " + type_error_text);
    }
    ControlConfig cfg;
    cfg.path = at;
    cfg.root = string_field(*parsed, "root");
    cfg.socket = string_field(*parsed, "socket");
    cfg.state = string_field(*parsed, "state");
    cfg.view = string_field(*parsed, "view");
    cfg.control = string_field(*parsed, "control");
    cfg.projects = string_field(*parsed, "projects");
    cfg.shadow_root = string_field(*parsed, "shadow_root");
    cfg.previous_log_file = string_field(*parsed, "previous_log_file");
    cfg.log_file = string_field(*parsed, "log_file");
    cfg.project_paths = strings_field(*parsed, "project_paths");
    cfg.protect = strings_field(*parsed, "protect");
    cfg.user_quota = string_field(*parsed, "user_quota");
    // A key the file does not name is the struct's zero: config.go declares
    // no tag defaults (600 and 60 are initPipeline's write, not the struct's),
    // and validate judges an unnamed key's zero like any other value
    // (all-missing, s9_config.py).
    cfg.log_max_bytes = int_field(*parsed, "log_max_bytes", 0);
    cfg.service_memory_max_bytes = int_field(*parsed, "service_memory_max_bytes", 0);
    cfg.line_max_bytes = int_field(*parsed, "line_max_bytes", 0);
    cfg.log_keep = int_field(*parsed, "log_keep", 0);
    cfg.migrations_log_max_bytes = int_field(*parsed, "migrations_log_max_bytes", 0);
    cfg.checkpoint_depth = int_field(*parsed, "checkpoint_depth", 0);
    cfg.maintenance_every = int_field(*parsed, "maintenance_every", 0);
    cfg.maintenance_interval_seconds = int_field(*parsed, "maintenance_interval_seconds", 0);
    cfg.maintenance_min_interval_seconds = int_field(*parsed, "maintenance_min_interval_seconds", 0);
    cfg.lock_timeout_seconds = int_field(*parsed, "lock_timeout_seconds", 0);
    cfg.publication_wait_seconds = int_field(*parsed, "publication_wait_seconds", 0);
    cfg.max_clients = int_field(*parsed, "max_clients", 0);
    cfg.max_clients_per_uid = int_field(*parsed, "max_clients_per_uid", 0);
    cfg.read_only_clients = int_field(*parsed, "read_only_clients", 0);
    cfg.readonly_plugin_timeout_seconds = int_field(*parsed, "readonly_plugin_timeout_seconds", 0);
    cfg.sweep_timeout_seconds = int_field(*parsed, "sweep_timeout_seconds", 0);
    cfg.restore_timeout_seconds = int_field(*parsed, "restore_timeout_seconds", 0);
    cfg.reap_interval_seconds = int_field(*parsed, "reap_interval_seconds", 0);
    cfg.request_timeout_seconds = int_field(*parsed, "request_timeout_seconds", 0);
    cfg.cleanup_timeout_seconds = int_field(*parsed, "cleanup_timeout_seconds", 0);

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
    // configured directory. Go reads a map here and joins its problems in
    // Go's sorted order (README's finding 4, s9_config.py: state before
    // socket, log_file before projects); this walks INNER and OUTER in the
    // names' sorted order, so any two problems come out sorted too.
    {
        const std::pair<std::string_view, const std::string *> all[] = {
            {"control", &cfg.control}, {"log_file", &cfg.log_file},   {"projects", &cfg.projects},
            {"root", &cfg.root},       {"socket", &cfg.socket},       {"state", &cfg.state},
            {"view", &cfg.view}};
        const std::pair<std::string_view, const std::string *> dirs[] = {
            {"projects", &cfg.projects}, {"root", &cfg.root}, {"state", &cfg.state}, {"view", &cfg.view}};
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

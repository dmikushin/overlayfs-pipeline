// SPDX-License-Identifier: GPL-2.0-or-later
//
// The daemon's config file as a request child reads it: loadConfig
// (internal/engine/config.go:238-250), readConfigFile (config.go:253-259) and
// parseConfig (config.go:262-274). The struct is config.go's Config, and the
// keys here are the ones the sweep command reads: Root, State, Projects,
// LockTimeoutSeconds, SweepTimeoutSeconds, Protect, ProjectPaths (and the
// Layout slots the project and store readers take). Every other key of the Go
// struct is known by name, so a config this release wrote loads; a key the
// struct does not have is Go's refusal (decoder.DisallowUnknownFields).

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

// Go's json quote for a key, in a refusal that names an unknown one.
std::string quoted(std::string_view text) {
    std::string out = "\"";
    for (char ch : text) {
        if (ch == '"' || ch == '\\') {
            out.push_back('\\');
        }
        out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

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

std::string string_field(const json::Value &doc, std::string_view key) {
    if (const json::Value *v = field(doc, key); v != nullptr && v->kind() == json::Value::Kind::String) {
        return v->str();
    }
    return {};
}

int int_field(const json::Value &doc, std::string_view key, int fallback) {
    if (const json::Value *v = field(doc, key); v != nullptr && v->kind() == json::Value::Kind::Int) {
        return static_cast<int>(v->integer());
    }
    return fallback;
}

std::vector<std::string> strings_field(const json::Value &doc, std::string_view key) {
    std::vector<std::string> out;
    if (const json::Value *v = field(doc, key); v != nullptr && v->is_array()) {
        for (const json::Value &item : v->array()) {
            if (item.kind() == json::Value::Kind::String) {
                out.push_back(item.str());
            }
        }
    }
    return out;
}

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
        return std::unexpected("config loader: parse " + at + ": " + parsed.error());
    }
    if (!parsed->is_object()) {
        // Go: "json: cannot unmarshal <type> into Go value of type main.Config".
        const std::string shape = parsed->is_array() ? "array" : (parsed->kind() == json::Value::Kind::String
                                                                      ? "string"
                                                                      : parsed->dump());
        return std::unexpected("config loader: parse " + at +
                               ": json: cannot unmarshal " + shape + " into Go value of type main.Config");
    }
    for (const auto &[key, value] : parsed->object()) {
        (void)value;
        if (!known_key(key)) {
            return std::unexpected("config loader: parse " + at + ": json: unknown field " + quoted(key));
        }
    }
    ControlConfig cfg;
    cfg.path = at;
    cfg.root = string_field(*parsed, "root");
    cfg.socket = string_field(*parsed, "socket");
    cfg.state = string_field(*parsed, "state");
    cfg.view = string_field(*parsed, "view");
    cfg.log_file = string_field(*parsed, "log_file");
    cfg.projects = string_field(*parsed, "projects");
    cfg.lock_timeout_seconds = int_field(*parsed, "lock_timeout_seconds", 600);
    cfg.sweep_timeout_seconds = int_field(*parsed, "sweep_timeout_seconds", 60);
    cfg.protect = strings_field(*parsed, "protect");
    cfg.project_paths = strings_field(*parsed, "project_paths");
    // config.go:300-313: the four required paths, with Go's sentence for each
    // one that is not absolute (or is /). The sweep reads the store at Root
    // and the state at State; a missing one must not become a sweep of a
    // path the config never named.
    std::vector<std::string> problems;
    const std::pair<std::string_view, const std::string *> required[] = {
        {"root", &cfg.root}, {"socket", &cfg.socket}, {"state", &cfg.state}, {"view", &cfg.view}};
    for (const auto &[key, value] : required) {
        // absolute() (config.go:590): "/" is absolute, filepath.Clean keeps
        // the value (no "." or ".." segment, a trailing "/" is removed by
        // Clean, so it would not), and it is not the root itself.
        if (absolute(*value)) {
            continue;
        }
        problems.push_back(std::string(key) + " must be an absolute canonical path other than /, got " +
                           json::Value::string(*value).dump());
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

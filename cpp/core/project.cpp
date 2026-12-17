// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/project.hpp"

#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <type_traits>

#include "core/cancel_context.hpp"
#include "core/control_protocol.hpp"
#include "core/git_source.hpp"
#include "core/json_go.hpp"
#include "core/control_config.hpp"
#include "core/killpoint.hpp"
#include "core/lock.hpp"
#include "core/overlay_base.hpp"
#include "core/path_util.hpp"
#include "core/project_claim.hpp"
#include "core/snapclient.hpp"
#include "core/snapstore.hpp"
#include "core/sysx.hpp"
#include "sys/stdfs.hpp"

namespace ws {

std::string slog_text_line(std::string_view message, const std::vector<std::pair<std::string, std::string>> &attrs,
                           std::string_view level);

std::expected<ProjectFile, IoError> decode_project_yaml(std::string_view data);

std::expected<void, IoError> import_modules_in(const GitSourceProject &project, const std::string *modules,
                                               std::string_view commit, const std::string &repo);

namespace {

constexpr int kTmpfsMagic = 0x01021994;

struct Fail {
    int errno_value = 0;
    std::string text;
    IoError::Classification classification = IoError::Classification::Default;
    template <typename T>
    operator std::expected<T, IoError>() const {
        IoError error{errno_value, text};
        error.classification = classification;
        return std::unexpected(std::move(error));
    }
};

Fail fail(int errno_value, std::string text = {},
          IoError::Classification classification = IoError::Classification::Default) {
    return Fail{errno_value, std::move(text), classification};
}

/// loadProject's usage-class refusal (project.go: usageError): the stored
/// project cannot be used as named, and the command exits 2.
Fail fail_usage(int errno_value, std::string text) {
    return fail(errno_value, std::move(text), IoError::Classification::Usage);
}

std::string project_join_path(std::string_view dir, std::string_view name) {
    if (dir.empty()) {
        return std::string(name);
    }
    if (name.empty()) {
        return std::string(dir);
    }
    std::string out(dir);
    if (out.back() != '/') {
        out.push_back('/');
    }
    out.append(name);
    return out;
}

std::string directory_of(std::string_view path) {
    const auto slash = path.rfind('/');
    if (slash == std::string_view::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return std::string(path.substr(0, slash));
}

std::expected<void, IoError> project_mkdir_all_0700(const std::string &path) {
    if (path.empty() || path == "/") {
        return {};
    }
    if (auto made = ovl::sys::stdfs::create_dir_all(path); !made && made.error() != EEXIST) {
        return fail(made.error());
    }
    return {};
}

std::expected<void, IoError> remove_all(const std::string &path) {
    auto st = ovl::sys::stdfs::symlink_metadata(path);
    if (!st) {
        if (st.error() == ENOENT) {
            return {};
        }
        return fail(st.error());
    }
    if (S_ISDIR(st->st_mode)) {
        if (auto removed = ovl::sys::stdfs::remove_dir_all(path); !removed && removed.error() != ENOENT) {
            return fail(removed.error());
        }
        return {};
    }
    if (auto removed = ovl::sys::stdfs::remove_file(path); !removed && removed.error() != ENOENT) {
        return fail(removed.error());
    }
    return {};
}

std::optional<ProjectConfig> &recovery_config_slot() {
    static std::optional<ProjectConfig> slot;
    return slot;
}

ProjectConfig config_from_layout(const Layout &layout) {
    if (const auto &slot = recovery_config_slot()) {
        if (slot->layout.state == layout.state && slot->layout.projects == layout.projects) {
            ProjectConfig cfg = *slot;
            cfg.layout = layout;
            return cfg;
        }
    }
    ProjectConfig cfg;
    cfg.layout = layout;
    return cfg;
}

bool parse_i64(std::string_view text, int64_t &out) {
    if (text.empty()) {
        return false;
    }
    std::size_t i = 0;
    int sign = 1;
    if (text[0] == '+' || text[0] == '-') {
        sign = text[0] == '-' ? -1 : 1;
        ++i;
    }
    if (i >= text.size()) {
        return false;
    }
    int64_t value = 0;
    for (; i < text.size(); ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return false;
        }
        value = value * 10 + (text[i] - '0');
    }
    out = sign * value;
    return true;
}

std::pair<int, bool> peer_uid() {
    const std::string value = sysx::get_env("BUILD_SNAPSHOTTER_PEER_UID");
    int64_t uid = 0;
    if (value.empty() || !parse_i64(value, uid)) {
        return {0, false};
    }
    return {static_cast<int>(uid), true};
}



std::string name_rule() {
    return "^[a-z0-9][a-z0-9-]{0,63}$ (a-z, 0-9 and '-', at most 64 characters)";
}

bool absolute_path(std::string_view path) {
    return path.size() > 1 && path.front() == '/' && clean_path(path) == path;
}

std::vector<std::string> pipeline_dirs(const ProjectConfig &cfg) {
    std::vector<std::string> dirs;
    const auto add = [&](std::string_view own) {
        if (!own.empty() && own != ".") {
            dirs.emplace_back(own);
        }
    };
    add(cfg.layout.root);
    add(cfg.layout.state);
    add(cfg.view);
    add(cfg.layout.projects);
    if (!cfg.socket.empty()) {
        add(directory_of(cfg.socket));
    }
    if (!cfg.log_file.empty()) {
        add(directory_of(cfg.log_file));
    }
    if (!cfg.layout.control.empty()) {
        add(directory_of(cfg.layout.control));
    }
    return dirs;
}

std::string double_text(double value) {
    if (value == std::trunc(value) && std::abs(value) < 1e15) {
        return std::to_string(static_cast<long long>(value));
    }
    std::string text = std::to_string(value);
    while (text.find('.') != std::string::npos && (text.back() == '0' || text.back() == '.')) {
        const bool dot = text.back() == '.';
        text.pop_back();
        if (dot) {
            break;
        }
    }
    return text;
}

std::string slash_clean(std::string_view path) {
    std::vector<std::string> parts;
    std::string cur;
    const auto flush = [&] {
        if (cur.empty() || cur == ".") {
            cur.clear();
            return;
        }
        if (cur == "..") {
            if (!parts.empty()) {
                parts.pop_back();
            } else {
                parts.push_back(cur);
            }
        } else {
            parts.push_back(cur);
        }
        cur.clear();
    };
    for (char c : path) {
        if (c == '/') {
            flush();
        } else {
            cur.push_back(c);
        }
    }
    flush();
    std::string out;
    for (const std::string &part : parts) {
        if (!out.empty()) {
            out.push_back('/');
        }
        out += part;
    }
    return out;
}

bool build_dir_ok(std::string_view d) {
    if (d.empty() || d == "." || d.front() == '/' || slash_clean(d) != d || d == ".." || d.starts_with("../") ||
        d.find(':') != std::string_view::npos || d.find(',') != std::string_view::npos) {
        return false;
    }
    return true;
}

std::expected<ProjectFile, IoError> parse_project_file_impl(const ProjectConfig &cfg, std::string_view data) {
    auto decoded = decode_project_yaml(data);
    if (!decoded) {
        // project.go parseProjectFile wraps both the decoder's error and the
        // validation problems in usageError, so the command exits 2.
        IoError error = decoded.error();
        error.classification = IoError::Classification::Usage;
        return std::unexpected(std::move(error));
    }
    ProjectFile file = std::move(*decoded);
    std::vector<std::string> problems;
    if (file.version != 1) {
        problems.push_back("version must be 1, got " + std::to_string(file.version));
    }
    if (file.restart.empty()) {
        file.restart = "unless-stopped";
    } else if (file.restart != "no" && file.restart != "unless-stopped") {
        problems.push_back("restart must be no or unless-stopped, got " + go_quote(clip_client(file.restart)));
    }
    if (!project_name_ok(file.project)) {
        problems.push_back("project " + go_quote(clip_client(file.project)) + " must match " + name_rule());
    }
    for (const std::string_view prefix : {"flat-", "build-", "ckpt-", "arch-", "rest-"}) {
        if (file.project.starts_with(prefix)) {
            problems.push_back("project " + go_quote(clip_client(file.project)) + " starts with " + std::string(prefix) +
                               ", a reserved snapshot prefix");
        }
    }
    if (file.has_folder) {
        if (file.folder.lease_idle_seconds && *file.folder.lease_idle_seconds < 0) {
            problems.push_back("folder.lease_idle_seconds must be >= 0, got " +
                               double_text(*file.folder.lease_idle_seconds));
        }
        for (const auto &entry : {std::pair{"folder.max_upper_bytes", file.folder.max_upper_bytes},
                                  std::pair{"folder.trash_max_bytes", file.folder.trash_max_bytes}}) {
            if (!entry.second.empty()) {
                if (auto parsed = parse_size(entry.second); !parsed) {
                    problems.push_back(std::string(entry.first) + ": " + parsed.error());
                }
            }
        }
        for (const std::string &dir : file.folder.build_dirs) {
            if (!build_dir_ok(dir)) {
                problems.push_back("folder.build_dirs entry " + go_quote(clip_client(dir)) +
                                   " must be a clean relative path inside the tree (not the root, no \"..\", \":\" or \",\")");
            }
        }
    }
    if (!file.path.empty()) {
        if (!absolute_path(file.path)) {
            problems.push_back("path " + go_quote(clip_client(file.path)) + " must be an absolute canonical path");
        } else {
            bool under = false;
            for (const std::string &prefix : cfg.project_paths) {
                if (file.path.starts_with(prefix + "/")) {
                    under = true;
                    break;
                }
            }
            if (!under) {
                std::string listed;
                for (const std::string &prefix : cfg.project_paths) {
                    if (!listed.empty()) {
                        listed.push_back(' ');
                    }
                    listed += prefix;
                }
                problems.push_back("path " + go_quote(clip_client(file.path)) +
                                   " is not under an allowed prefix (config project_paths: " + listed + ")");
            }
            for (const std::string &own : pipeline_dirs(cfg)) {
                if (overlaps_dir(file.path, own)) {
                    problems.push_back("path " + go_quote(clip_client(file.path)) + " overlaps the pipeline's directory " + own);
                }
            }
        }
    }
    if (!problems.empty()) {
        return fail_usage(EINVAL, "project file: " + join_problems(problems));
    }
    return file;
}


std::string shadow_root_of(const ProjectConfig &cfg) {
    if (!cfg.shadow_root.empty()) {
        return cfg.shadow_root;
    }
    if (!cfg.layout.root.empty()) {
        struct statfs fs {};
        if (::statfs(cfg.layout.root.c_str(), &fs) == 0 && fs.f_type != kTmpfsMagic) {
            return project_join_path(directory_of(cfg.layout.root), "shadow");
        }
    }
    return cfg.layout.projects;
}

std::expected<void, IoError> prepare_path(std::string_view path) {
    if (path.empty() || path.front() != '/') {
        return fail(EINVAL, "up: path " + std::string(path) + " must be absolute");
    }
    std::string built;
    std::size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') {
            ++i;
        }
        if (i >= path.size()) {
            break;
        }
        const std::size_t slash = path.find('/', i);
        const std::string part(path.substr(i, slash == std::string_view::npos ? path.size() - i : slash - i));
        i = slash == std::string_view::npos ? path.size() : slash + 1;
        if (part.empty() || part == "." || part == "..") {
            return fail(EINVAL, "up: path " + std::string(path) + " is not canonical");
        }
        built.push_back('/');
        built += part;
        struct stat st {};
        if (::lstat(built.c_str(), &st) != 0) {
            if (errno != ENOENT) {
                return fail(errno, "up: path " + std::string(path) + ": " + IoError{errno}.to_string());
            }
            if (::mkdir(built.c_str(), 0700) != 0 && errno != EEXIST) {
                return fail(errno, "up: path " + std::string(path) + ": " + IoError{errno}.to_string());
            }
            continue;
        }
        if (S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) {
            return fail(EINVAL, "up: path " + std::string(path) + ": " + built +
                                    " is a symlink or not a directory; symlinks are refused in the build path");
        }
    }
    struct stat st {};
    if (::stat(std::string(path).c_str(), &st) != 0) {
        return fail(errno);
    }
    if (st.st_uid != static_cast<uid_t>(::geteuid())) {
        return fail(EPERM, "up: path " + std::string(path) + " belongs to uid " + std::to_string(st.st_uid) +
                               ", not to the service");
    }
    if (::chmod(std::string(path).c_str(), 0700) != 0) {
        return fail(errno);
    }
    return {};
}

std::expected<UpLockHold, IoError> project_up_lock(const Layout &layout, std::string_view name, std::string_view what,
                                                   std::chrono::milliseconds wait = {}) {
    bool lock_phase_failed = false;
    auto hold = write_up_marker(layout, name, what, wait, &lock_phase_failed);
    if (hold || !lock_phase_failed) {
        return hold;
    }
    // Go's upLockWithin (project.go:1090-1101): every lockFile failure (its
    // mkdir, open or flock, timeout included) is the refusal naming the
    // marker's holder when one reads, else the error it returned.
    const std::string marker = project_join_path(project_join_path(layout.state, "runtime"), std::string(name) + ".up.json");
    auto bytes = read_exact(marker);
    if (bytes) {
        auto parsed = json::parse(*bytes);
        if (parsed && parsed->is_object()) {
            const json::Value *w = parsed->field("what");
            const json::Value *pid = parsed->field("pid");
            const json::Value *since = parsed->field("since");
            const bool types_ok = (w == nullptr || w->kind() == json::Value::Kind::String) &&
                                  (pid == nullptr || pid->kind() == json::Value::Kind::Int) &&
                                  (since == nullptr || since->kind() == json::Value::Kind::String);
            if (types_ok) {
                const std::string held_what = w != nullptr ? w->str() : std::string();
                const std::string held_since = since != nullptr ? since->str() : std::string();
                const int64_t held_pid = pid != nullptr ? pid->integer() : 0;
                return fail(EAGAIN, "project " + std::string(name) + ": " + held_what + " since " + held_since +
                                        " (pid " + std::to_string(held_pid) + "); retry when it is done");
            }
        }
    }
    return fail(EAGAIN, "project " + std::string(name) + ": another up, down or restore is running (" +
                            hold.error().to_string() + "); retry when it is done");
}

std::expected<ovl::sys::UniqueFd, IoError> state_lock(const ProjectConfig &cfg, std::string_view name) {
    return project_flock(cfg.layout.state, "project-" + std::string(name) + ".lock", cfg.lock_timeout,
                         "project " + std::string(name) + " state");
}

std::string record_path(const Layout &layout, std::string_view name) {
    return project_join_path(layout.projects, std::string(name) + ".json");
}

void warn_line(std::string_view msg, std::string_view project, std::string_view extra = {}) {
    std::vector<std::pair<std::string, std::string>> attrs = {
        {"component", "workspaced"}, {"project", std::string(project)}};
    if (!extra.empty()) {
        const std::size_t equals = extra.find('=');
        if (equals != std::string_view::npos) {
            attrs.emplace_back(extra.substr(0, equals), extra.substr(equals + 1));
        }
    }
    std::fputs(ws::slog_text_line(msg, attrs, "WARN").c_str(), stderr);
}

bool record_exists(const Layout &layout, std::string_view name) {
    auto present = ovl::sys::stdfs::exists(record_path(layout, name));
    return present && *present;
}

std::vector<ClaimedProject> recorded_claims(const ProjectConfig &cfg) {
    std::vector<ClaimedProject> out;
    auto entries = ovl::sys::stdfs::read_dir(cfg.layout.projects);
    if (!entries) {
        return out;
    }
    for (const auto &entry : *entries) {
        if (!entry.ok() || !entry.name.ends_with(".json")) {
            continue;
        }
        const std::string name = entry.name.substr(0, entry.name.size() - 5);
        auto loaded = load_project(cfg, name);
        if (!loaded) {
            skip_broken_project("project claims", name, loaded.error());
            continue;
        }
        out.emplace_back(name, claim_claims(loaded->file.path));
    }
    std::sort(out.begin(), out.end(), [](const ClaimedProject &a, const ClaimedProject &b) { return a.first < b.first; });
    return out;
}

GitSourceProject git_project(const ProjectConfig &cfg, const ProjectFile &file) {
    GitSourceProject project;
    project.name = file.project;
    project.repo = project_join_path(cfg.layout.projects, file.project + ".git");
    project.projects = cfg.layout.projects;
    project.state = cfg.layout.state;
    project.path = file.path;
    project.lock_wait = cfg.lock_wait;
    project.lock_timeout = cfg.lock_timeout;
    project.info = cfg.info;
    return project;
}

std::expected<std::string, IoError> published_of(const std::string &repo, std::string_view name) {
    auto text = git_in_dir(repo, {"rev-parse", "--verify", std::string(kPublishedRef)});
    if (!text) {
        return fail(text.error().errno_value, "up: read the published line of " + std::string(name) + ": " +
                                                  text.error().to_string());
    }
    return *text;
}

void drop_killed_up(const Layout &layout, std::string_view name) {
    const std::string path = up_journal_path(layout, name);
    auto opened = ovl::sys::stdfs::open(path, O_RDWR, 0);
    if (!opened) {
        return;
    }
    auto locked = lock_within(opened->as_raw_fd(), LockMode::Exclusive, std::chrono::milliseconds{0}, "up journal", path);
    if (!locked) {
        return;
    }
    (void)ovl::sys::stdfs::remove_file(path);
}

std::string lease_key(std::string_view name) {
    for (const std::string_view prefix : {"build-", "ckpt-", "arch-", "rest-"}) {
        if (name.size() >= prefix.size() + 32 && name.starts_with(prefix)) {
            bool hex = true;
            for (std::size_t i = 0; i < 32; ++i) {
                const char c = name[prefix.size() + i];
                if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                    hex = false;
                    break;
                }
            }
            if (hex) {
                return std::string(name.substr(0, prefix.size() + 32));
            }
        }
    }
    return std::string(name);
}

struct LeaseHold {
    ovl::sys::UniqueFd fd;
    bool held = false;
    bool failed = false;
};

LeaseHold probe_lease(const std::string &path) {
    LeaseHold out;
    auto opened = ovl::sys::stdfs::open(path, O_RDWR, 0);
    if (!opened) {
        if (opened.error() != ENOENT) {
            out.failed = true;
        }
        return out;
    }
    auto locked = lock_within(opened->as_raw_fd(), LockMode::Exclusive, std::chrono::milliseconds{0}, "lease", path);
    if (!locked) {
        if (locked.error().errno_value == ETIMEDOUT) {
            out.held = true;
        } else {
            out.failed = true;
        }
        return out;
    }
    out.fd = std::move(*opened);
    return out;
}

std::vector<std::string> project_folders(const Layout &layout, std::string_view name) {
    std::vector<std::string> ids;
    const std::string dir = folder_state_dir(layout);
    auto entries = ovl::sys::stdfs::read_dir(dir);
    if (!entries) {
        return ids;
    }
    for (const auto &entry : *entries) {
        if (!entry.ok() || !entry.name.ends_with(".json")) {
            continue;
        }
        auto bytes = ovl::sys::stdfs::read_to_string(entry.path);
        if (!bytes) {
            continue;
        }
        auto parsed = json::parse(*bytes);
        if (!parsed || !parsed->is_object()) {
            continue;
        }
        const json::Value *project = parsed->field("project");
        if (project && project->kind() == json::Value::Kind::String && project->str() == name) {
            ids.push_back(entry.name.substr(0, entry.name.size() - 5));
        }
    }
    std::sort(ids.begin(), ids.end());
    return ids;
}

struct JournalGuard {
    UpJournalHold hold;
    ~JournalGuard() { hold.end(); }
};

} // namespace

// parseSize (project.go:386): a positive decimal with optional K, M, G, T.
// The digits follow strconv.ParseUint(text, 10, 64): an optional leading '+'
// and the full uint64 range, an overflow or any other character refused.
std::expected<uint64_t, std::string> parse_size(std::string text) {
    uint64_t multiplier = 1;
    if (!text.empty()) {
        const char unit = text.back();
        uint64_t factor = 0;
        if (unit == 'K') {
            factor = 1ULL << 10;
        } else if (unit == 'M') {
            factor = 1ULL << 20;
        } else if (unit == 'G') {
            factor = 1ULL << 30;
        } else if (unit == 'T') {
            factor = 1ULL << 40;
        }
        if (factor != 0) {
            multiplier = factor;
            text.pop_back();
        }
    }
    std::size_t at = 0;
    if (at < text.size() && text[at] == '+') {
        ++at;
    }
    bool ok = at < text.size();
    uint64_t value = 0;
    for (; ok && at < text.size(); ++at) {
        const char c = text[at];
        if (c < '0' || c > '9') {
            ok = false;
            break;
        }
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (value > (UINT64_MAX - digit) / 10) {
            ok = false;
            break;
        }
        value = value * 10 + digit;
    }
    if (!ok || value == 0) {
        return std::unexpected("size \"" + clip_client(text) +
                               "\" must be a positive number with an optional K, M, G or T");
    }
    return value * multiplier;
}

void set_project_recovery_config(std::optional<ProjectConfig> cfg) { recovery_config_slot() = std::move(cfg); }

std::expected<UpLockHold, IoError> acquire_project_up_lock(const Layout &layout, std::string_view name,
                                                           std::string_view what) {
    return project_up_lock(layout, name, what);
}

std::expected<void, IoError> prepare_project_path(std::string_view path) { return prepare_path(path); }

namespace {
std::mutex broken_projects_mutex;
std::map<std::string, std::string> broken_projects;
}

void skip_broken_project(std::string_view pass, std::string_view name, const IoError &error) {
    if (error.errno_value == ENOENT) {
        return;
    }
    std::lock_guard lock(broken_projects_mutex);
    auto [at, inserted] = broken_projects.emplace(std::string(name), error.to_string());
    if (!inserted && at->second == error.to_string()) {
        return;
    }
    at->second = error.to_string();
    std::fputs(ws::slog_text_line("stored project skipped: it does not load, every pass over the projects leaves it out until up stores a file that loads; the other projects are served",
                                  {{"component", "workspaced"}, {"project", std::string(name)}, {"pass", std::string(pass)},
                                   {"error", error.to_string()}},
                                  "ERROR")
                   .c_str(),
               stderr);
}

void project_loads(std::string_view name) {
    std::lock_guard lock(broken_projects_mutex);
    if (broken_projects.erase(std::string(name)) != 0) {
        std::fputs(ws::slog_text_line("stored project loads again; passes over the projects include it",
                                      {{"component", "workspaced"}, {"project", std::string(name)}}, "INFO")
                       .c_str(),
                   stderr);
    }
}

std::string project_state_bytes(std::string_view file, int64_t epoch, bool down, int64_t owner, std::string_view kind) {
    std::vector<std::pair<std::string, json::Value>> fields = {
        {"file", json::Value::string(std::string(file))},
        {"epoch", json::Value::integer(epoch)},
        {"down", json::Value::boolean(down)},
    };
    if (owner != 0) {
        fields.emplace_back("owner", json::Value::integer(owner));
    }
    if (!kind.empty()) {
        fields.emplace_back("kind", json::Value::string(std::string(kind)));
    }
    return json::Value::object(std::move(fields)).dump() + "\n";
}

std::expected<ProjectFile, IoError> parse_project_file(const ProjectConfig &cfg, std::string_view data) {
    return parse_project_file_impl(cfg, data);
}

bool project_name_ok(std::string_view name) {
    if (name.empty() || name.size() > static_cast<std::size_t>(kMaxProjectName)) {
        return false;
    }
    const auto ok = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
    };
    if (name[0] == '-' || !ok(name[0])) {
        return false;
    }
    return std::all_of(name.begin(), name.end(), ok);
}

std::expected<ProjectRecord, IoError> load_project(const ProjectConfig &cfg, std::string_view name) {
    if (cfg.layout.projects.empty()) {
        return fail_usage(EINVAL, "config " + cfg.config_path + " has no projects directory");
    }
    if (!project_name_ok(name)) {
        return fail_usage(EINVAL, "project name \"" + clip_client(name) + "\" must match " + name_rule());
    }
    ProjectRecord record;
    record.name = std::string(name);
    record.repo = project_join_path(cfg.layout.projects, std::string(name) + ".git");
    const std::string path = record_path(cfg.layout, name);
    auto bytes = ovl::sys::stdfs::read_to_string(path);
    if (!bytes) {
        if (bytes.error() == ENOENT) {
            return fail(ENOENT, "project " + std::string(name) + " does not exist on this service");
        }
        return fail(bytes.error());
    }
    // json.Unmarshal into projectState (project.go:419-437). A record Go
    // cannot read is an ordinary error, so the exit is 1 and not 2 (measured:
    // Go's own workspaced on each malformed record below). Its sentences are
    // the decoder's control_config.cpp already states for the config file:
    // the scanner's syntax text, "json: cannot unmarshal <type> into Go
    // struct field projectState.<field> of type <go type>", and, for a
    // document that is not an object, "json: cannot unmarshal <type> into Go
    // value of type engine.projectState". Go fills the fields in declaration
    // order and stops at the first it cannot take; so does the walk here.
    auto parse_its_record = [&](const std::string &why) {
        return fail(0, "project " + std::string(name) + ": parse its record: " + why);
    };
    std::vector<std::pair<std::string, JsonMember>> members;
    std::string decode_error;
    if (!go_json_members(*bytes, "engine.projectState", members, decode_error)) {
        return parse_its_record(decode_error);
    }
    const auto member = [&members](std::string_view key) -> const JsonMember * {
        for (const auto &[member_key, value] : members) {
            if (member_key == key) {
                return &value;
            }
        }
        return nullptr;
    };
    // The refusal at a field: KIND is the value's encoding/json type name,
    // the number's own text included for a number ("number 1.5").
    const auto type_error = [&](const JsonMember &value, const char *go_field, const char *go_type) {
        const std::string kind = value.kind == "number" ? "number " + value.text : value.kind;
        return parse_its_record(go_json_field_type_error(kind, "projectState", go_field, go_type));
    };
    if (const JsonMember *file = member("file"); file != nullptr && file->kind != "null") {
        if (file->kind != "string") {
            return type_error(*file, "file", "string");
        }
        record.file_text = file->text;
    }
    if (const JsonMember *epoch = member("epoch"); epoch != nullptr && epoch->kind != "null") {
        if (epoch->kind != "number" || !go_json_int64_takes(epoch->text)) {
            return type_error(*epoch, "epoch", "int");
        }
        record.epoch = go_json_int64(epoch->text);
    }
    if (const JsonMember *down = member("down"); down != nullptr && down->kind != "null") {
        if (down->kind != "bool") {
            return type_error(*down, "down", "bool");
        }
        record.down = down->boolean;
    }
    if (const JsonMember *owner = member("owner"); owner != nullptr && owner->kind != "null") {
        if (owner->kind != "number" || !go_json_int64_takes(owner->text)) {
            return type_error(*owner, "owner", "int");
        }
        record.owner = go_json_int64(owner->text);
    }
    if (const JsonMember *kind = member("kind"); kind != nullptr && kind->kind != "null") {
        if (kind->kind != "string") {
            return type_error(*kind, "kind", "string");
        }
        record.kind = kind->text;
    }
    auto spec = parse_project_file(cfg, record.file_text);
    if (!spec) {
        IoError error{spec.error().errno_value,
                      "stored file of project " + std::string(name) + ": " + spec.error().to_string()};
        error.classification = spec.error().classification;
        return std::unexpected(std::move(error));
    }
    record.file = std::move(*spec);
    project_loads(name);
    return record;
}

// sourceCheckout (project.go:593-618): the script `run -commit` executes in a
// fresh snapshot to materialize a commit's source at the project path.
const char *const kSourceCheckout = R"GO(
path=$1 repo=$2 tip=$3 mirrors=$4
modules() {
    local dir=$1 prefix=$2 key name path
    [ -f "$dir/.gitmodules" ] || return 0
    git -C "$dir" config -f .gitmodules --get-regexp "^submodule\..*\.path$" | while read -r key path; do
        name=${key#submodule.}
        name=${name%.path}
        git -C "$dir" config "submodule.$name.url" "$mirrors/$prefix$path.git"
        [ ! -e "$dir/$path/.git" ] || git -C "$dir/$path" remote set-url origin "$mirrors/$prefix$path.git"
        git -C "$dir" -c protocol.file.allow=always -c core.hooksPath=/dev/null submodule update -q --init -- "$path"
        modules "$dir/$path" "$prefix$path/"
    done
}
mount --bind "$PWD" "$path"
cd "$path"
git init -q .
git config core.hooksPath /dev/null
alt=.git/objects/info/alternates
grep -qxF "$repo/objects" "$alt" 2>/dev/null || echo "$repo/objects" >> "$alt"
git fetch -q --no-tags --no-recurse-submodules "$repo" "$tip"
git checkout -q --detach "$tip"
modules . ""
dirty=$(git status --porcelain --ignore-submodules=none)
test -z "$dirty" || { printf "workspaced: the checkout of %s is not clean:\n%s\n" "$tip" "$dirty" >&2; exit 1; }
)GO";

std::expected<SourceSnapshotCommand, IoError> prepare_source_snapshot_command(const ProjectConfig &cfg,
                                                                              const ProjectRecord &project,
                                                                              int64_t epoch, std::string_view tip) {
    if (project.file.path.empty()) {
        return fail(EINVAL, "project " + project.name + " declares no path");
    }
    char self[PATH_MAX];
    const ssize_t self_len = ::readlink("/proc/self/exe", self, sizeof self - 1);
    if (self_len <= 0 || self_len >= static_cast<ssize_t>(sizeof self - 1)) {
        return fail(errno, "readlink /proc/self/exe: " + IoError{errno}.to_string());
    }
    self[self_len] = '\0';
    const std::string name = project.name + "." + std::to_string(epoch) + ".git-" + std::string(tip);
    const int64_t timeout = cfg.readonly_plugin_timeout_seconds == 0 ? 10 : cfg.readonly_plugin_timeout_seconds;
    if (auto plugin = dial_snapshot_plugin(cfg.socket, timeout); !plugin) {
        return fail(EIO, plugin.error());
    }
    auto store = SnapshotStore::open_shared(cfg.layout.root);
    if (!store) {
        return fail(EIO, "open snapshot store " + cfg.layout.root + ": " + store.error().text);
    }
    auto info = store->stat(name);
    if (info && info->kind == SnapKind::Committed) {
        SourceSnapshotCommand out;
        out.noop = true;
        return out;
    }
    std::map<std::string, SnapKind> records;
    auto walked = store->walk([&](const SnapInfo &entry) -> std::expected<void, SnapError> {
        records.emplace(entry.name, entry.kind);
        return {};
    });
    if (!walked) {
        return fail(walked.error().errno_value, walked.error().text);
    }
    std::string parent;
    GitCaptured history = git_capture({"-C", project.repo, "rev-list", "--first-parent", "--max-count=256",
                                       std::string(tip) + "^", "--"});
    if (history.code == 0) {
        const auto is_space = [](char c) {
            return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
        };
        for (std::size_t at = 0; at < history.out.size() && parent.empty();) {
            while (at < history.out.size() && is_space(history.out[at])) ++at;
            const std::size_t start = at;
            while (at < history.out.size() && !is_space(history.out[at])) ++at;
            if (at == start) continue;
            const std::string oid = history.out.substr(start, at - start);
            const std::string candidate = project.name + "." + std::to_string(epoch) + ".git-" + oid;
            for (const std::string &option : {candidate, "flat-" + candidate}) {
                const auto found = records.find(option);
                if (found != records.end() && found->second == SnapKind::Committed) {
                    parent = option;
                    break;
                }
            }
        }
    }
    SourceSnapshotCommand out;
    out.noop = false;
    out.program = std::string(self, static_cast<std::size_t>(self_len));
    out.args = {"run", "-config", cfg.config_path, "-commit", name};
    if (!parent.empty()) {
        out.args.push_back("-generation");
        out.args.push_back(parent);
    }
    const std::string modules = project_join_path(cfg.layout.projects, project.name + ".modules");
    out.args.insert(out.args.end(), {"--", "bash", "-euc", kSourceCheckout, "seed", project.file.path, project.repo,
                                     std::string(tip), modules});
    out.env = {
        {"BUILD_SNAPSHOTTER_CONFIG", cfg.config_path},
        {"OVERLAY_LAND_PROJECT", project.name},
        {"OVERLAY_LAND_REPO", project.repo},
        {"OVERLAY_LAND_MODULES", modules},
        {"OVERLAY_LAND_PATH", project.file.path},
        {"GIT_CONFIG_COUNT", "2"},
        {"GIT_CONFIG_KEY_0", "gc.auto"},
        {"GIT_CONFIG_VALUE_0", "0"},
        {"GIT_CONFIG_KEY_1", "maintenance.auto"},
        {"GIT_CONFIG_VALUE_1", "false"},
    };
    out.dir = project.repo;
    return out;
}

std::expected<void, IoError> save_project_state(const ProjectConfig &cfg, const ProjectRecord &record) {
    if (auto made = project_mkdir_all_0700(cfg.layout.projects); !made) {
        return made;
    }
    return atomic_write(record_path(cfg.layout, record.name),
                        project_state_bytes(record.file_text, record.epoch, record.down, record.owner, record.kind));
}

std::expected<MissingRuntime, IoError> missing_runtime(const ProjectConfig &cfg, const ProjectRecord &project,
                                                       const CancelContext *ctx) {
    MissingRuntime out;
    if (project.file.path.empty()) {
        return out;
    }
    struct stat path_st {};
    if (::stat(project.file.path.c_str(), &path_st) != 0) {
        if (errno == ENOENT) {
            out.missing = "its path " + project.file.path;
        } else {
            return fail(errno, "stat path " + project.file.path + ": " + IoError{errno}.to_string());
        }
    }

    // Go's walkRecords(ctx, sn): a gate whose context ended gets its error
    // wrapped as the walk's failure instead of the records.
    if (ctx != nullptr && ctx->done()) {
        return fail(EINTR, "walk the plugin's snapshot records (" + cfg.socket + "): " + ctx->error());
    }
    auto store = SnapshotStore::open_shared(cfg.layout.root);
    if (!store) {
        return std::unexpected(IoError{store.error().errno_value, store.error().text});
    }
    std::map<std::string, SnapKind> records;
    auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        records.emplace(info.name, info.kind);
        return {};
    });
    if (!walked) {
        return fail(walked.error().errno_value, "walk the plugin's snapshot records (" + cfg.socket + "): " +
                                                   walked.error().text);
    }
    if (ctx != nullptr && ctx->done()) {
        return fail(EINTR, "walk the plugin's snapshot records (" + cfg.socket + "): " + ctx->error());
    }

    std::string generation;
    if (project.kind == "overlay") {
        OverlayConfig overlay;
        overlay.layout = cfg.layout;
        overlay.project_paths = cfg.project_paths;
        OverlayProject base{project.name, project.epoch, project.owner, project.kind, project.down, project.file_text,
                            project.file.path};
        SnapshotRecords snapshots;
        for (const auto &[name, kind] : records) {
            snapshots.emplace(name, std::string(snap_kind_label(kind)));
        }
        auto got = overlay_generation(overlay, base, snapshots);
        if (!got) {
            return std::unexpected(got.error());
        }
        generation = *got;
    } else if (project.kind.empty() || project.kind == "git") {
        const auto git_ctx_error = [&]() {
            return fail(EINTR, "git: find the generation of " + std::string(kPublishedRef) + " in " + project.repo +
                                   ": " + ctx->error());
        };
        auto published = git_in_dir(project.repo, {"rev-parse", "--verify", "--quiet", std::string(kPublishedRef)}, ctx);
        if (ctx != nullptr && ctx->done()) {
            return git_ctx_error();
        }
        if (published) {
            auto history = git_in_dir(project.repo,
                                      {"rev-list", "--first-parent", "--max-count=256", std::string(kPublishedRef), "--"},
                                      ctx);
            if (ctx != nullptr && ctx->done()) {
                return git_ctx_error();
            }
            if (!history) {
                return fail(history.error().errno_value, "git: find the generation of " + std::string(kPublishedRef) +
                                                             " in " + project.repo + ": " + history.error().to_string());
            }
            const std::string prefix = project.name + "." + std::to_string(project.epoch) + ".git-";
            std::size_t at = 0;
            while (at < history->size()) {
                const std::size_t end = history->find_first_of(" \t\n", at);
                const std::string oid = history->substr(at, end - at);
                const std::string candidate = prefix + oid;
                if (const auto found = records.find(candidate); found != records.end() && found->second == SnapKind::Committed) {
                    generation = candidate;
                    break;
                }
                if (const auto flat = records.find("flat-" + candidate);
                    flat != records.end() && flat->second == SnapKind::Committed) {
                    generation = candidate;
                    break;
                }
                if (end == std::string::npos) {
                    break;
                }
                at = history->find_first_not_of(" \t\n", end);
                if (at == std::string::npos) {
                    break;
                }
            }
        }
    } else {
        return fail(EINVAL, "project " + project.name + ": its record names kind " + go_quote(project.kind) +
                                ", and this release knows \"git\" and \"overlay\"");
    }
    out.generation_missing = generation.empty();
    if (out.generation_missing) {
        const std::string absent = "the snapshot of its published line (epoch " + std::to_string(project.epoch) + ")";
        out.missing = out.missing.empty() ? absent : out.missing + ", " + absent;
    }
    return out;
}

std::expected<void, IoError> purge_refusal(std::string_view name, int64_t owner, int uid, bool client) {
    if (!client) {
        return {};
    }
    if (owner == 0) {
        return fail(EINVAL, "project " + std::string(name) +
                                " has no recorded owner, so only the operator can purge it (down -project " +
                                std::string(name) + " -purge as the service user, or -config here)");
    }
    if (owner != uid) {
        return fail(EINVAL, "project " + std::string(name) + " was created by uid " + std::to_string(owner) +
                                ", so only that uid (or the operator) can purge it; your uid " + std::to_string(uid) +
                                " may not");
    }
    return {};
}

std::vector<std::string> git_purge_paths(const ProjectConfig &cfg, std::string_view name) {
    const std::string shadow = shadow_root_of(cfg);
    const std::string repo = project_join_path(shadow, std::string(name) + ".shadow.git");
    return {
        project_join_path(cfg.layout.projects, std::string(name) + ".git"),
        record_path(cfg.layout, name),
        project_join_path(cfg.layout.projects, std::string(name) + ".modules"),
        project_join_path(cfg.layout.projects, std::string(name) + ".live"),
        claim_path(cfg.layout, name),
        repo,
        repo + ".lock",
        project_join_path(directory_of(repo), name),
    };
}

std::expected<void, IoError> run_purge(const Layout &layout, std::string_view name) {
    auto journal = read_purge_journal(layout, name);
    if (!journal) {
        if (journal.error().errno_value == ENOENT) {
            return {};
        }
        return std::unexpected(journal.error());
    }
    for (std::size_t i = 0; i < journal->paths.size(); ++i) {
        if (auto removed = remove_all(journal->paths[i]); !removed) {
            return fail(removed.error().errno_value, "purge of project " + std::string(name) + ": remove " +
                                                         journal->paths[i] + ": " + removed.error().to_string());
        }
        if (i == 0) {
            WS_KILL_POINT("purge-removing");
        }
    }
    return remove_purge_journal(layout, name);
}

std::expected<ovl::sys::UniqueFd, IoError> lock_maintenance(const Layout &layout,
                                                            std::chrono::milliseconds lock_timeout) {
    const std::string locks = project_join_path(layout.state, "locks");
    if (auto made = project_mkdir_all_0700(locks); !made) {
        return std::unexpected(made.error());
    }
    // lockMaintenance (ops.go:252-259): the gate in the same mode, then the
    // maintenance lock; the gate is released once the lock is held, so no new
    // shared holder passes while this one waits. Both waits are LOCK_TIMEOUT,
    // not zero, and both are lock_verified (the inode re-check, lockFile).
    auto gate = lock_verified(project_join_path(locks, "maintenance.gate"), LockMode::Exclusive, lock_timeout,
                              "maintenance gate");
    if (!gate) {
        return std::unexpected(gate.error());
    }
    return lock_verified(project_join_path(locks, "maintenance.lock"), LockMode::Exclusive, lock_timeout, "maintenance");
}

std::expected<int, IoError> release_project_snapshots(const Layout &layout, std::string_view name,
                                                      std::chrono::milliseconds lock_timeout) {
    auto store = SnapshotStore::open_meta(layout.root);
    if (!store) {
        return fail(EIO, "down: open the snapshot store " + layout.root + ": " + store.error().text);
    }
    // lockMaintenance: Go's snapshotter is dialled first, then the two locks
    // are taken (releaseProjectSnapshots, git_source.go:575-588). The gate is
    // held only while the maintenance lock is taken, then released.
    auto maint = lock_maintenance(layout, lock_timeout);
    if (!maint) {
        return std::unexpected(maint.error());
    }
    int removed = 0;
    const std::string prefix = std::string(name) + ".";
    const std::string flat = "flat-" + std::string(name) + ".";
    for (;;) {
        std::vector<SnapInfo> records;
        auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
            records.push_back(info);
            return {};
        });
        if (!walked) {
            return fail(EIO, "down: list snapshots: " + walked.error().text);
        }
        std::vector<std::string> parents;
        for (const SnapInfo &info : records) {
            if (!info.parent.empty()) {
                parents.push_back(info.parent);
            }
        }
        bool progress = false;
        for (const SnapInfo &info : records) {
            if ((!info.name.starts_with(prefix) && !info.name.starts_with(flat)) ||
                std::find(parents.begin(), parents.end(), info.name) != parents.end()) {
                continue;
            }
            const std::string lease = project_join_path(project_join_path(layout.state, "leases"), lease_key(info.name) + ".lease");
            LeaseHold held = probe_lease(lease);
            if (held.failed || held.held) {
                continue;
            }
            auto gone = store->remove(info.name);
            if (!gone && !gone.error().is_not_found()) {
                warn_line("down: remove snapshot failed", info.name, "error=" + gone.error().text);
            } else {
                ++removed;
                progress = true;
                WS_KILL_POINT("down-released-one");
            }
        }
        if (!progress) {
            return removed;
        }
    }
}

std::expected<void, IoError> finish_existing_up(const Layout &layout, std::string_view name, AuditRecordSink *audit) {
    auto lock = project_up_lock(layout, name, "finishing a killed up");
    if (!lock) {
        return std::unexpected(lock.error());
    }
    const ProjectConfig cfg = config_from_layout(layout);
    auto loaded = load_project(cfg, name);
    if (loaded && loaded->down) {
        auto state = state_lock(cfg, name);
        if (!state) {
            return std::unexpected(state.error());
        }
        loaded = load_project(cfg, name);
        if (loaded) {
            loaded->down = false;
            if (auto saved = save_project_state(cfg, *loaded); !saved) {
                return std::unexpected(saved.error());
            }
        }
    }
    lock->release();
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    if (!loaded->file.path.empty()) {
        if (!cfg.restore) {
            return fail(ENOSYS, "finishExistingUp: restoreProject is not registered for project " + std::string(name));
        }
        if (auto restored = cfg.restore(cfg, name); !restored) {
            return std::unexpected(restored.error());
        }
    }
    if (audit != nullptr) {
        audit->record(Level::Info, "killed up rolled forward: project up",
                      {Attr::str("project", std::string(name)), Attr::integer("epoch", loaded->epoch)});
    }
    warn_line("killed up rolled forward: project up", name, "epoch=" + std::to_string(loaded->epoch));
    return {};
}

void finish_purges(const Layout &layout) {
    auto entries = ovl::sys::stdfs::read_dir(purge_dir(layout));
    if (!entries) {
        return;
    }
    for (const auto &entry : *entries) {
        if (!entry.ok() || !entry.name.ends_with(".json")) {
            continue;
        }
        const std::string name = entry.name.substr(0, entry.name.size() - 5);
        auto lock = project_up_lock(layout, name, "finishing a purge");
        if (!lock) {
            warn_line("finishing an interrupted purge failed; retried next round", name,
                      "error=" + lock.error().to_string());
            continue;
        }
        auto ran = run_purge(layout, name);
        lock->release();
        if (!ran) {
            warn_line("finishing an interrupted purge failed; retried next round", name, "error=" + ran.error().to_string());
        } else {
            warn_line("interrupted purge finished", name);
        }
    }
}

void finish_releases(const Layout &layout) {
    auto entries = ovl::sys::stdfs::read_dir(release_dir(layout));
    if (!entries) {
        return;
    }
    const ProjectConfig cfg = config_from_layout(layout);
    for (const auto &entry : *entries) {
        if (!entry.ok() || entry.name.starts_with(".")) {
            continue;
        }
        const std::string name = entry.name;
        auto lock = project_up_lock(layout, name, "finishing a down");
        if (!lock) {
            continue;
        }
        auto loaded = load_project(cfg, name);
        if (!loaded && loaded.error().errno_value != ENOENT) {
            skip_broken_project("finish releases", name, loaded.error());
            lock->release();
            continue;
        }
        if (loaded && loaded->down) {
            auto released = release_project_snapshots(layout, name, cfg.lock_timeout);
            if (!released) {
                warn_line("finishing an interrupted down failed; retried next round", name,
                          "error=" + released.error().to_string());
                lock->release();
                continue;
            }
            warn_line("interrupted down finished", name, "released=" + std::to_string(*released));
        }
        (void)remove_release_journal(layout, name);
        lock->release();
    }
}


/// git_source.go up after the client's streams are read and after the busy
/// probe below: the journal, the purge it finishes, the claim, the up lock
/// and the rest.
std::expected<ProjectOutcome, IoError> project_up_parsed(const ProjectConfig &cfg, const ProjectFile &spec,
                                                         const std::string &file, std::string_view objects,
                                                         const std::string *modules, std::string_view tip);

/// git_source.go up: the file, the busy probe, then project_up_parsed.
std::expected<ProjectOutcome, IoError> project_up(const ProjectConfig &cfg, std::string_view file,
                                                  std::string_view objects, const std::string *modules,
                                                  std::string_view tip) {
    if (cfg.layout.projects.empty()) {
        return fail(EINVAL, "config " + cfg.config_path + " has no projects directory");
    }
    if (file.size() > static_cast<std::size_t>(control::kMaxRequest)) {
        return fail(EINVAL, "up: project file larger than " + std::to_string(control::kMaxRequest) + " bytes");
    }
    auto parsed = parse_project_file(cfg, file);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    // Git source.go:86-93: a second up of a project being brought up ends at
    // once (75), before its upload is copied, and the lock is not held while
    // the client's streams are read (a stalled stream must not hold the
    // project). The probe is upLock's zero wait, so a held lock is the busy
    // refusal never the lock wait.
    {
        auto probe = project_up_lock(cfg.layout, parsed->project, "bringing up");
        if (!probe) {
            return std::unexpected(probe.error());
        }
        probe->release();
    }
    return project_up_parsed(cfg, *parsed, std::string(file), objects, modules, tip);
}

/// git_source.go up after the client's streams are read and after the busy
/// probe above: the journal, the purge it finishes, the claim, the up lock
/// and the rest.
std::expected<ProjectOutcome, IoError> project_up_parsed(const ProjectConfig &cfg, const ProjectFile &spec,
                                                         const std::string &file, std::string_view objects,
                                                         const std::string *modules, std::string_view tip) {
    auto journal = write_up_journal(cfg.layout, spec.project, sysx::get_pid());
    if (!journal) {
        auto probe = project_up_lock(cfg.layout, spec.project, "bringing up");
        if (!probe) {
            return std::unexpected(probe.error());
        }
        probe->release();
        return std::unexpected(journal.error());
    }
    JournalGuard guard;
    guard.hold = std::move(*journal);
    WS_KILL_POINT("up-journaled");
    {
        auto lock = project_up_lock(cfg.layout, spec.project, "finishing a purge");
        if (!lock) {
            return std::unexpected(lock.error());
        }
        auto purged = run_purge(cfg.layout, spec.project);
        lock->release();
        if (!purged) {
            return std::unexpected(purged.error());
        }
    }
    if (auto claimed = claim(cfg.layout, recorded_claims(cfg), spec.project, spec.path, cfg.lock_wait); !claimed) {
        return std::unexpected(claimed.error());
    }
    struct ClaimBack {
        const ProjectConfig *cfg = nullptr;
        std::string name;
        ClaimBack() = default;
        ClaimBack(const ProjectConfig *c, std::string n) : cfg(c), name(std::move(n)) {}
        ClaimBack(const ClaimBack &) = delete;
        ClaimBack &operator=(const ClaimBack &) = delete;
        ClaimBack(ClaimBack &&other) noexcept : cfg(other.cfg), name(std::move(other.name)) {
            other.cfg = nullptr;
            other.name.clear();
        }
        ClaimBack &operator=(ClaimBack &&other) noexcept {
            if (this != &other) {
                release();
                cfg = other.cfg;
                name = std::move(other.name);
                other.cfg = nullptr;
                other.name.clear();
            }
            return *this;
        }
        void release() {
            if (cfg != nullptr && !record_exists(cfg->layout, name)) {
                (void)ovl::sys::stdfs::remove_file(claim_path(cfg->layout, name));
            }
        }
        ~ClaimBack() { release(); }
    };
    static_assert(!std::is_copy_constructible_v<ClaimBack>);
    static_assert(!std::is_copy_assignable_v<ClaimBack>);
    ClaimBack claim_back{&cfg, spec.project};
    {
        auto probe = project_up_lock(cfg.layout, spec.project, "bringing up");
        if (!probe) {
            return std::unexpected(probe.error());
        }
        probe->release();
    }
    auto lock = project_up_lock(cfg.layout, spec.project, "bringing up");
    if (!lock) {
        return std::unexpected(lock.error());
    }
    if (!spec.path.empty()) {
        if (auto prepared = prepare_path(spec.path); !prepared) {
            return std::unexpected(prepared.error());
        }
    }
    auto old = load_project(cfg, spec.project);
    const bool had = old.has_value();
    int64_t owner = had ? old->owner : 0;
    const GitSourceProject source = git_project(cfg, spec);
    auto repo_there = ovl::sys::stdfs::exists(source.repo);
    const bool repo_exists = repo_there && *repo_there;
    bool advanced = false;
    if (!repo_exists) {
        if (objects.empty()) {
            return fail(EINVAL, "up: project " + spec.project +
                                    " is new; give its first published commit with --source REPO");
        }
        if (auto [uid, client] = peer_uid(); client) {
            owner = uid;
        }
        if (auto created = create_git_source_repository(source, objects, modules, tip); !created) {
            return std::unexpected(created.error());
        }
        WS_KILL_POINT("up-canonical");
        if (cfg.info) {
            cfg.info("project created", {Attr::str("project", spec.project), Attr::str("tip", std::string(tip)),
                                         Attr::integer("owner", owner)});
        }
    } else if (!objects.empty()) {
        auto moved = fast_forward_git_source(source, objects, modules, tip);
        if (!moved) {
            return std::unexpected(moved.error());
        }
        advanced = *moved;
    } else if (!spec.path.empty()) {
        auto published = published_of(source.repo, spec.project);
        if (!published) {
            return std::unexpected(published.error());
        }
        if (auto imported = import_modules_in(source, modules, *published, source.repo); !imported) {
            return fail(EAGAIN, "up: " + imported.error().to_string() + " (up --source from a checkout that has it)");
        }
    }
    int64_t epoch = 1;
    bool fresh = true;
    if (had) {
        epoch = old->epoch;
        fresh = old->down;
        if (!spec.path.empty() && old->file.path != spec.path) {
            ++epoch;
            fresh = true;
        }
    }
    if (had && old->file_text == file && !fresh && !advanced && epoch == old->epoch && spec.path.empty()) {
        auto published = published_of(source.repo, spec.project);
        if (!published) {
            return std::unexpected(published.error());
        }
        ProjectOutcome out;
        out.epoch = epoch;
        out.published = *published;
        out.line = "project " + spec.project + " is up to date (epoch " + std::to_string(epoch) + ", published " +
                   *published + ")\n";
        if (cfg.info) {
            cfg.info("project up", {Attr::str("project", spec.project), Attr::integer("epoch", epoch),
                                    Attr::boolean("seeded", false), Attr::boolean("unchanged", true)});
        }
        return out;
    }
    if (!spec.path.empty() && !cfg.seed) {
        return fail(ENOSYS, "up: source checkout of project " + spec.project +
                                " is not registered in this slice");
    }
    bool seeded = false;
    std::string current;
    for (int attempt = 1;; ++attempt) {
        auto tip_now = published_of(source.repo, spec.project);
        if (!tip_now) {
            return std::unexpected(tip_now.error());
        }
        current = *tip_now;
        if (!spec.path.empty()) {
            ProjectRecord probe;
            probe.name = spec.project;
            probe.repo = source.repo;
            probe.file = spec;
            probe.file_text = std::string(file);
            probe.epoch = epoch;
            probe.owner = owner;
            probe.kind = std::string(kGitKind);
            if (cfg.info) {
                cfg.info("materializing project source",
                         {Attr::str("project", spec.project), Attr::integer("epoch", epoch), Attr::str("tip", current)});
            }
            if (auto seeded_now = cfg.seed(probe, epoch, current); !seeded_now) {
                return std::unexpected(seeded_now.error());
            }
            seeded = true;
        }
        WS_KILL_POINT("up-seeded");
        const std::string maint = project_join_path(project_join_path(cfg.layout.state, "locks"), "maintenance.lock");
        if (auto made = project_mkdir_all_0700(directory_of(maint)); !made) {
            return std::unexpected(made.error());
        }
        auto maintenance = lock_verified(maint, LockMode::Shared, cfg.lock_wait, "maintenance");
        if (!maintenance) {
            return std::unexpected(maintenance.error());
        }
        auto state = state_lock(cfg, spec.project);
        if (!state) {
            return std::unexpected(state.error());
        }
        auto now = published_of(source.repo, spec.project);
        if (!now) {
            return std::unexpected(now.error());
        }
        if ((fresh || advanced) && !spec.path.empty() && *now != current) {
            if (attempt >= 3) {
                return fail(EAGAIN, "up: the published line of " + spec.project + " kept moving while its new epoch " +
                                        std::to_string(epoch) + " was seeded; run up again");
            }
            if (cfg.info) {
                cfg.info("published line moved while seeding; seeding its new tip",
                         {Attr::str("project", spec.project), Attr::str("seeded", current), Attr::str("now", *now)});
            }
            continue;
        }
        const bool unchanged = had && old->file_text == file && !fresh && epoch == old->epoch && !seeded;
        ProjectRecord saved;
        saved.name = spec.project;
        saved.repo = source.repo;
        saved.file = spec;
        saved.file_text = std::string(file);
        saved.epoch = epoch;
        saved.down = false;
        saved.owner = owner;
        saved.kind = std::string(kGitKind);
        if (auto wrote = save_project_state(cfg, saved); !wrote) {
            return std::unexpected(wrote.error());
        }
        WS_KILL_POINT("up-state-saved");
        (void)remove_release_journal(cfg.layout, spec.project);
        ProjectOutcome out;
        out.epoch = epoch;
        out.published = *now;
        out.seeded = seeded;
        if (unchanged) {
            out.line = "project " + spec.project + " is up to date (epoch " + std::to_string(epoch) + ", published " +
                       *now + ")\n";
        } else {
            out.line = "project " + spec.project + " is up (epoch " + std::to_string(epoch) + ", published " + *now +
                       ", seeded " + (seeded ? "true" : "false") + ")\n";
        }
        if (cfg.info) {
            cfg.info("project up", {Attr::str("project", spec.project), Attr::integer("epoch", epoch),
                                    Attr::boolean("seeded", seeded), Attr::boolean("unchanged", unchanged)});
        }
        return out;
    }
}


std::expected<ProjectOutcome, IoError> project_down(const ProjectConfig &cfg, std::string_view name, bool purge) {
    auto lock = project_up_lock(cfg.layout, name, "going down");
    if (!lock) {
        return std::unexpected(lock.error());
    }
    drop_killed_up(cfg.layout, name);
    auto loaded = load_project(cfg, name);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    if (purge) {
        const auto [uid, client] = peer_uid();
        if (auto refused = purge_refusal(name, loaded->owner, uid, client); !refused) {
            return std::unexpected(refused.error());
        }
    }
    {
        auto state = state_lock(cfg, name);
        if (!state) {
            return std::unexpected(state.error());
        }
        loaded = load_project(cfg, name);
        if (!loaded) {
            return std::unexpected(loaded.error());
        }
        loaded->down = true;
        if (auto saved = save_project_state(cfg, *loaded); !saved) {
            return std::unexpected(saved.error());
        }
    }
    WS_KILL_POINT("down-state-saved");
    auto unfinished = [&](std::string_view what, const IoError &err) {
        return fail(EIO, "project " + std::string(name) + " is down; but " + std::string(what) +
                             " (run down again): " + err.to_string());
    };
    if (!purge) {
        ProjectOutcome out;
        out.line = "project " + std::string(name) + " is down: nothing deleted; up brings it back\n";
        if (cfg.info) {
            cfg.info("project down", {Attr::str("project", std::string(name)), Attr::boolean("purge", false)});
        }
        return out;
    }
    const std::vector<std::string> folders = project_folders(cfg.layout, name);
    if (!folders.empty()) {
        std::string listed;
        for (const std::string &id : folders) {
            if (!listed.empty()) {
                listed.push_back(' ');
            }
            listed += id;
        }
        return unfinished("folders of the project still exist, so nothing was purged",
                          IoError{EBUSY, "release them first: " + listed});
    }
    if (auto began = write_release_journal(cfg.layout, name); !began) {
        return unfinished("journaling the release failed, so nothing was purged", began.error());
    }
    auto released = release_project_snapshots(cfg.layout, name, cfg.lock_timeout);
    if (!released) {
        return unfinished("releasing its snapshots failed, so nothing was purged", released.error());
    }
    (void)remove_release_journal(cfg.layout, name);
    auto mods = project_flock(cfg.layout.state, "project-" + std::string(name) + ".modules.lock", cfg.lock_timeout,
                              "project " + std::string(name) + " modules");
    if (!mods) {
        return unfinished("its mirrors could not be locked, so nothing was purged", mods.error());
    }
    std::vector<std::string> paths;
    if (loaded->kind.empty() || loaded->kind == "git") {
        paths = git_purge_paths(cfg, name);
    } else if (loaded->kind == "overlay") {
        OverlayConfig overlay;
        overlay.layout = cfg.layout;
        OverlayProject project;
        project.name = std::string(name);
        paths = overlay_purge_paths(overlay, project);
    } else {
        return unfinished("its record's kind is unknown, so nothing was purged",
                          IoError{EINVAL, "project " + std::string(name) + ": its record names kind \"" +
                                              clip_client(loaded->kind) +
                                              "\", and this release knows \"git\" and \"overlay\""});
    }
    if (auto wrote = write_purge_journal(cfg.layout, name, paths); !wrote) {
        return unfinished("journaling the purge failed, so nothing was purged", wrote.error());
    }
    WS_KILL_POINT("purge-journaled");
    if (auto ran = run_purge(cfg.layout, name); !ran) {
        return unfinished("the purge failed", ran.error());
    }
    ProjectOutcome out;
    out.released = *released;
    out.line = "project " + std::string(name) + " is purged: " + std::to_string(*released) +
               " snapshots released, canonical repository deleted\n";
    if (cfg.info) {
        cfg.info("project down", {Attr::str("project", std::string(name)), Attr::boolean("purge", true),
                                  Attr::integer("released", *released)});
    }
    return out;
}

std::expected<UpLockHold, IoError> take_project_up_lock(const Layout &layout, std::string_view name,
                                                        std::string_view what) {
    return project_up_lock(layout, name, what);
}

} // namespace ws

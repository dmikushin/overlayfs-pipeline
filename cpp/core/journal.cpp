// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/journal.hpp"

#include <sys/stat.h>
#include <time.h>

#include <cerrno>
#include <string>

#include "core/json_go.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

// Converts to the caller's std::expected<T, IoError>. mkdir_all returns
// expected<void>; the JSON readers return expected<Value> and expected<string>.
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
    std::string out(dir);
    if (out.empty() || out.back() != '/') {
        out.push_back('/');
    }
    out.append(name);
    return out;
}

std::string directory_of(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    if (slash == std::string_view::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return std::string(path.substr(0, slash));
}

// Go's os.MkdirAll(dir, 0700): the mode is applied before umask, so this is
// mkdir(2) with 0700, not ovl::sys::stdfs::create_dir (which uses 0777). An
// existing directory is success; an existing non-directory is ENOTDIR.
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

std::expected<ws::json::Value, IoError> parse_journal(std::string_view bytes, std::string_view path) {
    auto parsed = ws::json::parse(bytes);
    if (!parsed) {
        return fail(EINVAL, std::string(path) + ": " + parsed.error());
    }
    if (!parsed->is_object()) {
        return fail(EINVAL, std::string(path) + ": journal is not a JSON object");
    }
    return std::move(*parsed);
}

const ws::json::Value *field(const ws::json::Value &obj, std::string_view key) { return obj.field(key); }

std::expected<std::string, IoError> need_string(const ws::json::Value &obj, std::string_view key,
                                                std::string_view path) {
    const ws::json::Value *v = field(obj, key);
    if (v == nullptr) {
        return std::string{};
    }
    if (v->kind() != ws::json::Value::Kind::String) {
        return fail(EINVAL, std::string(path) + ": " + std::string(key) + " is not a string");
    }
    return v->str();
}

std::expected<int64_t, IoError> need_int(const ws::json::Value &obj, std::string_view key,
                                         std::string_view path) {
    const ws::json::Value *v = field(obj, key);
    if (v == nullptr) {
        return 0;
    }
    if (v->kind() != ws::json::Value::Kind::Int) {
        return fail(EINVAL, std::string(path) + ": " + std::string(key) + " is not an integer");
    }
    return v->integer();
}

std::expected<std::vector<std::string>, IoError> need_strings(const ws::json::Value &obj,
                                                              std::string_view key,
                                                              std::string_view path) {
    const ws::json::Value *v = field(obj, key);
    if (v == nullptr || v->is_null()) {
        return std::vector<std::string>{};
    }
    if (!v->is_array()) {
        return fail(EINVAL, std::string(path) + ": " + std::string(key) + " is not an array");
    }
    std::vector<std::string> out;
    out.reserve(v->array().size());
    for (const ws::json::Value &item : v->array()) {
        if (item.kind() != ws::json::Value::Kind::String) {
            return fail(EINVAL, std::string(path) + ": " + std::string(key) + " holds a non-string");
        }
        out.push_back(item.str());
    }
    return out;
}

std::string with_newline(std::string body) {
    body.push_back('\n');
    return body;
}

bool is_regular(const ovl::sys::stdfs::DirEntry &entry) {
    return entry.ok() && S_ISREG(entry.metadata->st_mode);
}

// age >= kAtomicTempAge. Go skips when time.Since(modTime) < atomicTempAge,
// so a file whose age equals the minute is removed. A clock that cannot be
// read keeps the file: deleting on a guess is the opposite of the sweep.
bool atomic_temp_expired(const struct stat &st, std::chrono::system_clock::time_point now) {
    const auto now_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    const auto then_ns = static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL +
                         static_cast<int64_t>(st.st_mtim.tv_nsec);
    const auto limit = static_cast<int64_t>(kAtomicTempAge.count()) * 1000000000LL;
    return now_ns - then_ns >= limit;
}

void sweep_dir(const std::string &dir, std::chrono::system_clock::time_point now, bool temps_only) {
    if (dir.empty()) {
        return;
    }
    auto entries = ovl::sys::stdfs::read_dir(dir);
    if (!entries) {
        return;
    }
    for (const auto &entry : *entries) {
        if (!is_regular(entry)) {
            continue;
        }
        if (temps_only && !(entry.name.starts_with('.') && atomic_temp_name(entry.name))) {
            continue;
        }
        if (!atomic_temp_expired(*entry.metadata, now)) {
            continue;
        }
        (void)ovl::sys::stdfs::remove_file(entry.path);
    }
}

void append_module_mirrors(const Layout &layout, std::vector<std::string> &dirs) {
    if (layout.projects.empty()) {
        return;
    }
    // filepath.Glob(projects/*.modules/*.git): '*' does not cross '/'.
    auto modules = ovl::sys::stdfs::read_dir(layout.projects);
    if (!modules) {
        return;
    }
    for (const auto &mod : *modules) {
        if (!mod.name.ends_with(".modules")) {
            continue;
        }
        auto gits = ovl::sys::stdfs::read_dir(mod.path);
        if (!gits) {
            continue;
        }
        for (const auto &git : *gits) {
            if (git.name.ends_with(".git")) {
                dirs.push_back(git.path);
            }
        }
    }
}

void noop_hook(const Layout &) {}

} // namespace

bool atomic_temp_name(std::string_view name) {
    const std::size_t i = name.rfind('-');
    if (i == std::string_view::npos || i <= 1 || i + 1 == name.size()) {
        return false;
    }
    for (std::size_t k = i + 1; k < name.size(); ++k) {
        if (name[k] < '0' || name[k] > '9') {
            return false;
        }
    }
    return true;
}

std::string purge_dir(const Layout &layout) { return join_path(layout.state, "purges"); }
std::string up_dir(const Layout &layout) { return join_path(layout.state, "ups"); }
std::string release_dir(const Layout &layout) { return join_path(layout.state, "releases"); }
std::string archive_dir(const Layout &layout) { return join_path(layout.state, "archives"); }
std::string folder_state_dir(const Layout &layout) { return join_path(layout.state, "folders"); }

std::string purge_journal_path(const Layout &layout, std::string_view name) {
    return join_path(purge_dir(layout), std::string(name) + ".json");
}
std::string up_journal_path(const Layout &layout, std::string_view name) {
    return join_path(up_dir(layout), std::string(name) + ".json");
}
std::string release_journal_path(const Layout &layout, std::string_view name) {
    return join_path(release_dir(layout), name);
}
std::string archive_journal_path(const Layout &layout, std::string_view id) {
    return join_path(archive_dir(layout), std::string(id) + ".json");
}

std::vector<std::string> up_rollback_paths(const Layout &layout, std::string_view name) {
    const std::string base = join_path(layout.projects, name);
    return {base + ".git", base + ".git.new", base + ".modules", base + ".live", base + ".claim"};
}

std::expected<void, IoError> write_exact(std::string_view path, std::string_view bytes) {
    if (auto made = mkdir_all_0700(directory_of(path)); !made) {
        return made;
    }
    return atomic_write(path, bytes);
}

std::expected<std::string, IoError> read_exact(std::string_view path) {
    auto bytes = ovl::sys::stdfs::read(path);
    if (!bytes) {
        return fail(bytes.error());
    }
    return std::string(reinterpret_cast<const char *>(bytes->data()), bytes->size());
}

std::expected<void, IoError> remove_exact(std::string_view path) {
    if (auto r = ovl::sys::stdfs::remove_file(path); !r) {
        return fail(r.error());
    }
    return {};
}

std::expected<void, IoError> write_purge_journal(const Layout &layout, std::string_view name,
                                                 const std::vector<std::string> &paths) {
    ws::json::Value body = ws::json::Value::object({
        {"project", ws::json::Value::string(std::string(name))},
        {"paths", ws::json::Value::strings(paths)},
    });
    return write_exact(purge_journal_path(layout, name), with_newline(body.dump()));
}

std::expected<PurgeJournal, IoError> read_purge_journal(const Layout &layout, std::string_view name) {
    const std::string path = purge_journal_path(layout, name);
    auto bytes = read_exact(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto obj = parse_journal(*bytes, path);
    if (!obj) {
        return std::unexpected(obj.error());
    }
    PurgeJournal out;
    auto project = need_string(*obj, "project", path);
    if (!project) {
        return std::unexpected(project.error());
    }
    auto paths = need_strings(*obj, "paths", path);
    if (!paths) {
        return std::unexpected(paths.error());
    }
    out.project = std::move(*project);
    out.paths = std::move(*paths);
    return out;
}

std::expected<void, IoError> remove_purge_journal(const Layout &layout, std::string_view name) {
    return remove_exact(purge_journal_path(layout, name));
}

std::expected<void, IoError> write_up_journal(const Layout &layout, std::string_view name, int64_t pid) {
    // Key order is encoding/json's sort of map keys, not struct order.
    ws::json::Value body = ws::json::Value::object({
        {"paths", ws::json::Value::strings(up_rollback_paths(layout, name))},
        {"pid", ws::json::Value::integer(pid)},
        {"project", ws::json::Value::string(std::string(name))},
    });
    return write_exact(up_journal_path(layout, name), with_newline(body.dump()));
}

std::expected<UpJournal, IoError> read_up_journal(const Layout &layout, std::string_view name) {
    const std::string path = up_journal_path(layout, name);
    auto bytes = read_exact(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto obj = parse_journal(*bytes, path);
    if (!obj) {
        return std::unexpected(obj.error());
    }
    UpJournal out;
    auto project = need_string(*obj, "project", path);
    if (!project) {
        return std::unexpected(project.error());
    }
    auto pid = need_int(*obj, "pid", path);
    if (!pid) {
        return std::unexpected(pid.error());
    }
    auto paths = need_strings(*obj, "paths", path);
    if (!paths) {
        return std::unexpected(paths.error());
    }
    out.project = std::move(*project);
    out.pid = *pid;
    out.paths = std::move(*paths);
    return out;
}

std::expected<void, IoError> remove_up_journal(const Layout &layout, std::string_view name) {
    return remove_exact(up_journal_path(layout, name));
}

std::expected<void, IoError> write_release_journal(const Layout &layout, std::string_view name) {
    return write_exact(release_journal_path(layout, name), "down\n");
}

std::expected<std::string, IoError> read_release_journal(const Layout &layout, std::string_view name) {
    return read_exact(release_journal_path(layout, name));
}

std::expected<void, IoError> remove_release_journal(const Layout &layout, std::string_view name) {
    return remove_exact(release_journal_path(layout, name));
}

std::expected<void, IoError> write_archive_journal(const Layout &layout, std::string_view id,
                                                   std::string_view partial) {
    ws::json::Value body = ws::json::Value::object({
        {"partial", ws::json::Value::string(std::string(partial))},
    });
    return write_exact(archive_journal_path(layout, id), with_newline(body.dump()));
}

std::expected<ArchiveJournal, IoError> read_archive_journal(const Layout &layout, std::string_view id) {
    const std::string path = archive_journal_path(layout, id);
    auto bytes = read_exact(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto obj = parse_journal(*bytes, path);
    if (!obj) {
        return std::unexpected(obj.error());
    }
    auto partial = need_string(*obj, "partial", path);
    if (!partial) {
        return std::unexpected(partial.error());
    }
    return ArchiveJournal{std::move(*partial)};
}

std::expected<void, IoError> remove_archive_journal(const Layout &layout, std::string_view id) {
    return remove_exact(archive_journal_path(layout, id));
}

void sweep_atomic_temps(const Layout &layout, std::chrono::system_clock::time_point now) {
    // journal.go:425-443, in that order. The Go list is the contract: a
    // directory it does not name is not swept, including a subdirectory of
    // one it does name.
    std::vector<std::string> dirs = {
        layout.state,
        join_path(layout.state, "locks"),
        purge_dir(layout),
        release_dir(layout),
        join_path(layout.state, "runtime"),
        join_path(layout.state, "restore"),
        archive_dir(layout),
        layout.root,
        folder_state_dir(layout),
    };
    if (!layout.control.empty()) {
        dirs.push_back(directory_of(layout.control));
    }
    if (!layout.projects.empty()) {
        dirs.push_back(layout.projects);
        append_module_mirrors(layout, dirs);
    }
    for (const std::string &dir : dirs) {
        sweep_dir(dir, now, true);
    }
}

void sweep_incoming(const Layout &layout, std::chrono::system_clock::time_point now) {
    if (layout.projects.empty()) {
        return;
    }
    sweep_dir(join_path(layout.projects, ".incoming"), now, false);
}

RecoveryPass::RecoveryPass(Layout layout) : layout_(std::move(layout)) {
    for (std::size_t i = 0; i < kRecoverySteps; ++i) {
        hooks_[i] = noop_hook;
    }
    set_hook("sweepAtomicTemps", [](const Layout &layout) {
        sweep_atomic_temps(layout, std::chrono::system_clock::now());
    });
    set_hook("sweepIncoming", [](const Layout &layout) {
        sweep_incoming(layout, std::chrono::system_clock::now());
    });
}

bool RecoveryPass::set_hook(std::string_view step, std::function<void(const Layout &)> hook) {
    for (std::size_t i = 0; i < kRecoverySteps; ++i) {
        if (kRecoveryOrder[i] == step) {
            hooks_[i] = std::move(hook);
            return true;
        }
    }
    return false;
}

void RecoveryPass::run() const {
    for (std::size_t i = 0; i < kRecoverySteps; ++i) {
        hooks_[i](layout_);
    }
}

std::vector<std::string> RecoveryPass::order() {
    std::vector<std::string> out;
    out.reserve(kRecoverySteps);
    for (std::string_view step : kRecoveryOrder) {
        out.emplace_back(step);
    }
    return out;
}

} // namespace ws

// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/journal.hpp"
#include "core/project.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <string>

#include "core/audit.hpp"
#include "core/json_go.hpp"
#include "core/lock.hpp"
#include "core/sysx.hpp"
#include "sys/io.hpp"
#include "sys/stdfs.hpp"

namespace ws {

std::string slog_text_line(std::string_view message, const std::vector<std::pair<std::string, std::string>> &attrs,
                           std::string_view level);
// core/path_util.hpp, declared here because its join_path and mkdir_all_0700
// would make this file's own unqualified calls ambiguous.
std::string go_errno_text(int error);
std::string go_path_error(std::string_view operation, std::string_view path, int error);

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
            return fail(errno, go_path_error("mkdir", prefix, errno));
        }
        auto st = ovl::sys::stdfs::metadata(prefix);
        if (!st) {
            return fail(st.error(), go_path_error("mkdir", prefix, st.error()));
        }
        if (!S_ISDIR(st->st_mode)) {
            return fail(ENOTDIR, go_path_error("mkdir", prefix, ENOTDIR));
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
    auto modules = ovl::sys::stdfs::read_dir(layout.projects);
    if (!modules) {
        return;
    }
    for (const auto &mod : *modules) {
        if (!mod.ok() || !S_ISDIR(mod.metadata->st_mode) || !mod.name.ends_with(".modules")) {
            continue;
        }
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(mod.path, ec), end; !ec && it != end; it.increment(ec)) {
            const auto status = it->symlink_status(ec);
            if (!ec && status.type() == std::filesystem::file_type::directory &&
                it->path().filename().string().ends_with(".git")) {
                dirs.push_back(it->path().string());
                it.disable_recursion_pending();
            }
        }
    }
}

void noop_hook(const Layout &) {}

UpJournalStepFn &up_journal_step_hook() {
    static UpJournalStepFn hook = nullptr;
    return hook;
}

void note_up_step(std::string_view step) {
    if (up_journal_step_hook() != nullptr) {
        up_journal_step_hook()(step);
    }
}

// Measured 2026-12-13 from unix.Flock LOCK_EX|LOCK_NB on a held inode, wrapped
// as beginUpJournal wraps it (journal.go:177): the %w text is Go's
// syscall.EWOULDBLOCK string, not strerror (which capitalises the first letter).
std::string another_up_running(std::string_view name, std::string_view path) {
    std::string text = "project ";
    text.append(name);
    text += ": another up is running (journal ";
    text.append(path);
    text += "): resource temporarily unavailable";
    return text;
}

std::string utc_rfc3339() {
    const ws::sysx::Realtime rt = ws::sysx::realtime_clock();
    const time_t sec = static_cast<time_t>(rt.sec);
    struct tm utc {};
    if (::gmtime_r(&sec, &utc) == nullptr) {
        return "1970-01-01T00:00:00Z";
    }
    return format_rfc3339_nano(utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min,
                               utc.tm_sec, 0, 0);
}

void warn_line(std::string_view msg, std::string_view project, std::string_view key1 = {},
               std::string_view val1 = {}, std::string_view key2 = {}, std::string_view val2 = {}) {
    std::vector<std::pair<std::string, std::string>> attrs = {
        {"component", "workspaced"}, {"project", std::string(project)}};
    if (!key1.empty()) {
        attrs.emplace_back(key1, val1);
    }
    if (!key2.empty()) {
        attrs.emplace_back(key2, val2);
    }
    std::fputs(ws::slog_text_line(msg, attrs, "WARN").c_str(), stderr);
}

// Go's auditLogger.Info(msg, project) and the same line on the stderr logger
// (journal.go:230-231). One function so the two cannot drift: the audit
// record carries what the warning shows. The attributes are the record's own,
// after the With() identity the sink already holds.
void audit_and_warn(AuditRecordSink *audit, std::string_view msg, std::string_view project) {
    if (audit != nullptr) {
        audit->record(Level::Info, msg, {Attr::str("project", std::string(project))});
    }
    warn_line(msg, project);
}

// os.RemoveAll: a missing path is success, a symlink is unlinked and not
// followed, a directory is the tree. stdfs::remove_dir_all is not that: a
// missing path is ENOENT and a regular file is ENOTDIR.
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

bool under_projects(const Layout &layout, std::string_view path) {
    if (layout.projects.empty() || path.empty()) {
        return false;
    }
    const std::string prefix = layout.projects.back() == '/' ? layout.projects : layout.projects + "/";
    return path.starts_with(prefix);
}

// upLock (project.go:1024-1048) with wait 0, through lock_within.
std::expected<UpLockHold, IoError> up_lock(const Layout &layout, std::string_view name,
                                           std::string_view what) {
    return write_up_marker(layout, name, what, std::chrono::milliseconds{0}, nullptr);
}

// probeLease (ops.go:347-363) through lock_within. A zero timeout's ETIMEDOUT
// is lock_within's report that LOCK_NB did not get the lock; probeLease calls
// that "held" and closes the fd.
struct Probe {
    bool held = false;
    bool failed = false;
    ovl::sys::UniqueFd fd;
    std::string path;
};

Probe probe_lease(const std::string &path) {
    Probe out;
    out.path = path;
    auto opened = ovl::sys::stdfs::open(path, O_RDWR, 0);
    if (!opened) {
        if (opened.error() != ENOENT) {
            out.failed = true;
        }
        return out;
    }
    auto locked = lock_within(opened->as_raw_fd(), LockMode::Exclusive, std::chrono::milliseconds{0},
                              "up journal", path);
    if (!locked) {
        if (locked.error().errno_value == ETIMEDOUT) {
            out.held = true;
            return out;
        }
        out.failed = true;
        return out;
    }
    out.fd = std::move(*opened);
    return out;
}

} // namespace

UpLockHold::~UpLockHold() { release(); }

UpLockHold::UpLockHold(UpLockHold &&other) noexcept : fd_(other.fd_), marker_(std::move(other.marker_)) {
    other.fd_ = -1;
    other.marker_.clear();
}

UpLockHold &UpLockHold::operator=(UpLockHold &&other) noexcept {
    if (this != &other) {
        release();
        fd_ = other.fd_;
        marker_ = std::move(other.marker_);
        other.fd_ = -1;
        other.marker_.clear();
    }
    return *this;
}

// Go's Close order (project.go:989-992): remove the marker while still holding
// the lock, then close. Closing first lets a new holder write its marker and
// this release unlink it.
void UpLockHold::release() {
    if (!marker_.empty()) {
        (void)ovl::sys::stdfs::remove_file(marker_);
        marker_.clear();
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

std::expected<UpLockHold, IoError> write_up_marker(const Layout &layout, std::string_view name,
                                                   std::string_view what, std::chrono::milliseconds wait,
                                                   bool *lock_phase_failed) {
    const std::string locks = join_path(layout.state, "locks");
    if (auto made = mkdir_all_0700(locks); !made) {
        if (lock_phase_failed != nullptr) *lock_phase_failed = true;
        return std::unexpected(made.error());
    }
    const std::string path = join_path(locks, std::string("project-") + std::string(name) + ".up.lock");
    const std::string what_text = std::string("project ") + std::string(name);
    // OPENED closes the lock file on every path below that does not hand it
    // to the returned hold, as Go's deferred file.Close() does
    // (project.go:1045-1046): a refused or failed up drops its lock at once.
    auto opened = ovl::sys::stdfs::open(path, O_CREAT | O_RDWR, 0600);
    if (!opened) {
        if (lock_phase_failed != nullptr) *lock_phase_failed = true;
        return fail(opened.error(), "open " + what_text + " lock: " + go_path_error("open", path, opened.error()));
    }
    if (auto locked = lock_within(opened->as_raw_fd(), LockMode::Exclusive, wait, what_text, path); !locked) {
        if (lock_phase_failed != nullptr) *lock_phase_failed = true;
        IoError error = locked.error();
        if (error.text.empty() && error.errno_value != 0) {
            error.text = "lock " + what_text + " (" + path + "): " + go_errno_text(error.errno_value);
        }
        return std::unexpected(std::move(error));
    }
    const std::string marker = join_path(join_path(layout.state, "runtime"), std::string(name) + ".up.json");
    if (auto made = mkdir_all_0700(directory_of(marker)); !made) {
        return std::unexpected(made.error());
    }
    // Go: json.Marshal(map[string]any{"what", "pid", "since"}) sorts the keys,
    // so the bytes are pid, since, what, in that order.
    ws::json::Value body = ws::json::Value::object({
        {"pid", ws::json::Value::integer(ws::sysx::get_pid())},
        {"since", ws::json::Value::string(utc_rfc3339())},
        {"what", ws::json::Value::string(std::string(what))},
    });
    if (auto wrote = atomic_write(marker, with_newline(body.dump())); !wrote) {
        // Go closes the lock file and returns the error; the lock is dropped,
        // no marker was written.
        return std::unexpected(wrote.error());
    }
    UpLockHold hold;
    hold.fd_ = opened->into_raw();
    hold.marker_ = marker;
    return hold;
}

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

void UpJournalHold::close_fd() noexcept {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

UpJournalHold::~UpJournalHold() { close_fd(); }

UpJournalHold::UpJournalHold(UpJournalHold &&other) noexcept
    : fd_(other.fd_), path_(std::move(other.path_)) {
    other.fd_ = -1;
}

UpJournalHold &UpJournalHold::operator=(UpJournalHold &&other) noexcept {
    if (this != &other) {
        close_fd();
        fd_ = other.fd_;
        path_ = std::move(other.path_);
        other.fd_ = -1;
    }
    return *this;
}

void UpJournalHold::end() {
    if (!path_.empty()) {
        (void)ovl::sys::stdfs::remove_file(path_);
        path_.clear();
    }
    close_fd();
}

void set_up_journal_step_hook(UpJournalStepFn hook) { up_journal_step_hook() = hook; }

std::expected<UpJournalHold, IoError> write_up_journal(const Layout &layout, std::string_view name,
                                                       int64_t pid) {
    // beginUpJournal (journal.go:166-185). No temporary: the flock has to stay
    // on the inode finishUps later opens by this path.
    if (auto made = mkdir_all_0700(up_dir(layout)); !made) {
        return std::unexpected(made.error());
    }
    note_up_step("dir");
    const std::string path = up_journal_path(layout, name);
    auto opened = ovl::sys::stdfs::open(path, O_CREAT | O_RDWR, 0600);
    if (!opened) {
        return fail(opened.error());
    }
    note_up_step("opened");
    // lock_within's zero timeout reports a busy LOCK_NB as ETIMEDOUT. Go's
    // beginUpJournal does not use flockWithin: it wraps the flock errno.
    // ETIMEDOUT here means that errno was EWOULDBLOCK, and the sentence is the
    // one measured from that wrap.
    if (auto locked = lock_within(opened->as_raw_fd(), LockMode::Exclusive, std::chrono::milliseconds{0},
                                  "up journal", path);
        !locked) {
        if (locked.error().errno_value == ETIMEDOUT) {
            return fail(EWOULDBLOCK, another_up_running(name, path));
        }
        return std::unexpected(locked.error());
    }
    note_up_step("locked");
    // Key order is encoding/json's sort of map keys, not struct order.
    ws::json::Value body = ws::json::Value::object({
        {"paths", ws::json::Value::strings(up_rollback_paths(layout, name))},
        {"pid", ws::json::Value::integer(pid)},
        {"project", ws::json::Value::string(std::string(name))},
    });
    const std::string bytes = with_newline(body.dump());
    // Go discards Truncate/WriteAt/Sync errors and still returns the file.
    // This port returns them and does not hand back a hold: a caller that
    // saw success would believe the golden bytes were published. The file, if
    // O_CREATE made one, stays, with the flock released, so finishUps treats
    // it as a dead up.
    if (auto truncated = ovl::sys::ftruncate(opened->as_raw_fd(), 0); !truncated) {
        return fail(truncated.error().err);
    }
    note_up_step("truncated");
    if (auto at = ovl::sys::lseek(opened->as_raw_fd(), 0, SEEK_SET); !at) {
        return fail(at.error().err);
    }
    if (auto wrote = ovl::sys::stdfs::write_all(opened->as_raw_fd(), bytes); !wrote) {
        return fail(wrote.error());
    }
    note_up_step("written");
    if (auto synced = ovl::sys::fsync(opened->as_raw_fd()); !synced) {
        return fail(synced.error().err);
    }
    note_up_step("synced");
    UpJournalHold hold;
    hold.fd_ = opened->into_raw();
    hold.path_ = path;
    return hold;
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

void finish_ups(const Layout &layout, AuditRecordSink *audit) {
    // journal.go:195-236. ReadDir's error is ignored. A name that is not
    // "<project>.json" is not an up journal.
    auto entries = ovl::sys::stdfs::read_dir(up_dir(layout));
    if (!entries) {
        return;
    }
    for (const auto &entry : *entries) {
        constexpr std::string_view kSuffix = ".json";
        if (entry.name.size() < kSuffix.size() ||
            entry.name.compare(entry.name.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
            continue;
        }
        const std::string name = entry.name.substr(0, entry.name.size() - kSuffix.size());
        const std::string journal = up_journal_path(layout, name);
        Probe probe = probe_lease(journal);
        if (probe.failed || probe.held || !probe.fd) {
            continue;
        }
        const std::string record = join_path(layout.projects, name + ".json");
        auto present = ovl::sys::stdfs::exists(record);
        if (present && *present) {
            if (auto forward = finish_existing_up(layout, name, audit); !forward) {
                warn_line("finishing a killed up failed; retried next round", name, "error",
                          forward.error().to_string());
                continue;
            }
            (void)ovl::sys::stdfs::remove_file(probe.path);
            continue;
        }
        auto lock = up_lock(layout, name, "rolling back a killed up");
        if (!lock) {
            continue;
        }
        for (const std::string &path : up_rollback_paths(layout, name)) {
            // up_rollback_paths joins an empty projects as "/<name>....".
            // Go's filepath.Join drops the empty element and the path is
            // relative. Removing that absolute path would delete a host
            // directory this function did not create. A path outside projects
            // is refused and the pass stops, journal left, same as a
            // RemoveAll error (journal.go:223-227 returns, it does not continue).
            if (!under_projects(layout, path)) {
                warn_line("rolling back a killed up failed; retried next round", name, "path", path,
                          "error", "path is not under projects");
                return;
            }
            if (auto removed = remove_all(path); !removed) {
                warn_line("rolling back a killed up failed; retried next round", name, "path", path,
                          "error", removed.error().to_string());
                return;
            }
        }
        audit_and_warn(audit, "killed up of a new project rolled back", name);
        (void)ovl::sys::stdfs::remove_file(probe.path);
        lock->release();
    }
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

void sweep_mount_points(const Layout &layout) {
    const std::string mounts = join_path(layout.state, "mnt");
    auto entries = ovl::sys::stdfs::read_dir(mounts);
    if (!entries) {
        return;
    }
    for (const auto &entry : *entries) {
        if (!entry.ok() || !S_ISDIR(entry.metadata->st_mode)) {
            continue;
        }
        const std::string lease = join_path(join_path(layout.state, "leases"), entry.name + ".lease");
        const int fd = ::open(lease.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0 && errno != ENOENT) {
            continue;
        }
        if (fd >= 0 && ::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            ::close(fd);
            continue;
        }
        std::error_code ec;
        if (std::filesystem::remove(entry.path, ec)) {
            std::fputs(slog_text_line("mount point of a dead transient removed", {{"component", "workspaced"}, {"path", entry.path}}, "INFO").c_str(), stderr);
        }
        if (fd >= 0) {
            ::close(fd);
        }
    }
}

void sweep_git_locks(const Layout &layout, std::chrono::system_clock::time_point now, AuditRecordSink *audit) {
    if (layout.projects.empty()) {
        return;
    }
    std::vector<std::string> repos;
    auto projects = ovl::sys::stdfs::read_dir(layout.projects);
    if (!projects) {
        return;
    }
    for (const auto &entry : *projects) {
        if (entry.ok() && S_ISDIR(entry.metadata->st_mode) && entry.name.ends_with(".git")) {
            repos.push_back(entry.path);
        }
    }
    append_module_mirrors(layout, repos);
    for (const std::string &repo : repos) {
        auto remove_old = [&](const std::filesystem::path &path) {
            struct stat st {};
            if (::lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
                return;
            }
            const auto age_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count() -
                                static_cast<int64_t>(st.st_mtim.tv_sec) * 1000000000LL - static_cast<int64_t>(st.st_mtim.tv_nsec);
            const auto age = age_ns / 1000000000LL;
            if (age < 3600) {
                return;
            }
            std::error_code ec;
            std::filesystem::remove(path, ec);
            if (!ec) {
                const std::vector<Attr> attrs = {Attr::str("path", path.string()), Attr::integer("age_s", age)};
                if (audit != nullptr) {
                    audit->record(Level::Info, "stale git lock removed", attrs);
                }
                std::fputs(slog_text_line("stale git lock removed", {{"component", "workspaced"}, {"path", path.string()}, {"age_s", std::to_string(age)}}, "WARN").c_str(), stderr);
            }
        };
        auto top = ovl::sys::stdfs::read_dir(repo);
        if (top) {
            for (const auto &entry : *top) {
                if (is_regular(entry) && entry.name.ends_with(".lock")) {
                    remove_old(entry.path);
                }
            }
        }
        for (const char *sub : {"refs", "logs", "worktrees"}) {
            std::error_code ec;
            for (std::filesystem::recursive_directory_iterator it(join_path(repo, sub), ec), end; !ec && it != end; it.increment(ec)) {
                if (it->is_regular_file(ec) && it->path().filename().string().ends_with(".lock")) {
                    remove_old(it->path());
                }
            }
        }
    }
}

RecoveryPass::RecoveryPass(Layout layout, AuditRecordSink *audit)
    : layout_(std::move(layout)), audit_(audit) {
    for (std::size_t i = 0; i < kRecoverySteps; ++i) {
        hooks_[i] = noop_hook;
    }
    set_hook("finishPurges", [](const Layout &layout) { finish_purges(layout); });
    set_hook("finishUps", [audit = audit_](const Layout &layout) { finish_ups(layout, audit); });
    set_hook("finishReleases", [](const Layout &layout) { finish_releases(layout); });
    set_hook("sweepMountPoints", [](const Layout &layout) { sweep_mount_points(layout); });
    set_hook("sweepGitLocks", [audit = audit_](const Layout &layout) { sweep_git_locks(layout, std::chrono::system_clock::now(), audit); });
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

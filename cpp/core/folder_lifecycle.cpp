// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/folder_lifecycle.hpp"
#include "core/folder_tick.hpp"

#include "core/atomic_write.hpp"
#include "core/child_env.hpp"
#include "core/control_protocol.hpp"
#include "core/sysx.hpp"
#include "core/folder_repo.hpp"
#include "core/folder_rechain.hpp"
#include "core/folder_shadow.hpp"
#include "core/git_source.hpp"
#include "core/json_go.hpp"
#include "core/killpoint.hpp"
#include "core/lock.hpp"
#include "core/overlay_base.hpp"
#include "core/project.hpp"
#include "core/project_claim.hpp"
#include "core/reaper.hpp"
#include "core/snapclient.hpp"

#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <thread>

#include "sys/stdfs.hpp"

namespace ws {
std::string go_errno_text(int error);
}

namespace {

// Go's Main signal.NotifyContext for a folder command: the handler records
// the signal and wakes a poll waiting on the folder job through a pipe.
volatile sig_atomic_t g_folder_cancel_signal = 0;
volatile sig_atomic_t g_folder_cancel_wake = -1;

void folder_cancel_handler(int signal) {
    g_folder_cancel_signal = signal;
    const sig_atomic_t wake = g_folder_cancel_wake;
    if (wake >= 0) {
        const char byte = 1;
        (void)::write(static_cast<int>(wake), &byte, 1);
    }
}

} // namespace

namespace ws {

/// path_util.cpp: Go's syscall errno text (os.PathError's suffix). Declared
/// here rather than including path_util.hpp, whose join_path would join this
/// file's own join_path in overload resolution at every call site.
std::string go_errno_text(int error);
/// path_util.cpp: strconv.Quote for the job's stdout in the printed-no-report
/// error (Go's %q), declared here for the same overload reason.
std::string go_quote(std::string_view text);
std::string clean_path(const std::string &path);

struct FolderCancelContext::Impl {
    int read_fd = -1;
    int write_fd = -1;
    bool term_installed = false;
    bool int_installed = false;
    struct sigaction old_term {};
    struct sigaction old_int {};
};

FolderCancelContext::FolderCancelContext() : impl_(std::make_unique<Impl>()) {
    int fds[2] = {-1, -1};
    if (::pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0) {
        impl_->read_fd = fds[0];
        impl_->write_fd = fds[1];
    }
    g_folder_cancel_signal = 0;
    g_folder_cancel_wake = impl_->write_fd;
    struct sigaction action {};
    action.sa_handler = folder_cancel_handler;
    ::sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    if (::sigaction(SIGTERM, &action, &impl_->old_term) == 0) {
        impl_->term_installed = true;
    }
    if (::sigaction(SIGINT, &action, &impl_->old_int) == 0) {
        impl_->int_installed = true;
    }
}

FolderCancelContext::~FolderCancelContext() {
    if (impl_->term_installed) {
        (void)::sigaction(SIGTERM, &impl_->old_term, nullptr);
    }
    if (impl_->int_installed) {
        (void)::sigaction(SIGINT, &impl_->old_int, nullptr);
    }
    g_folder_cancel_wake = -1;
    g_folder_cancel_signal = 0;
    if (impl_->read_fd >= 0) {
        ::close(impl_->read_fd);
    }
    if (impl_->write_fd >= 0) {
        ::close(impl_->write_fd);
    }
}

int FolderCancelContext::signal() const { return g_folder_cancel_signal; }

std::string FolderCancelContext::cause() const {
    const int sig = g_folder_cancel_signal;
    if (sig == 0) {
        return {};
    }
    std::string name;
    if (sig == SIGTERM) {
        name = "terminated";
    } else if (sig == SIGINT) {
        name = "interrupt";
    } else {
        const char *raw = ::strsignal(sig);
        name = raw != nullptr ? raw : std::to_string(sig);
        for (char &c : name) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    return name + " signal received";
}

int FolderCancelContext::fd() const { return impl_->read_fd; }

void FolderCancelContext::drain() const {
    if (impl_->read_fd < 0) {
        return;
    }
    char buf[64];
    while (::read(impl_->read_fd, buf, sizeof buf) > 0) {
    }
}

std::expected<std::string, IoError> lifecycle_capture_git(const std::vector<std::string> &args) {
    auto spawned = sysx::spawn_stdout_exec_session("/usr/bin/git", args);
    if (!spawned) {
        const int err = spawned.error();
        const char *what = (err == EMFILE || err == ENFILE) ? "pipe" : "fork";
        return std::unexpected(IoError(err, std::string("folder_lifecycle: ") + what + " for git failed"));
    }
    std::string out;
    char buf[256];
    while (true) {
        const ssize_t n = ::read(spawned->stdout_read.as_raw_fd(), buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            spawned->stdout_read.reset();
            int status = 0;
            ::waitpid(static_cast<pid_t>(spawned->pid), &status, 0);
            return std::unexpected(IoError(errno, "folder_lifecycle: read git stdout failed"));
        }
        if (n == 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
    spawned->stdout_read.reset();
    int status = 0;
    ::waitpid(static_cast<pid_t>(spawned->pid), &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return std::unexpected(IoError(EIO, "folder_lifecycle: git failed"));
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) {
        out.pop_back();
    }
    return out;
}

namespace {

IoError fail(int err, std::string text) { return IoError(err, std::move(text)); }

std::string join_path(std::string_view left, std::string_view right) {
    if (left.empty()) {
        return std::string(right);
    }
    if (right.empty()) {
        return std::string(left);
    }
    if (left.back() == '/') {
        return std::string(left) + std::string(right);
    }
    return std::string(left) + "/" + std::string(right);
}

std::expected<void, IoError> mkdir_mode(const std::string &path, mode_t mode, bool exist_ok) {
    if (::mkdir(path.c_str(), mode) == 0) {
        return {};
    }
    if (exist_ok && errno == EEXIST) {
        return {};
    }
    return std::unexpected(fail(errno, "folder_lifecycle: mkdir " + path + " failed (" + std::strerror(errno) + ")"));
}

std::expected<void, IoError> ensure_dir(const std::string &path, mode_t mode) {
    std::error_code ec;
    if (std::filesystem::is_directory(path, ec)) {
        return {};
    }
    if (auto made = ovl::sys::stdfs::create_dir_all(path); !made && made.error() != EEXIST) {
        return std::unexpected(fail(made.error(), "folder_lifecycle: mkdir " + path + " failed (" +
                                                       ovl::sys::stdfs::io_error_text(made.error()) + ")"));
    }
    if (::chmod(path.c_str(), mode) != 0) {
        return std::unexpected(fail(errno, "folder_lifecycle: chmod " + path + " failed (" + std::strerror(errno) + ")"));
    }
    return {};
}

std::expected<void, IoError> remove_tree(const std::string &path) {
    auto removed = ovl::sys::stdfs::remove_dir_all(path);
    if (!removed && removed.error() != ENOENT) {
        return std::unexpected(fail(removed.error(), "folder_lifecycle: remove " + path + " failed (" +
                                                         ovl::sys::stdfs::io_error_text(removed.error()) + ")"));
    }
    return {};
}

std::expected<void, IoError> remove_file(const std::string &path) {
    if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
        return std::unexpected(fail(errno, "folder_lifecycle: remove " + path + " failed (" + std::strerror(errno) + ")"));
    }
    return {};
}

bool exists_stat(const std::string &path) {
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0;
}

std::string utc_now() {
    const std::time_t now = std::time(nullptr);
    struct tm tm {};
    gmtime_r(&now, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::expected<std::string, IoError> read_random_hex(std::size_t bytes, std::string_view source) {
    std::ifstream in{std::string(source), std::ios::binary};
    if (!in) {
        return std::unexpected(fail(errno == 0 ? EIO : errno, "crypto/rand failed: cannot read " + std::string(source)));
    }
    std::string raw(bytes, '\0');
    in.read(raw.data(), static_cast<std::streamsize>(bytes));
    if (in.gcount() != static_cast<std::streamsize>(bytes)) {
        return std::unexpected(fail(EIO, "crypto/rand failed: short read from " + std::string(source)));
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.resize(bytes * 2);
    for (std::size_t i = 0; i < bytes; ++i) {
        const auto c = static_cast<unsigned char>(raw[i]);
        out[i * 2] = kHex[c >> 4];
        out[i * 2 + 1] = kHex[c & 0xf];
    }
    return out;
}

std::expected<std::uint64_t, IoError> proc_start(pid_t pid) {
    const std::string path = "/proc/" + std::to_string(pid) + "/stat";
    std::ifstream in(path);
    if (!in) {
        return std::unexpected(fail(errno, "folder_lifecycle: read " + path + " failed (" + std::strerror(errno) + ")"));
    }
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const auto paren = data.rfind(')');
    if (paren == std::string::npos) {
        return std::unexpected(fail(EINVAL, "folder_lifecycle: " + path + " has no command field"));
    }
    std::istringstream rest(data.substr(paren + 1));
    std::string field;
    for (int i = 0; i < 20; ++i) {
        if (!(rest >> field)) {
            return std::unexpected(fail(EINVAL, "folder_lifecycle: " + path + " has no starttime field"));
        }
    }
    try {
        return std::stoull(field);
    } catch (const std::exception &) {
        return std::unexpected(fail(EINVAL, "folder_lifecycle: starttime of " + path + " is not a number"));
    }
}

std::expected<std::string, IoError> capture_git(const std::vector<std::string> &args) {
    return lifecycle_capture_git(args);
}

std::expected<void, IoError> setfacl_owner(const std::string &path, int uid) {
    const std::string spec = "u:" + std::to_string(uid) + ":x";
    auto ran = spawn_scrubbed({"/usr/bin/setfacl", "-m", spec, path});
    if (!ran) {
        return std::unexpected(fail(ran.error().errno_value, "folder: setfacl on " + path + ": " + ran.error().to_string()));
    }
    if (ran->exit_code != 0) {
        return std::unexpected(fail(EPERM, "folder: setfacl on " + path + ": exit " + std::to_string(ran->exit_code) + ": " +
                                              ran->err));
    }
    return {};
}

std::expected<std::vector<std::string>, IoError> mount_lowers(const std::vector<SnapMount> &mounts) {
    if (mounts.size() != 1) {
        return std::unexpected(fail(EINVAL, "folder: a view has " + std::to_string(mounts.size()) + " mounts, expected 1"));
    }
    const SnapMount &mount = mounts[0];
    if (mount.type == "bind") {
        return std::vector<std::string>{mount.source};
    }
    for (const std::string &opt : mount.options) {
        constexpr std::string_view kPrefix = "lowerdir=";
        if (opt.starts_with(kPrefix)) {
            std::vector<std::string> out;
            const std::string value = opt.substr(kPrefix.size());
            std::size_t start = 0;
            while (start <= value.size()) {
                const auto colon = value.find(':', start);
                out.push_back(value.substr(start, colon == std::string::npos ? std::string::npos : colon - start));
                if (colon == std::string::npos) {
                    break;
                }
                start = colon + 1;
            }
            return out;
        }
    }
    return std::unexpected(fail(EINVAL, "folder: a view mount of type " + mount.type + " names no lowerdir"));
}

std::string lock_dir(const Layout &layout) { return join_path(layout.state, "locks"); }

std::expected<FolderLock, IoError> lock_named(const Layout &layout, const std::string &path, std::string_view what,
                                             std::chrono::milliseconds timeout) {
    if (auto made = ensure_dir(lock_dir(layout), 0700); !made) {
        return std::unexpected(made.error());
    }
    auto fd = lock_verified(path, LockMode::Exclusive, timeout, what);
    if (!fd) {
        return std::unexpected(fd.error());
    }
    return FolderLock{std::move(*fd)};
}

std::vector<std::string> list_suffix(const std::string &dir, std::string_view suffix) {
    std::vector<std::string> out;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return out;
    }
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.size() > suffix.size() && name.ends_with(suffix)) {
            out.push_back(name.substr(0, name.size() - suffix.size()));
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::expected<void, IoError> chain_lowers(LifecycleWorld &world, std::string_view generation, std::string_view view,
                                         std::vector<std::string> &lowers) {
    if (world.snaps == nullptr) {
        return std::unexpected(fail(EINVAL, "folder_lifecycle: chain_lowers has no snapshot store"));
    }
    auto gate = lock_named(world.layout, join_path(lock_dir(world.layout), "maintenance.gate"), "maintenance gate",
                           world.lock_timeout);
    if (!gate) {
        return std::unexpected(gate.error());
    }
    auto maint = lock_named(world.layout, join_path(lock_dir(world.layout), "maintenance.lock"), "maintenance",
                            world.lock_timeout);
    if (!maint) {
        return std::unexpected(maint.error());
    }
    auto mounts = world.snaps->view(view, generation);
    if (!mounts) {
        return std::unexpected(fail(EINVAL, "folder: view of " + std::string(generation) + ": " + mounts.error().text));
    }
    auto got = mount_lowers(*mounts);
    if (!got) {
        (void)world.snaps->remove(view);
        return std::unexpected(got.error());
    }
    lowers = std::move(*got);
    return {};
}

std::expected<void, IoError> folder_dirs_impl(const FolderRecord &record) {
    for (const std::string &dir : {join_path(record.store, "upper"), join_path(record.store, "work"),
                                   join_path(record.store, "trash")}) {
        if (auto made = mkdir_mode(dir, 0700, true); !made) {
            return made;
        }
        if (::chmod(dir.c_str(), 0700) != 0) {
            return std::unexpected(fail(errno, "folder_lifecycle: chmod " + dir + " failed (" + std::strerror(errno) + ")"));
        }
    }
    const std::string root = std::filesystem::path(record.parent).parent_path().string();
    if (!exists_stat(root)) {
        return std::unexpected(fail(ENOENT, "folder: the folders directory " + root +
                                               " is missing (the service's unit creates it at start)"));
    }
    if (auto made = mkdir_mode(record.parent, 0700, true); !made) {
        return made;
    }
    if (auto acl = setfacl_owner(record.parent, static_cast<int>(record.owner_uid)); !acl) {
        return acl;
    }
    if (auto made = mkdir_mode(record.mount, 0755, true); !made) {
        return made;
    }
    if (!record.git || record.git->repo_parent.empty()) {
        return {};
    }
    if (auto made = mkdir_mode(record.git->repo_parent, 0700, true); !made) {
        return made;
    }
    if (auto acl = setfacl_owner(record.git->repo_parent, static_cast<int>(record.owner_uid)); !acl) {
        return acl;
    }
    if (!record.git->repo_mount.empty()) {
        if (auto made = mkdir_mode(record.git->repo_mount, 0755, true); !made) {
            return made;
        }
    }
    return {};
}

std::expected<void, IoError> prepare_dirs(const FolderRecord &record) {
    for (const std::string &dir : {join_path(record.store, "upper"), join_path(record.store, "work"),
                                   join_path(record.store, "trash")}) {
        if (auto made = mkdir_mode(dir, 0700, true); !made) return made;
        if (::chmod(dir.c_str(), 0700) != 0) {
            return std::unexpected(fail(errno, "folder_lifecycle: chmod " + dir + " failed (" + std::strerror(errno) + ")"));
        }
    }
    return folder_dirs_impl(record);
}

std::expected<void, IoError> sweep_request_views(const FolderRecord &record) {
    const std::string view = git_view_path(record);
    if (view.empty()) {
        return {};
    }
    const std::string dir = std::filesystem::path(view).parent_path().string();
    const std::string prefix = record.id + ".request-";
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return {};
    }
    for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.starts_with(prefix) && name.ends_with(".git")) {
            if (auto removed = remove_tree(entry.path().string()); !removed) {
                return removed;
            }
        }
    }
    return {};
}

} // namespace

std::expected<void, IoError> folder_dirs(const FolderRecord &record) {
    return folder_dirs_impl(record);
}

bool folder_id_ok(std::string_view id) {
    if (id.empty() || id.size() > 48) {
        return false;
    }
    const auto ok = [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; };
    const char first = id[0];
    if (!((first >= 'a' && first <= 'z') || (first >= '0' && first <= '9'))) {
        return false;
    }
    for (char c : id) {
        if (!ok(c)) {
            return false;
        }
    }
    return true;
}

std::string folder_record_file(const Layout &layout, std::string_view id) {
    return join_path(folder_state_dir(layout), std::string(id) + ".json");
}

std::string folder_lock_path(const Layout &layout, std::string_view id) {
    return join_path(join_path(layout.state, "locks"), "folder-" + std::string(id));
}

std::string folder_job_lock_path(const Layout &layout, std::string_view id) {
    return join_path(join_path(layout.state, "locks"), "job-" + std::string(id));
}

std::string folder_up_lock_path(const Layout &layout, std::string_view project) {
    return join_path(join_path(layout.state, "locks"), "project-" + std::string(project) + ".up.lock");
}

std::expected<void, IoError> save_folder(const Layout &layout, const FolderRecord &record) {
    if (auto made = ensure_dir(folder_state_dir(layout), 0700); !made) {
        return made;
    }
    const std::string compact = folder_record_compact_json(record);
    auto parsed = json::parse(compact);
    if (!parsed) {
        return std::unexpected(fail(EINVAL, "folder_lifecycle: marshal " + record.id + ": " + parsed.error()));
    }
    return atomic_write(folder_record_file(layout, record.id), parsed->dump_indent("", " ") + "\n");
}

std::expected<FolderRecord, IoError> load_folder(const Layout &layout, std::string_view id) {
    const std::string path = folder_record_file(layout, id);
    auto bytes = read_exact(path);
    if (!bytes) {
        if (bytes.error().errno_value == ENOENT) {
            IoError missing = fail(ENOENT, "folder " + std::string(id) + " does not exist");
            missing.classification = IoError::Classification::Usage;
            return std::unexpected(missing);
        }
        return std::unexpected(bytes.error());
    }
    auto record = parse_folder_record_json(*bytes, path);
    if (!record) {
        return std::unexpected(fail(EINVAL, "folder " + std::string(id) + ": parse its record: " + record.error().to_string()));
    }
    if (!record->git && (record->kind.empty() || record->kind == "git")) {
        return std::unexpected(fail(
            EINVAL, "folder " + std::string(id) + ": its record " + path +
                        " predates this release's format (no \"git\" object) and is not migrated; release the folder and create it again"));
    }
    return record;
}

std::expected<std::string, IoError> random_hex(std::size_t bytes, std::string_view source) {
    return read_random_hex(bytes, source);
}

std::expected<FolderLock, IoError> lock_folder(const Layout &layout, std::string_view id,
                                               std::chrono::milliseconds timeout) {
    return lock_named(layout, folder_lock_path(layout, id), "folder " + std::string(id) + " lock", timeout);
}

std::expected<FolderLock, IoError> lock_folder_job(const Layout &layout, std::string_view id,
                                                   std::chrono::milliseconds timeout) {
    return lock_named(layout, folder_job_lock_path(layout, id), "folder " + std::string(id) + " job lock", timeout);
}

std::string folder_lost_reason(const FolderRecord &record) {
    const std::string upper = join_path(record.store, "upper");
    struct stat st {};
    if (::stat(upper.c_str(), &st) != 0) {
        const int err = errno;
        return "its upper " + upper + " is gone (stat " + upper + ": " + go_errno_text(err) + ")";
    }
    for (const std::string &lower : record.lowers) {
        if (::stat(lower.c_str(), &st) != 0) {
            const int err = errno;
            return "its lower " + lower + " is gone (stat " + lower + ": " + go_errno_text(err) + ")";
        }
    }
    return {};
}

namespace {

std::string control_service_name(const Layout &layout) {
    const std::filesystem::path path(layout.control);
    const std::string base = path.parent_path().filename().string();
    return base.empty() ? "." : base;
}

// foldersDir (folder.go:187-198): config folders, else the unit's folders
// directory beside its runtime directory.
std::string folder_folders_dir(const LifecycleWorld &world) {
    if (!world.folders_dir.empty()) {
        return world.folders_dir;
    }
    return "/run/" + control_service_name(world.layout) + "-folders";
}

// shadowRepo's root (config.go:216-228): config shadow_root, else the
// project's own directory, else <dir(root)>/shadow when root is not tmpfs.
constexpr int kFolderTmpfsMagic = 0x01021994;
std::string folder_shadow_root(const LifecycleWorld &world) {
    if (!world.shadow_root.empty()) {
        return world.shadow_root;
    }
    if (!world.layout.root.empty()) {
        struct statfs fs {};
        if (::statfs(world.layout.root.c_str(), &fs) == 0 && fs.f_type != kFolderTmpfsMagic) {
            return join_path(std::filesystem::path(world.layout.root).parent_path().string(), "shadow");
        }
    }
    return world.layout.projects;
}

// folderPrivate/folderRepo/folderEmptyHooks (folder_repo.go:45-53).
std::string folder_repo_path(const LifecycleWorld &world, std::string_view project, std::string_view id) {
    return join_path(join_path(join_path(folder_shadow_root(world), std::string(project)), "folders"),
                     std::string(id) + ".git");
}

std::string folder_empty_hooks_path(const LifecycleWorld &world, std::string_view project) {
    return join_path(join_path(folder_shadow_root(world), std::string(project)), "empty-hooks");
}

// filepath.Base for the project's absolute path.
std::string folder_path_base(std::string_view path) {
    if (path.empty()) {
        return ".";
    }
    std::size_t end = path.size();
    while (end > 0 && path[end - 1] == '/') {
        --end;
    }
    if (end == 0) {
        return "/";
    }
    const std::size_t slash = path.rfind('/', end - 1);
    if (slash == std::string_view::npos) {
        return std::string(path.substr(0, end));
    }
    return std::string(path.substr(slash + 1, end - slash - 1));
}

std::string folder_trim_slashes(std::string_view text) {
    const std::size_t start = text.find_first_not_of('/');
    if (start == std::string_view::npos) {
        return {};
    }
    const std::size_t end = text.find_last_not_of('/');
    return std::string(text.substr(start, end - start + 1));
}

void set_env_entry(std::vector<std::string> &env, std::string_view key, const std::string &value) {
    const std::string prefix = std::string(key) + "=";
    for (std::string &entry : env) {
        if (entry.rfind(prefix, 0) == 0) {
            entry = prefix + value;
            return;
        }
    }
    env.push_back(prefix + value);
}

std::string trim_go_space(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return std::string(text.substr(begin, end - begin));
}

struct CtlRun {
    int exit_code = -1;
    std::string out;
    std::string stdout_text;
};

// Go's hostCtl: systemd-run --user --wait --pipe --quiet --collect in a
// transient unit of the service user's manager, capturing combined output.
std::expected<CtlRun, IoError> run_host_ctl(const Layout &layout, std::string_view id,
                                            const std::vector<std::string> &argv) {
    const std::string run = "/run/user/" + std::to_string(::geteuid());
    const std::string ctl_unit = control_service_name(layout) + "-folder-ctl@" + std::string(id) + "-" +
                                 new_short_id().substr(0, 6) + ".service";
    std::vector<std::string> env;
    if (environ != nullptr) {
        for (char **entry = environ; *entry != nullptr; ++entry) {
            env.emplace_back(*entry);
        }
    }
    env = scrub_env(env);
    set_env_entry(env, "XDG_RUNTIME_DIR", run);
    set_env_entry(env, "DBUS_SESSION_BUS_ADDRESS", "unix:path=" + run + "/bus");
    std::vector<std::string> args = {"--user", "--wait", "--pipe", "--quiet", "--collect", "--unit=" + ctl_unit,
                                     "-E", "XDG_RUNTIME_DIR=" + run,
                                     "-E", "DBUS_SESSION_BUS_ADDRESS=unix:path=" + run + "/bus"};
    args.insert(args.end(), argv.begin(), argv.end());
    auto spawned = sysx::spawn_replaced_env_session("systemd-run", args, env, "/", false, false);
    if (!spawned) {
        const int err = spawned.error();
        return std::unexpected(fail(err, "folder " + std::string(id) + ": systemd-run: " + std::strerror(err)));
    }
    spawned->stdin_write.reset();
    CtlRun result;
    for (;;) {
        ovl::sys::UniqueFd *fds[2] = {&spawned->stdout_read, &spawned->stderr_read};
        pollfd pfds[2] = {};
        nfds_t count = 0;
        int which[2] = {-1, -1};
        for (int i = 0; i < 2; ++i) {
            if (*fds[i]) {
                which[count] = i;
                pfds[count++] = pollfd{.fd = fds[i]->as_raw_fd(), .events = POLLIN, .revents = 0};
            }
        }
        if (count == 0) {
            break;
        }
        const int ready = ::poll(pfds, count, -1);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (nfds_t i = 0; i < count; ++i) {
            if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                continue;
            }
            char buf[4096];
            const ssize_t got = ::read(fds[which[i]]->as_raw_fd(), buf, sizeof buf);
            if (got > 0) {
                result.out.append(buf, static_cast<std::size_t>(got));
                if (which[i] == 0) {
                    result.stdout_text.append(buf, static_cast<std::size_t>(got));
                }
            } else if (got == 0 || errno != EINTR) {
                fds[which[i]]->reset();
            }
        }
    }
    spawned->stdout_read.reset();
    spawned->stderr_read.reset();
    int status = 0;
    while (::waitpid(static_cast<pid_t>(spawned->pid), &status, 0) < 0 && errno == EINTR) {
    }
    if (WIFSIGNALED(status)) {
        result.exit_code = -WTERMSIG(status);
    } else if (WIFEXITED(status)) {
        result.exit_code = WEXITSTATUS(status);
    }
    return result;
}

// Go's stopFolderMount: stop the folder's two mount units through hostCtl.
std::expected<void, IoError> stop_mount_units_impl(const Layout &layout, const FolderRecord &record) {
    const std::string service = control_service_name(layout);
    for (const std::string &unit : {service + "-folder@" + record.id + ".service",
                                    service + "-folder-git@" + record.id + ".service"}) {
        auto ran = run_host_ctl(layout, record.id, {"/usr/bin/systemctl", "--user", "stop", unit});
        if (!ran) {
            return std::unexpected(ran.error());
        }
        if (ran->exit_code != 0 && ran->out.find("not loaded") == std::string::npos) {
            const std::string detail = trim_go_space(ran->out);
            const std::string status_text = ran->exit_code < 0
                                                ? "signal " + std::to_string(-ran->exit_code)
                                                : "exit status " + std::to_string(ran->exit_code);
            return std::unexpected(fail(EIO, "folder " + record.id + ": stop unit " + unit + ": " + status_text +
                                                  ": " + detail));
        }
    }
    return {};
}

// folderUnitStateOf (folder.go:1120): hostCtl(... systemctl --user is-active
// unit).Output() trimmed; a failed query reads as empty.
std::string folder_unit_state_of(const Layout &layout, std::string_view id, std::string_view unit) {
    auto ran = run_host_ctl(layout, id, {"/usr/bin/systemctl", "--user", "is-active", std::string(unit)});
    if (!ran) {
        return {};
    }
    return trim_go_space(ran->out);
}

// Go's startFolderMount (folder.go:1071-1104): start the repository unit first
// for a git folder, then the tree unit, skipping a unit that is active.
std::expected<void, IoError> start_folder_mount_units(LifecycleWorld &world, const FolderRecord &record) {
    struct MountUnit {
        std::string unit;
        std::string mountpoint;
        std::string what;
    };
    const std::string service = control_service_name(world.layout);
    std::vector<MountUnit> units;
    if (record.git && !record.git->repo.empty()) {
        units.push_back({service + "-folder-git@" + record.id + ".service", record.git->repo_mount, "repository"});
    }
    units.push_back({service + "-folder@" + record.id + ".service", record.mount, "tree"});
    std::string self = world.self_path;
    if (self.empty()) {
        std::error_code ec;
        self = std::filesystem::canonical("/proc/self/exe", ec).string();
        if (ec) {
            return std::unexpected(fail(ec.value(), "folder " + record.id + ": mount unit: executable path: " +
                                                         ec.message()));
        }
    }
    for (const MountUnit &u : units) {
        if (folder_unit_state_of(world.layout, record.id, u.unit) == "active") {
            continue;
        }
        std::vector<std::string> args = {"/usr/bin/systemd-run", "--user", "--quiet", "--collect",
                                         "--unit=" + u.unit,
                                         "-p", "Description=overlayfs-pipeline folder " + record.id + " (" +
                                                   record.project + ") " + u.what,
                                         "-p", "Type=forking",
                                         "-p", "Restart=on-failure",
                                         "-p", "RestartSec=1",
                                         "-p", "ExecStopPost=-/usr/bin/fusermount3 -u -z " + u.mountpoint,
                                         self, "folder-mount", "-config", world.config_path, "-id", record.id};
        if (u.what == "repository") {
            args.push_back("-git");
        }
        auto ran = run_host_ctl(world.layout, record.id, args);
        if (!ran) {
            return std::unexpected(ran.error());
        }
        if (ran->exit_code != 0) {
            const std::string detail = trim_go_space(ran->out);
            std::string status_text;
            if (ran->exit_code < 0) {
                std::string name = ::strsignal(-ran->exit_code);
                for (char &c : name) {
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                }
                status_text = "signal: " + name;
            } else {
                status_text = "exit status " + std::to_string(ran->exit_code);
            }
            return std::unexpected(fail(EIO, "folder " + record.id + ": start unit " + u.unit + ": " +
                                                  status_text + ": " + detail));
        }
    }
    return {};
}

} // namespace

std::expected<void, IoError> stop_folder_daemon(const FolderRecord &record) {
    auto stop_one = [](const std::string &lockfile, const std::string &mountpoint) -> std::expected<void, IoError> {
        if (mountpoint.empty()) {
            return {};
        }
        SupervisedMount mount;
        mount.mountpoint = mountpoint;
        mount.lockfile = lockfile;
        mount.pid = -1;
        if (!lockfile.empty()) {
            const std::vector<pid_t> holders = processes_holding(lockfile + ".alive");
            if (holders.size() == 1) {
                mount.pid = holders[0];
                auto start = proc_start(mount.pid);
                if (!start) {
                    mount.pid = -1;
                } else {
                    mount.start_ticks = *start;
                }
            } else if (holders.size() > 1) {
                return std::unexpected(fail(EBUSY, "folder_lifecycle: " + std::to_string(holders.size()) +
                                                       " processes hold " + lockfile +
                                                       ".alive; none was signalled"));
            }
        }
        return stop_folder_mount(mount);
    };
    if (auto stopped = stop_one(join_path(record.store, "lock"), record.mount); !stopped) {
        return stopped;
    }
    if (record.git && !record.git->repo_mount.empty()) {
        if (auto stopped = stop_one(join_path(record.store, "git-lock"), record.git->repo_mount); !stopped) {
            return stopped;
        }
    }
    return {};
}

namespace {

std::expected<void, IoError> detach_and_remove_store(const FolderRecord &record) {
    const std::string scratch = join_path(record.store, "scratch");
    (void)unmount_quiet(record.mount);
    (void)unmount_quiet(join_path(scratch, "view"));
    (void)unmount_quiet(join_path(scratch, "mnt"));
    (void)unmount_quiet(join_path(record.store, "scratch-shadow") + "/view");
    (void)unmount_quiet(join_path(record.store, "scratch-gitstate") + "/view");
    if (record.git && !record.git->repo_mount.empty()) {
        (void)unmount_quiet(record.git->repo_mount);
    }
    if (!record.store.empty()) {
        if (auto removed = remove_tree(record.store); !removed) {
            return std::unexpected(fail(removed.error().errno_value, "folder-job: remove " + record.store + ": " +
                                                                       removed.error().to_string()));
        }
    }
    return {};
}

std::expected<void, IoError> remove_repo_and_mountpoints(const FolderRecord &record) {
    if (record.git && !record.git->repo.empty()) {
        for (const std::string &dir : {record.git->repo + ".tmp", record.git->repo, record.git->repo + "-work"}) {
            if (auto removed = remove_tree(dir); !removed) {
                return std::unexpected(fail(removed.error().errno_value, "folder-job: remove " + dir + ": " +
                                                                           removed.error().to_string()));
            }
        }
    }
    if (!record.parent.empty()) {
        if (auto removed = remove_file(join_path(record.parent, "agent.sock")); !removed) {
            return std::unexpected(fail(removed.error().errno_value,
                                        "folder-job: remove " + join_path(record.parent, "agent.sock") + ": " +
                                            removed.error().to_string()));
        }
    }
    std::vector<std::string> mounts = {record.mount, record.parent};
    if (record.git) {
        mounts.push_back(record.git->repo_mount);
        mounts.push_back(record.git->repo_parent);
    }
    for (const std::string &dir : mounts) {
        if (dir.empty()) {
            continue;
        }
        if (::rmdir(dir.c_str()) != 0 && errno != ENOENT) {
            return std::unexpected(fail(errno, "folder-job: remove " + dir + " failed (" + std::strerror(errno) + ")"));
        }
    }
    return {};
}

std::expected<void, IoError> drop_view(LifecycleWorld &world, std::string_view view) {
    if (view.empty()) {
        return {};
    }
    if (world.snaps == nullptr) {
        return std::unexpected(fail(ENOTCONN, "folder_lifecycle: remove view " + std::string(view) + ": snapshot client is unavailable"));
    }
    auto removed = world.snaps->remove(view);
    if (!removed && !removed.error().is_not_found()) {
        return std::unexpected(fail(EINVAL, "folder_lifecycle: remove view " + std::string(view) + ": " +
                                               removed.error().text));
    }
    return {};
}

// removeFolder (folder_shadow.go:715): a view that does not go is a WARN and
// recovery continues; the record and journal still go. A client that is not
// there at all (the dial failed) is not this branch.
std::expected<void, IoError> drop_view_for_remove(LifecycleWorld &world, const FolderRecord &folder) {
    if (folder.view.empty()) {
        return {};
    }
    if (world.snaps == nullptr) {
        return std::unexpected(fail(ENOTCONN, "folder_lifecycle: remove view " + folder.view +
                                               ": snapshot client is unavailable"));
    }
    auto removed = world.snaps->remove(folder.view);
    if (!removed && !removed.error().is_not_found()) {
        folder_warn_record(world, "folder view not removed",
                           {{"folder", folder.id}, {"view", folder.view}, {"error", removed.error().text}});
    }
    return {};
}

struct UnitRun {
    int status = 0;
    std::string out;
    std::string err;
};

std::expected<ovl::sys::Spawned, int> spawn_unit(const std::vector<std::string> &args,
                                                 const std::vector<std::string> &env) {
    auto spawned = sysx::spawn_replaced_env_session("systemd-run", args, env, "/", false, false);
    if (!spawned) {
        return std::unexpected(spawned.error());
    }
    spawned->stdin_write.reset();
    return spawned;
}

std::string go_exit_code_text(int code) {
    if (code >= 0) {
        return "exit status " + std::to_string(code);
    }
    std::string name = ::strsignal(-code);
    for (char &c : name) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return "signal: " + name;
}

std::string go_wait_status_text(int status) {
    if (WIFEXITED(status)) {
        return "exit status " + std::to_string(WEXITSTATUS(status));
    }
    if (WIFSIGNALED(status)) {
        std::string name = ::strsignal(WTERMSIG(status));
        for (char &c : name) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return "signal: " + name;
    }
    return "exit status -1";
}

// Go's cmd.Wait on the started systemd-run, with the ctx.Done arm when CANCEL
// is given: CANCELLED is set when the context ends while the unit runs and
// the child is left for the caller to stop through hostCtl and then finish.
void wait_unit_child(ovl::sys::Spawned &spawned, UnitRun &result, const FolderCancelContext *cancel,
                     bool &cancelled) {
    const pid_t pid = static_cast<pid_t>(spawned.pid);
    cancelled = false;
    for (;;) {
        if (cancel != nullptr && cancel->signal() != 0) {
            cancelled = true;
            return;
        }
        if (!spawned.stdout_read && !spawned.stderr_read) {
            if (cancel == nullptr) {
                while (::waitpid(pid, &result.status, 0) < 0 && errno == EINTR) {
                }
                return;
            }
            int status = 0;
            pid_t reaped = 0;
            do {
                reaped = ::waitpid(pid, &status, WNOHANG);
            } while (reaped < 0 && errno == EINTR);
            if (reaped == pid || reaped < 0) {
                result.status = status;
                return;
            }
            const int cancel_fd = cancel->fd();
            if (cancel_fd >= 0) {
                pollfd wake {cancel_fd, POLLIN, 0};
                (void)::poll(&wake, 1, 50);
                if ((wake.revents & POLLIN) != 0) {
                    cancel->drain();
                }
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds{50});
            }
            continue;
        }
        ovl::sys::UniqueFd *fds[2] = {&spawned.stdout_read, &spawned.stderr_read};
        pollfd pfds[3] = {};
        nfds_t count = 0;
        int which[3] = {-1, -1, -1};
        for (int i = 0; i < 2; ++i) {
            if (*fds[i]) {
                which[count] = i;
                pfds[count++] = pollfd{.fd = fds[i]->as_raw_fd(), .events = POLLIN, .revents = 0};
            }
        }
        const int cancel_fd = cancel != nullptr ? cancel->fd() : -1;
        if (cancel_fd >= 0) {
            which[count] = 2;
            pfds[count++] = pollfd{.fd = cancel_fd, .events = POLLIN, .revents = 0};
        }
        const int ready = ::poll(pfds, count, cancel != nullptr ? 50 : -1);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (nfds_t i = 0; i < count; ++i) {
            if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
                continue;
            }
            if (which[i] == 2) {
                if (cancel != nullptr) {
                    cancel->drain();
                }
                continue;
            }
            char buf[4096];
            const ssize_t got = ::read(fds[which[i]]->as_raw_fd(), buf, sizeof buf);
            if (got > 0) {
                (which[i] == 0 ? result.out : result.err).append(buf, static_cast<std::size_t>(got));
            } else if (got == 0 || errno != EINTR) {
                fds[which[i]]->reset();
            }
        }
    }
    // A waitpid error leaves the status as Go's ExitError "exit status -1".
    spawned.stdout_read.reset();
    spawned.stderr_read.reset();
    while (::waitpid(pid, &result.status, 0) < 0 && errno == EINTR) {
    }
}

std::vector<std::string> user_manager_env() {
    std::vector<std::string> env;
    if (environ != nullptr) {
        for (char **entry = environ; *entry != nullptr; ++entry) {
            env.emplace_back(*entry);
        }
    }
    env = scrub_env(env);
    const std::string run = "/run/user/" + std::to_string(::geteuid());
    set_env_entry(env, "XDG_RUNTIME_DIR", run);
    set_env_entry(env, "DBUS_SESSION_BUS_ADDRESS", "unix:path=" + run + "/bus");
    return env;
}

// Go's folderJob (folder.go:989): the record's pending operation in a
// transient unit of the service user's manager. The record is saved with the
// pending operation before the unit starts (folder-job reads it), the job lock
// is probed with the caller's wait and then held by the job process.
std::expected<std::string, IoError> run_folder_job(LifecycleWorld &world, const FolderRecord &source,
                                                   const FolderPending &pending, std::string *report_out = nullptr) {
    if (world.cancel != nullptr && world.cancel->signal() != 0) {
        // Stopped before the job started (a rollback or recovery step after
        // a cancelled job): no new job; the journal stays for the next round.
        return std::unexpected(fail(
            ETIMEDOUT, "folder " + source.id + ": the " + pending.op + " job not started: cancelled: " +
                           world.cancel->cause() + "; the operation stays pending for the next round"));
    }
    {
        auto probe = lock_folder_job(world.layout, source.id, world.folder_job_wait);
        if (!probe) {
            return std::unexpected(fail(
                probe.error().errno_value,
                "folder " + source.id + ": " + pending.op +
                    " job deferred (pending, the next round retries): a previous job of the folder still runs: " +
                    probe.error().to_string()));
        }
    }
    FolderRecord record = source;
    record.pending = pending;
    if (auto saved = save_folder(world.layout, record); !saved) {
        return std::unexpected(saved.error());
    }
    std::string self = world.self_path;
    if (self.empty()) {
        std::error_code ec;
        self = std::filesystem::canonical("/proc/self/exe", ec).string();
        if (ec) {
            return std::unexpected(fail(ec.value(), "folder " + source.id + ": the " + pending.op +
                                                       " job: executable path: " + ec.message()));
        }
    }
    const std::string unit = control_service_name(world.layout) + "-folder-job@" + source.id + "." +
                             new_short_id().substr(0, 6) + ".service";
    std::vector<std::string> args = {"--user",
                                     "--wait",
                                     "--pipe",
                                     "--quiet",
                                     "--collect",
                                     "--unit=" + unit,
                                     "-p",
                                     "Description=overlayfs-pipeline folder " + source.id + " " + pending.op};
    // Test builds only: the kill hooks reach the job (journal-points, family
    // folder-remove); a release names none.
    const std::string hook_prefix = testhook::test_hook_prefix();
    if (!hook_prefix.empty()) {
        for (const char *name : {"KILL_AT", "KILL_ONCE"}) {
            const std::string value = testhook::test_hook(name);
            if (!value.empty()) {
                args.push_back("-E");
                args.push_back(hook_prefix + name + "=" + value);
            }
        }
    }
    args.push_back(self);
    args.push_back("folder-job");
    args.push_back("-config");
    args.push_back(world.config_path);
    args.push_back("-id");
    args.push_back(source.id);
    auto spawned = spawn_unit(args, user_manager_env());
    if (!spawned) {
        return std::unexpected(fail(spawned.error(), "folder " + source.id + ": the " + pending.op + " job (unit " +
                                                         unit + ") did not start: fork/exec systemd-run: " +
                                                         std::strerror(spawned.error())));
    }
    UnitRun ran;
    bool cancelled = false;
    wait_unit_child(*spawned, ran, world.cancel, cancelled);
    if (cancelled) {
        // This process was stopped (the daemon stopping, the client gone).
        // The job's unit is the user manager's and would outlive it, holding
        // the folder's job lock, so it is stopped here: the job cancels
        // within folderJobCancelBound (cancelFolderJobOnSignal), the stop
        // returns when the unit is inactive. systemd-run may have ended
        // first: in the daemon's cgroup it gets the same SIGTERM, and a
        // systemd-run --wait ended by SIGTERM leaves its unit running
        // (measured on systemd 261).
        const std::string cause = world.cancel != nullptr ? world.cancel->cause() : std::string();
        auto stop = run_host_ctl(world.layout, source.id,
                                 {"/usr/bin/systemctl", "--user", "stop", unit});
        std::string stopped = "stopped";
        if (!stop) {
            stopped = "not stopped: " + stop.error().to_string() + ": ";
        } else if (stop->exit_code != 0 && stop->out.find("not loaded") == std::string::npos) {
            stopped = "not stopped: " + go_exit_code_text(stop->exit_code) + ": " + trim_go_space(stop->out);
        }
        bool ignored = false;
        wait_unit_child(*spawned, ran, nullptr, ignored);
        return std::unexpected(fail(
            ETIMEDOUT, "folder " + source.id + ": the " + pending.op + " job (unit " + unit + ") cancelled: " +
                           cause + "; its unit " + stopped +
                           "; the operation stays pending and the next round replays it"));
    }
    if (WIFEXITED(ran.status) &&
        (WEXITSTATUS(ran.status) == 128 + SIGTERM || WEXITSTATUS(ran.status) == 128 + SIGINT)) {
        return std::unexpected(fail(
            ETIMEDOUT, "folder " + source.id + ": the " + pending.op + " job (unit " + unit +
                           ") cancelled by a signal (exit " + std::to_string(WEXITSTATUS(ran.status)) + "): " +
                           trim_go_space(ran.err) + "; the operation stays pending and the next round replays it"));
    }
    if (!WIFEXITED(ran.status) || WEXITSTATUS(ran.status) != 0) {
        return std::unexpected(fail(EIO, "folder " + source.id + ": the " + pending.op + " job (unit " + unit +
                                            ") failed: " + go_wait_status_text(ran.status) + ": " +
                                            trim_go_space(ran.err)));
    }
    if (report_out != nullptr) {
        if (auto parsed = json::parse(ran.out); !parsed) {
            return std::unexpected(fail(EINVAL, "folder " + source.id + ": the " + pending.op +
                                                   " job printed no report: " + parsed.error() + ": " +
                                                   json::Value::string(ran.out).dump()));
        }
        *report_out = ran.out;
    }
    return ran.out;
}

// Go's folderUnitStateOf: hostCtl(... is-active UNIT).Output(), trimmed.
std::string folder_unit_state_of(const Layout &layout, std::string_view id, const std::string &unit) {
    auto ran = run_host_ctl(layout, id, {"/usr/bin/systemctl", "--user", "is-active", unit});
    if (!ran) {
        return {};
    }
    return trim_go_space(ran->stdout_text);
}

// Go's startFolderMount: start the folder's tree and repository units through
// hostCtl when the unit is not active.
std::expected<void, IoError> start_folder_mount_units(LifecycleWorld &world, const FolderRecord &record) {
    std::string self = world.self_path;
    if (self.empty()) {
        std::error_code ec;
        self = std::filesystem::canonical("/proc/self/exe", ec).string();
        if (ec) {
            return std::unexpected(fail(ec.value(), "folder " + record.id + ": start mount units: executable path: " +
                                                         ec.message()));
        }
    }
    struct MountUnit {
        std::string unit;
        std::string mountpoint;
        std::string what;
    };
    const std::string service = control_service_name(world.layout);
    std::vector<MountUnit> units;
    if (record.git && !record.git->repo.empty()) {
        units.push_back(MountUnit{service + "-folder-git@" + record.id + ".service", record.git->repo_mount,
                                  "repository"});
    }
    units.push_back(MountUnit{service + "-folder@" + record.id + ".service", record.mount, "tree"});
    for (const MountUnit &u : units) {
        if (folder_unit_state_of(world.layout, record.id, u.unit) == "active") {
            continue;
        }
        std::vector<std::string> args = {
            "/usr/bin/systemd-run", "--user", "--quiet", "--collect", "--unit=" + u.unit,
            "-p", "Description=overlayfs-pipeline folder " + record.id + " (" + record.project + ") " + u.what,
            "-p", "Type=forking", "-p", "Restart=on-failure", "-p", "RestartSec=1",
            "-p", "ExecStopPost=-/usr/bin/fusermount3 -u -z " + u.mountpoint,
            self, "folder-mount", "-config", world.config_path, "-id", record.id};
        if (u.what == "repository") {
            args.push_back("-git");
        }
        auto ran = run_host_ctl(world.layout, record.id, args);
        if (!ran) {
            return std::unexpected(ran.error());
        }
        if (ran->exit_code != 0) {
            const std::string status_text = ran->exit_code < 0
                                                ? "signal: " + std::string(::strsignal(-ran->exit_code))
                                                : "exit status " + std::to_string(ran->exit_code);
            return std::unexpected(fail(EIO, "folder " + record.id + ": start unit " + u.unit + ": " + status_text +
                                                  ": " + trim_go_space(ran->out)));
        }
    }
    return {};
}

std::expected<void, IoError> remove_via_folder_job(LifecycleWorld &world, const FolderRecord &record) {
    FolderPending pending;
    pending.op = "remove";
    auto job = run_folder_job(world, record, pending);
    if (!job) {
        return std::unexpected(job.error());
    }
    return {};
}

std::expected<void, IoError> forget_folder(const Layout &layout, std::string_view id) {
    for (const std::string &path : {join_path(folder_state_dir(layout), std::string(id) + ".requests"),
                                    folder_job_lock_path(layout, id), folder_lock_path(layout, id)}) {
        if (auto removed = remove_file(path); !removed) {
            return std::unexpected(fail(removed.error().errno_value, "folder " + std::string(id) + ": remove " + path +
                                                                       ": " + removed.error().to_string()));
        }
    }
    return {};
}

} // namespace

std::expected<void, IoError> stop_folder_mount_units(const Layout &layout, const FolderRecord &record) {
    return stop_mount_units_impl(layout, record);
}

std::expected<void, IoError> start_folder_mount_units(const Layout &layout, const FolderRecord &record,
                                                      const std::string &config_path,
                                                      const std::string &self_path) {
    const std::string service = control_service_name(layout);
    struct MountUnit {
        std::string unit;
        std::string mountpoint;
        std::string what;
    };
    std::vector<MountUnit> units{{service + "-folder@" + record.id + ".service", record.mount, "tree"}};
    if (record.git && !record.git->repo.empty()) {
        units.insert(units.begin(), MountUnit{service + "-folder-git@" + record.id + ".service",
                                              record.git->repo_mount, "repository"});
    }
    for (const MountUnit &u : units) {
        auto state = run_host_ctl(layout, record.id,
                                  {"/usr/bin/systemctl", "--user", "is-active", u.unit});
        if (state && trim_go_space(state->out) == "active") {
            continue;
        }
        std::vector<std::string> args = {"/usr/bin/systemd-run",
                                         "--user",
                                         "--quiet",
                                         "--collect",
                                         "--unit=" + u.unit,
                                         "-p",
                                         "Description=overlayfs-pipeline folder " + record.id + " (" + record.project +
                                             ") " + u.what,
                                         "-p",
                                         "Type=forking",
                                         "-p",
                                         "Restart=on-failure",
                                         "-p",
                                         "RestartSec=1",
                                         "-p",
                                         "ExecStopPost=-/usr/bin/fusermount3 -u -z " + u.mountpoint,
                                         self_path,
                                         "folder-mount",
                                         "-config",
                                         config_path,
                                         "-id",
                                         record.id};
        if (u.what == "repository") {
            args.push_back("-git");
        }
        auto ran = run_host_ctl(layout, record.id, args);
        if (!ran) {
            return std::unexpected(ran.error());
        }
        if (ran->exit_code != 0) {
            return std::unexpected(fail(EIO, "folder " + record.id + ": start unit " + u.unit + ": " +
                                                  go_exit_code_text(ran->exit_code) + ": " +
                                                  trim_go_space(ran->out)));
        }
    }
    return {};
}

std::expected<std::string, IoError> folder_job_run(LifecycleWorld &world, const FolderRecord &source,
                                                   const FolderPending &pending) {
    return run_folder_job(world, source, pending);
}

std::expected<json::Value, std::string> folder_report_unmarshal(std::string_view stdout_text) {
    const std::string syntax = control::json_syntax_error(stdout_text);
    if (!syntax.empty()) {
        return std::unexpected(syntax);
    }
    auto parsed = json::parse(stdout_text);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    if (!parsed->is_object() && !parsed->is_null()) {
        const char *what = "value";
        switch (parsed->kind()) {
        case json::Value::Kind::Null:
            what = "null";
            break;
        case json::Value::Kind::Bool:
            what = "bool";
            break;
        case json::Value::Kind::Int:
            what = "number";
            break;
        case json::Value::Kind::String:
            what = "string";
            break;
        case json::Value::Kind::Array:
            what = "array";
            break;
        case json::Value::Kind::Object:
            what = "object";
            break;
        }
        return std::unexpected(std::string("json: cannot unmarshal ") + what +
                               " into Go value of type map[string]interface {}");
    }
    // Go's map[string]any after Unmarshal and its encoding/json text again.
    std::function<json::Value(const json::Value &)> normalise = [&](const json::Value &value) -> json::Value {
        switch (value.kind()) {
        case json::Value::Kind::Int:
            return json::Value::number(json_float_text(std::strtod(value.number_text().c_str(), nullptr)));
        case json::Value::Kind::Array: {
            std::vector<json::Value> items;
            items.reserve(value.array().size());
            for (const json::Value &item : value.array()) {
                items.push_back(normalise(item));
            }
            return json::Value::array(std::move(items));
        }
        case json::Value::Kind::Object: {
            std::vector<std::pair<std::string, json::Value>> fields;
            for (const auto &field : value.object()) {
                auto at = std::find_if(fields.begin(), fields.end(),
                                       [&](const auto &have) { return have.first == field.first; });
                if (at != fields.end()) {
                    at->second = normalise(field.second);
                } else {
                    fields.emplace_back(field.first, normalise(field.second));
                }
            }
            std::sort(fields.begin(), fields.end(),
                      [](const auto &a, const auto &b) { return a.first < b.first; });
            return json::Value::object(std::move(fields));
        }
        default:
            return value;
        }
    };
    return normalise(*parsed);
}

std::expected<json::Value, IoError> folder_job_report(LifecycleWorld &world, const FolderRecord &source,
                                                      const FolderPending &pending) {
    auto ran = run_folder_job(world, source, pending);
    if (!ran) {
        return std::unexpected(ran.error());
    }
    auto report = folder_report_unmarshal(*ran);
    if (!report) {
        return std::unexpected(fail(EINVAL, "folder " + source.id + ": the " + pending.op +
                                               " job printed no report: " + report.error() + ": " +
                                               go_quote(*ran)));
    }
    return *report;
}

std::expected<std::vector<std::string>, IoError> folder_chain_lowers(LifecycleWorld &world, std::string_view name,
                                                                     std::string_view key) {
    if (world.snaps == nullptr) {
        return std::unexpected(fail(EINVAL, "folder_lifecycle: chain_lowers has no snapshot store"));
    }
    const std::string dir = lock_dir(world.layout);
    if (auto made = ensure_dir(dir, 0700); !made) {
        return std::unexpected(made.error());
    }
    auto gate = lock_verified(join_path(dir, "maintenance.gate"), LockMode::Shared, world.lock_timeout,
                              "maintenance gate");
    if (!gate) {
        return std::unexpected(gate.error());
    }
    auto maint = lock_verified(join_path(dir, "maintenance.lock"), LockMode::Shared, world.lock_timeout, "maintenance");
    if (!maint) {
        return std::unexpected(maint.error());
    }
    gate->reset();
    // snapshotDepth (publication.go:325-349).
    const std::string parent(name);
    std::string source = parent;
    if (!parent.empty()) {
        const std::string flat = "flat-" + parent;
        auto stat = world.snaps->stat(flat);
        if (stat) {
            if (stat->kind != SnapKind::Committed || !stat->parent.empty()) {
                return std::unexpected(fail(EINVAL, "invalid checkpoint \"" + flat + "\""));
            }
            source = flat;
        } else if (!stat.error().is_not_found()) {
            return std::unexpected(fail(EINVAL, "inspect checkpoint \"" + flat + "\": " + stat.error().text));
        } else {
            for (std::string k = parent; !k.empty();) {
                auto info = world.snaps->stat(k);
                if (!info) {
                    return std::unexpected(fail(EINVAL, "inspect parent \"" + k + "\": " + info.error().text));
                }
                if (info->kind != SnapKind::Committed) {
                    return std::unexpected(fail(EINVAL, "parent \"" + k + "\" is not committed"));
                }
                k = info->parent;
            }
        }
    }
    auto mounts = world.snaps->view(key, source);
    if (!mounts) {
        return std::unexpected(fail(EINVAL, "folder: view of " + source + ": " + mounts.error().text));
    }
    auto lowers = mount_lowers(*mounts);
    if (!lowers) {
        (void)world.snaps->remove(key);
        return std::unexpected(lowers.error());
    }
    return *lowers;
}

// folderUndeleteCommand (folder_agent.go:545-580): stop the folder's tree
// unit, run the undelete job, clear pending, save, start the mount units
// again, and return the job's JSON report.
std::expected<std::string, IoError> folder_undelete_command(LifecycleWorld &world, int uid, const std::string &id,
                                                             const std::vector<std::string> &paths) {
    auto held = lock_folder(world.layout, id, world.lock_timeout);
    if (!held) {
        return std::unexpected(held.error());
    }
    auto record = load_folder(world.layout, id);
    if (!record) {
        return std::unexpected(record.error());
    }
    if (uid != static_cast<int>(::geteuid()) && uid != static_cast<int>(record->owner_uid)) {
        IoError refused = fail(EPERM, "folder " + id + " belongs to uid " + std::to_string(record->owner_uid) +
                                          ", not to the caller (uid " + std::to_string(uid) + ")");
        refused.classification = IoError::Classification::Usage;
        return std::unexpected(refused);
    }
    const std::string unit = control_service_name(world.layout) + "-folder@" + id + ".service";
    auto stopped = run_host_ctl(world.layout, id, {"/usr/bin/systemctl", "--user", "stop", unit});
    if (!stopped) {
        return std::unexpected(stopped.error());
    }
    if (stopped->exit_code != 0 && stopped->out.find("not loaded") == std::string::npos) {
        return std::unexpected(fail(EIO, "folder " + id + ": stop unit " + unit + ": " +
                                             go_exit_code_text(stopped->exit_code) + ": " +
                                             trim_go_space(stopped->out)));
    }
    FolderPending pending;
    pending.op = "undelete";
    pending.paths = paths;
    std::string report_text;
    auto job = run_folder_job(world, *record, pending, &report_text);
    record->pending.reset();
    if (auto saved = save_folder(world.layout, *record); !saved) {
        return std::unexpected(saved.error());
    }
    auto mounted = start_folder_mount_units(world, *record);
    if (!mounted) {
        if (!job) {
            IoError joined = fail(job.error().errno_value,
                                  job.error().to_string() + "\n" + mounted.error().to_string());
            joined.classification = job.error().classification;
            return std::unexpected(joined);
        }
        return std::unexpected(mounted.error());
    }
    if (!job) {
        return std::unexpected(job.error());
    }
    return report_text;
}

std::expected<std::string, IoError> take_folder_shadow(LifecycleWorld &world, FolderRecord &record) {
    if (!record.git || record.git->repo.empty()) {
        return std::unexpected(fail(EINVAL, "folder " + record.id +
                                               " has no repository of its own (created before S3, or a kind without one); no shadow"));
    }
    std::vector<std::string> published_argv;
    if (!record.git->canonical.empty()) {
        published_argv.push_back("-C");
        published_argv.push_back(record.git->canonical);
    }
    published_argv.insert(published_argv.end(), {"rev-parse", "--verify", "-q", std::string(kPublishedRef) + "^{commit}"});
    std::string published;
    if (auto out = capture_git(published_argv); out) {
        published = *out;
    }
    const std::int64_t stamp = folder_stamp(record);
    if (auto sanitized = sanitize_folder_repo(record.git->repo, record.git->empty_hooks); !sanitized) {
        return std::unexpected(sanitized.error());
    }
    FolderPending pending;
    pending.op = "shadow";
    pending.base = published;
    auto job = run_folder_job(world, record, pending);
    record.pending.reset();
    if (!job) {
        (void)save_folder(world.layout, record);
        return std::unexpected(job.error());
    }
    const std::string &report_text = *job;
    auto parsed = json::parse(report_text);
    if (!parsed || !parsed->is_object()) {
        (void)save_folder(world.layout, record);
        std::string why = "json: not an object";
        if (!parsed) {
            why = parsed.error();
        }
        return std::unexpected(fail(EIO, "folder " + record.id + ": the shadow job printed no report: " + why +
                                               ": \"" + report_text + "\""));
    }
    const json::Value &report = *parsed;
    const auto field_string = [&](std::string_view key) -> std::string {
        const json::Value *v = report.field(key);
        return v != nullptr && v->kind() == json::Value::Kind::String ? v->str() : std::string();
    };
    const auto field_bool = [&](std::string_view key) -> bool {
        const json::Value *v = report.field(key);
        return v != nullptr && v->kind() == json::Value::Kind::Bool && v->boolean();
    };
    const auto number_text_u64 = [](const json::Value &value) -> std::uint64_t {
        if (value.kind() != json::Value::Kind::Int) {
            return 0;
        }
        try {
            return std::stoull(value.number_text());
        } catch (...) {
            return 0;
        }
    };
    const auto field_u64 = [&](std::string_view key) -> std::uint64_t {
        const json::Value *v = report.field(key);
        return v == nullptr ? 0 : number_text_u64(*v);
    };
    const auto field_strings = [&](std::string_view key) -> std::vector<std::string> {
        std::vector<std::string> out;
        const json::Value *v = report.field(key);
        if (v == nullptr || !v->is_array()) {
            return out;
        }
        for (const json::Value &item : v->array()) {
            if (item.kind() == json::Value::Kind::String) {
                out.push_back(item.str());
            }
        }
        return out;
    };
    if (const json::Value *ref = report.field("refused"); ref != nullptr && ref->is_object()) {
        const json::Value *bytes_field = ref->field("bytes");
        const std::uint64_t bytes = bytes_field == nullptr ? 0 : number_text_u64(*bytes_field);
        const std::uint64_t cap = static_cast<std::uint64_t>(std::max<std::int64_t>(record.max_upper_bytes, 1));
        record.git->shadow_refused = FolderShadowRefused{
            utc_now(), static_cast<std::int64_t>(bytes), static_cast<std::int64_t>(cap),
            "the shadow repository " + shadow_repo(record) + " would hold " + std::to_string(bytes) +
                " bytes, above its cap of " + std::to_string(cap) + " (the folder's max_upper_bytes)"};
        if (auto saved = save_folder(world.layout, record); !saved) {
            return std::unexpected(saved.error());
        }
        folder_error_record(world, "folder shadow refused: over the shadow cap; the folder is not reapable",
                            {{"folder", record.id},
                             {"project", record.project},
                             {"owner_uid", std::to_string(record.owner_uid)},
                             {"bytes", std::to_string(bytes)},
                             {"cap", std::to_string(cap)},
                             {"repo", shadow_repo(record)}});
        return std::unexpected(fail(EIO, "folder " + record.id + ": shadow refused: " +
                                               record.git->shadow_refused->reason +
                                               "; the folder is not reapable until a shadow fits"));
    }
    record.git->shadow_refused.reset();
    if (const std::string why = field_string("waiting"); !why.empty()) {
        if (!record.git->waiting || record.git->waiting->reason != why) {
            folder_warn_record(world, "folder shadow waits for the folder's next request: objects the client has not delivered",
                               {{"folder", record.id},
                                {"project", record.project},
                                {"owner_uid", std::to_string(record.owner_uid)},
                                {"reason", why}});
        }
        record.git->waiting = FolderWaiting{utc_now(), why, stamp, ""};
        if (auto saved = save_folder(world.layout, record); !saved) {
            return std::unexpected(saved.error());
        }
        return report_text;
    }
    record.git->waiting.reset();
    FolderShadow shadow;
    shadow.commit = field_string("commit");
    shadow.taken = field_string("taken");
    shadow.checked = utc_now();
    shadow.stamp = stamp;
    shadow.clean = field_bool("clean");
    shadow.ignored_work = field_strings("ignored_work");
    shadow.git_work = field_strings("git_work");
    shadow.gitstate = field_string("gitstate");
    shadow.bytes = static_cast<std::int64_t>(field_u64("shadow_bytes"));
    record.git->shadow = std::move(shadow);
    if (auto saved = save_folder(world.layout, record); !saved) {
        return std::unexpected(saved.error());
    }
    if (!field_bool("unchanged")) {
        folder_info_record(world, "folder shadow taken",
                           {{"folder", record.id},
                            {"project", record.project},
                            {"commit", record.git->shadow->commit},
                            {"ref", std::string(kShadowRefPrefix) + record.id},
                            {"repo", shadow_repo(record)},
                            {"clean", record.git->shadow->clean ? "true" : "false"},
                            {"ignored_work", std::to_string(record.git->shadow->ignored_work.size())}});
    }
    return report_text;
}

std::expected<std::string, IoError> folder_prepare_job(const FolderRecord &record, const std::string &fuse_bin,
                                                        const std::string &object_store) {
    if (record.kind == "overlay") {
        if (auto prepared = prepare_dirs(record); !prepared) {
            return std::unexpected(prepared.error());
        }
        return std::string("{\"mode\":\"prepare\",\"written\":[]}\n");
    }
    if (record.kind != "git" || !record.git || !record.pending) {
        return std::unexpected(fail(EINVAL, "folder " + record.id + ": prepare needs a pending git record"));
    }
    if (auto prepared = prepare_dirs(record); !prepared) {
        return std::unexpected(prepared.error());
    }
    if (auto built = build_folder_repo(record, record.git->head); !built) {
        return std::unexpected(built.error());
    }
    if (record.git->head == record.pending->base) {
        return std::string("{\"mode\":\"prepare\",\"written\":[]}\n");
    }
    auto ran = run_rechain(record, fuse_bin, "materialize", object_store, record.lowers, record.lowers,
                           record.pending->base);
    if (!ran) {
        return std::unexpected(ran.error());
    }
    std::error_code ec;
    std::filesystem::remove_all(join_path(record.store, "rechain-plan"), ec);
    if (ec) {
        return std::unexpected(fail(ec.value(), "folder " + record.id + ": remove rechain-plan: " + ec.message()));
    }
    return ran->json;
}

std::expected<void, IoError> folder_remove_job(const FolderRecord &record) {
    if (auto detached = detach_and_remove_store(record); !detached) {
        return detached;
    }
    // folder.go folderRemove, after the store is gone and before the repository.
    WS_KILL_POINT("folder-remove-job-store");
    return remove_repo_and_mountpoints(record);
}

std::expected<void, IoError> finish_remove(LifecycleWorld &world, const FolderRecord &record) {
    // Go's removeFolder lives in folder_shadow.go. This is the host it calls:
    // the job (folder.go folderRemove) and the snapshot view. One function.
    RemoveHost host;
    host.folder_job = [&world](const FolderRecord &folder) -> std::expected<void, IoError> {
        return remove_via_folder_job(world, folder);
    };
    host.remove_view = [&](const FolderRecord &folder) -> std::expected<void, IoError> {
        if (folder.git && !folder.git->repo.empty()) {
            if (auto swept = sweep_request_views(folder); !swept) {
                return swept;
            }
        }
        return drop_view_for_remove(world, folder);
    };
    if (auto removed = remove_folder(world.layout, record, host); !removed) {
        return removed;
    }
    // forgetFolder is folder.go, after the record-removed kill and before the
    // journal goes. remove_folder already removed the journal; the locks are
    // dropped here so a finished remove does not leave them.
    return forget_folder(world.layout, record.id);
}

std::expected<void, IoError> undo_create(LifecycleWorld &world, const FolderRecord &record) {
    if (auto stopped = stop_folder_mount_units(world.layout, record); !stopped) {
        return stopped;
    }
    if (auto stopped = stop_folder_daemon(record); !stopped) {
        return stopped;
    }
    if (auto job = remove_via_folder_job(world, record); !job) {
        return job;
    }
    if (auto dropped = drop_view(world, record.view); !dropped) {
        return dropped;
    }
    if (auto removed = remove_file(folder_record_file(world.layout, record.id)); !removed) {
        return removed;
    }
    if (auto forgot = forget_folder(world.layout, record.id); !forgot) {
        return forgot;
    }
    auto cleared = remove_folder_create_journal(world.layout, record.id);
    if (!cleared && cleared.error().errno_value == ENOENT) {
        return {};
    }
    return cleared;
}

namespace {

// json.Unmarshal into folderRecord: the parse failure in Go's words.
std::expected<FolderRecord, std::string> parse_journal_record(std::string_view bytes, const std::string &path) {
    auto record = parse_folder_record_json(bytes, path);
    if (!record) {
        return std::unexpected(record.error().to_string());
    }
    return *record;
}

} // namespace

std::expected<std::unique_ptr<RecoveryStore>, IoError> RecoveryStore::open(LifecycleWorld &world) {
    auto guard = std::unique_ptr<RecoveryStore>(new RecoveryStore(world));
    auto plugin = dial_snapshot_plugin(world.plugin_socket, world.plugin_timeout_seconds);
    if (!plugin) {
        return std::unexpected(fail(EIO, plugin.error()));
    }
    auto opened = SnapshotStore::open_shared(world.layout.root);
    if (!opened) {
        const std::string detail = opened.error().text.empty() ? "snapshot store open failed" : opened.error().text;
        return std::unexpected(fail(opened.error().errno_value,
                                    "open snapshot store " + world.layout.root + ": " + detail));
    }
    guard->owned_ = std::make_unique<SnapshotStore>(std::move(*opened));
    world.snaps = guard->owned_.get();
    return guard;
}

RecoveryStore::~RecoveryStore() {
    if (world_ != nullptr) {
        world_->snaps = previous_;
    }
}

void folder_info_record(LifecycleWorld &world, std::string_view message,
                        const std::vector<std::pair<std::string, std::string>> &attrs) {
    if (world.info_log) {
        // The command's logger is the single writer of the record (stderr and
        // the audit session, as Go's setupLogging handler is both).
        world.info_log(message, attrs);
        return;
    }
    if (world.audit) {
        std::vector<Attr> record;
        record.reserve(attrs.size());
        for (const auto &[key, value] : attrs) {
            record.push_back(Attr::str(key, value));
        }
        world.audit->record(Level::Info, message, std::move(record));
    }
}

void folder_warn_record(LifecycleWorld &world, std::string_view message,
                        const std::vector<std::pair<std::string, std::string>> &attrs) {
    if (world.warn_log) {
        world.warn_log(message, attrs);
        return;
    }
    if (world.audit) {
        std::vector<Attr> record;
        record.reserve(attrs.size());
        for (const auto &[key, value] : attrs) {
            record.push_back(Attr::str(key, value));
        }
        world.audit->record(Level::Warn, message, std::move(record));
    }
}

void folder_error_record(LifecycleWorld &world, std::string_view message,
                         const std::vector<std::pair<std::string, std::string>> &attrs) {
    if (world.error_log) {
        world.error_log(message, attrs);
        return;
    }
    if (world.audit) {
        std::vector<Attr> record;
        record.reserve(attrs.size());
        for (const auto &[key, value] : attrs) {
            record.push_back(Attr::str(key, value));
        }
        world.audit->record(Level::Error, message, std::move(record));
    }
}

void folder_record_attrs(LifecycleWorld &world, Level level, std::string_view message, std::vector<Attr> attrs) {
    if (world.record_log) {
        world.record_log(level, message, attrs);
        return;
    }
    if (world.audit) {
        world.audit->record(level, message, std::move(attrs));
    }
}

void folder_lost_record(LifecycleWorld &world, const FolderRecord &record, std::string_view why) {
    folder_record_attrs(world, Level::Error, "folder lost with the store: no usable shadow, not recreated",
                        {Attr::str("folder", record.id), Attr::str("project", record.project),
                         Attr::integer("owner_uid", record.owner_uid), Attr::str("store", std::string(why)),
                         Attr::str("reason", record.lost ? record.lost->reason : std::string())});
}

std::expected<void, IoError> recover_create(LifecycleWorld &world, std::string_view id) {
    const std::string path = folder_create_path(world.layout, id);
    auto bytes = read_exact(path);
    if (!bytes) {
        if (bytes.error().errno_value == ENOENT) {
            return {};
        }
        return std::unexpected(bytes.error());
    }
    auto record = parse_journal_record(*bytes, path);
    if (!record) {
        return std::unexpected(fail(EINVAL, "folder " + std::string(id) +
                                              ": parse its create journal: " + record.error()));
    }
    auto store = RecoveryStore::open(world);
    if (!store) {
        return std::unexpected(store.error());
    }
    if (auto undone = undo_create(world, *record); !undone) {
        return undone;
    }
    folder_info_record(world, "folder create recovered: undone", {{"folder", std::string(id)}});
    return {};
}

std::expected<void, IoError> recover_remove(LifecycleWorld &world, std::string_view id) {
    const std::string path = folder_remove_path(world.layout, id);
    auto bytes = read_exact(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto record = parse_journal_record(*bytes, path);
    if (!record) {
        return std::unexpected(fail(EINVAL, "folder " + std::string(id) + ": the remove journal " + path +
                                              " does not parse: " + record.error()));
    }
    if (auto stopped = stop_folder_mount_units(world.layout, *record); !stopped) {
        return stopped;
    }
    // removeFolder rewrites the journal, runs the folder job and removes the
    // shadow repository and request views before it dials the snapshotter for
    // the view's removal. The host dials inside remove_view, Go's order.
    RemoveHost host;
    host.folder_job = [&world](const FolderRecord &folder) -> std::expected<void, IoError> {
        return remove_via_folder_job(world, folder);
    };
    host.remove_view = [&](const FolderRecord &folder) -> std::expected<void, IoError> {
        if (folder.git && !folder.git->repo.empty()) {
            if (auto swept = sweep_request_views(folder); !swept) {
                return swept;
            }
        }
        auto store = RecoveryStore::open(world);
        if (!store) {
            return std::unexpected(store.error());
        }
        return drop_view_for_remove(world, folder);
    };
    if (auto removed = remove_folder(world.layout, *record, host); !removed) {
        return removed;
    }
    if (auto forgot = forget_folder(world.layout, record->id); !forgot) {
        return forgot;
    }
    folder_info_record(world, "folder removal recovered: finished from its journal",
                       {{"folder", std::string(id)}});
    return {};
}

std::expected<void, IoError> recover_folder_journals(LifecycleWorld &world, std::string_view only) {
    const std::string dir = folder_state_dir(world.layout);
    std::vector<IoError> errors;
    auto take = [&](std::string_view suffix, auto &&recover, std::string_view kind) {
        for (const std::string &id : list_suffix(dir, suffix)) {
            if (!only.empty() && id != only) continue;
            auto held = lock_folder(world.layout, id, std::chrono::milliseconds{0});
            if (!held) {
                const std::string message = "folder " + std::string(kind) + " recovery deferred: the folder is busy";
                const std::vector<std::pair<std::string, std::string>> fields{
                    {"folder", id}, {"error", held.error().to_string()}};
                folder_info_record(world, message, fields);
                continue;
            }
            if (auto ran = recover(id); !ran) {
                IoError error = ran.error();
                error.text = "folder " + id + ": " + error.to_string();
                errors.push_back(std::move(error));
            }
        }
    };
    take(".create", [&](const std::string &id) { return recover_create(world, id); }, "create");
    take(".remove", [&](const std::string &id) { return recover_remove(world, id); }, "remove");
    take(".restore", [&](const std::string &id) { return recover_folder_restore(world, id); }, "restore");
    // folderRecover's rechain loop: recoverOne takes the folder lock even
    // when no rechain journal exists (the lock file is Go's side effect) and
    // defers a busy folder.
    std::vector<std::string> rechain_ids;
    if (only.empty()) {
        rechain_ids = list_suffix(dir, ".rechain");
    } else {
        rechain_ids.push_back(std::string(only));
    }
    for (const std::string &id : rechain_ids) {
        auto held = lock_folder(world.layout, id, std::chrono::milliseconds{0});
        if (!held) {
            const std::string message = "folder recovery deferred: the folder is busy";
            const std::vector<std::pair<std::string, std::string>> fields{
                {"folder", id}, {"error", held.error().to_string()}};
            folder_info_record(world, message, fields);
            continue;
        }
        auto journal = read_folder_rechain_journal(world.layout, id);
        if (!journal) {
            if (journal.error().errno_value == ENOENT) {
                continue;
            }
            IoError error = journal.error();
            error.text = "folder " + id + ": parse its rechain journal: " + error.to_string();
            error.text = "folder " + id + ": " + error.text;
            errors.push_back(std::move(error));
            continue;
        }
        std::expected<void, IoError> ran = std::unexpected(fail(EINVAL, "folder recovery has no rechain job world"));
        if (world.recover_rechain) {
            ran = world.recover_rechain(id, *journal);
        }
        if (!ran) {
            IoError error = ran.error();
            error.text = "folder " + id + ": " + error.to_string();
            errors.push_back(std::move(error));
        }
    }
    if (!errors.empty()) {
        std::string joined;
        bool usage = false;
        for (const auto &error : errors) {
            if (!joined.empty()) joined += "\n";
            joined += error.to_string();
            if (error.classification == IoError::Classification::Usage) usage = true;
        }
        IoError combined = fail(errors.front().errno_value == 0 ? EIO : errors.front().errno_value, std::move(joined));
        if (usage) combined.classification = IoError::Classification::Usage;
        return std::unexpected(std::move(combined));
    }
    return {};
}

std::expected<void, IoError> check_linger() {
    const uid_t uid = ::geteuid();
    errno = 0;
    const passwd *pw = ::getpwuid(uid);
    if (pw == nullptr || pw->pw_name == nullptr) {
        return std::unexpected(fail(errno == 0 ? ENOENT : errno,
                                    "folder: look up the service user (uid " + std::to_string(uid) +
                                        "): user: unknown userid " + std::to_string(uid)));
    }
    const std::string path = std::string("/var/lib/systemd/linger/") + pw->pw_name;
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) {
        const int err = errno;
        return std::unexpected(fail(
            err, "folder: the service user " + std::string(pw->pw_name) + " does not linger (stat " + path + ": " +
                     go_errno_text(err) +
                     "): its systemd user manager, which runs the folder units, stops with its last session; the operator runs `loginctl enable-linger " +
                     pw->pw_name + "` (deploy/provision.sh does)"));
    }
    return {};
}

namespace {

FolderMountRequest mount_request_of(const FolderRecord &record) {
    FolderMountRequest request;
    request.id = record.id;
    request.store = record.store;
    request.lowers = record.lowers;
    request.mountpoint = record.mount;
    request.owner_uid = static_cast<int>(record.owner_uid);
    request.owner_gid = static_cast<int>(record.owner_gid);
    request.trash_max_bytes = static_cast<std::uint64_t>(record.trash_max_bytes);
    request.max_upper_bytes = static_cast<std::uint64_t>(record.max_upper_bytes);
    request.build_dirs = record.build_dirs;
    if (record.git) {
        request.git_repo = record.git->repo;
    }
    return request;
}

// The engine config of a layout whose file is the caller's: project_paths and
// lock wait come from the world that create got, everything else from the
// layout. What load_project and overlay_generation read.
ProjectConfig engine_config(const LifecycleWorld &world) {
    ProjectConfig cfg;
    cfg.layout = world.layout;
    cfg.project_paths = world.project_paths;
    cfg.lock_wait = world.lock_wait.value_or(world.lock_timeout);
    cfg.lock_timeout = world.lock_timeout;
    return cfg;
}

OverlayConfig overlay_config(const LifecycleWorld &world) {
    OverlayConfig cfg;
    cfg.layout = world.layout;
    cfg.project_paths = world.project_paths;
    cfg.lock_timeout = world.lock_timeout;
    return cfg;
}

// The project's snapshots the store lists now, by key, in Go's Info.Kind text
// (walkRecords, project.go:999).
std::expected<SnapshotRecords, IoError> pinned_records(SnapshotStore &store) {
    SnapshotRecords records;
    auto walked = store.walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        records.emplace(info.name, std::string(snap_kind_label(info.kind)));
        return {};
    });
    if (!walked) {
        return std::unexpected(fail(EIO, "folder: list snapshots: " + walked.error().text));
    }
    return records;
}

// overlayCreateBase (folder.go:866-899): what a folder of an overlay base takes
// from its base at create, the base's current version and the layers of that
// version. One read, under the base's up lock: overlayUp records a version
// (saveOverlayVersions) before it releases that lock, so a create that holds
// the lock sees every version an up that finished before it wrote, and a
// create that waited for a busy base took the lock after that up let go. The
// store answers (the base kind's Generation): a version key the store no
// longer holds is no version, and the refusal below names it.
std::expected<std::string, IoError> overlay_create_base(LifecycleWorld &world, const std::string &project,
                                                        FolderRecord &record) {
    if (world.snaps == nullptr) {
        return std::unexpected(fail(EINVAL, "folder_lifecycle: overlay create needs a snapshot store"));
    }
    auto records = pinned_records(*world.snaps);
    if (!records) {
        return std::unexpected(records.error());
    }
    OverlayProject base_project;
    base_project.name = project;
    auto read = overlay_generation(overlay_config(world), base_project, *records);
    if (!read) {
        return std::unexpected(read.error());
    }
    const std::string gen = *read;
    if (gen.empty()) {
        IoError refused =
            fail(EINVAL, "folder: project " + project + " has no version yet; up it with a tar first");
        refused.classification = IoError::Classification::Usage;
        return std::unexpected(refused);
    }
    record.generation = gen;
    if (auto chained = chain_lowers(world, gen, record.view, record.lowers); !chained) {
        return std::unexpected(chained.error());
    }
    record.lowers_null = false;
    record.pending = FolderPending{"prepare", {}, gen, {}, {}};
    return gen;
}

// pinOverlayFolder (folder.go:829-862): the version a folder of an overlay
// base pins is the base's CURRENT one, read under the base's up lock, so a
// create that started before a concurrent up advanced the base cannot pin the
// version that up replaced. The lock is Go's upLockWithin(cfg.lockTimeout()):
// it waits, and a busy base is upLockWithin's refusal.
//
// This lock writes the runtime marker: acquire_up_lock_within is upLockWithin,
// so while the pin holds it, a caller that finds the lock busy is refused with
// this create's text, pid and time. UpLock's destructor unlinks whatever is at
// the marker path when it goes, this create's own marker included.
//
// Refusals, Go's texts (folder.go:833-841):
//   - loadProject fails: the error itself.
//   - the record is not this overlay base, is down, or declares another path:
//     "folder <id>: overlay base <project> changed during create; retry".
//   - no current committed version: "folder: project <project> has no version
//     yet; up it with a tar first".
//
// The journal and the record are saved here, as Go saves them, before the
// base's up lock is dropped; everything after (prepare, mount) runs unlocked.
std::expected<std::string, IoError> pin_overlay_folder(LifecycleWorld &world, std::string_view base,
                                                       std::string_view path_in_container, FolderRecord &record) {
    const std::string project = record.project;
    if (!base.empty()) {
        return std::unexpected(fail(
            EINVAL, "folder: project " + project +
                        " is an overlay base: its folders pin the base's current version, and --base names a commit, which it has none of"));
    }
    const std::chrono::milliseconds up_wait = world.lock_wait.value_or(world.lock_timeout);
    auto up = acquire_up_lock_within(overlay_config(world), project, "pinning an overlay version", up_wait);
    if (!up) {
        return std::unexpected(up.error());
    }
    auto loaded = load_project(engine_config(world), project);
    if (loaded && (loaded->kind != kOverlayKind || loaded->down)) {
        return std::unexpected(fail(EINVAL, "folder " + record.id + ": overlay base " + project +
                                               " changed during create; retry"));
    }
    if (loaded && loaded->file.path != std::string(path_in_container)) {
        return std::unexpected(fail(EINVAL, "folder " + record.id + ": overlay base " + project +
                                               " changed during create; retry"));
    }
    auto gen = overlay_create_base(world, project, record);
    if (!gen) {
        return std::unexpected(gen.error());
    }
    if (auto journaled = write_folder_create_journal(world.layout, record); !journaled) {
        return std::unexpected(journaled.error());
    }
    if (auto saved = save_folder(world.layout, record); !saved) {
        return std::unexpected(saved.error());
    }
    return *gen;
}

std::expected<std::string, IoError> published_commit(const std::string &canonical) {
    if (canonical.empty()) {
        return std::unexpected(fail(EINVAL, "folder: project has no published line: no canonical repository"));
    }
    auto out = capture_git({"-C", canonical, "rev-parse", "--verify", "refs/heads/published^{commit}"});
    if (!out) {
        return std::unexpected(fail(out.error().errno_value, "folder: project has no published line: " + out.error().to_string()));
    }
    return out;
}

std::string join_arg_words(const std::vector<std::string> &args) {
    std::string out;
    for (const std::string &arg : args) {
        if (!out.empty()) {
            out.push_back(' ');
        }
        out += arg;
    }
    return out;
}

std::string git_status_text(int status) {
    if (WIFEXITED(status)) {
        return "exit status " + std::to_string(WEXITSTATUS(status));
    }
    if (WIFSIGNALED(status)) {
        std::string name = ::strsignal(WTERMSIG(status));
        for (char &c : name) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return "signal: " + name;
    }
    return "exit status -1";
}

// Go's gitOutput(dir, args...): git args... with cmd.Dir = dir, stdout
// captured and trimmed, and the error "git <args>: exit status N" (or the
// fork/exec error when the directory or executable is missing). Stderr is the
// caller's stderr when FORWARD_STDERR is set (folder.go's published line and
// base checks).
std::expected<std::string, IoError> git_output_go(const std::string &dir, const std::vector<std::string> &args,
                                                   bool forward_stderr) {
    auto spawned = sysx::spawn_piped_session("git", args, {}, dir, false);
    if (!spawned) {
        return std::unexpected(fail(spawned.error(), "git " + join_arg_words(args) +
                                                          ": fork/exec /usr/bin/git: " + go_errno_text(spawned.error())));
    }
    ovl::sys::Spawned child = std::move(*spawned);
    child.stdin_write.reset();
    std::string out;
    std::string err;
    const auto read_all = [](std::string &dest, ovl::sys::UniqueFd &fd) {
        char buf[4096];
        for (;;) {
            const ssize_t n = ::read(fd.as_raw_fd(), buf, sizeof buf);
            if (n < 0) {
                if (errno == EINTR) continue;
                return;
            }
            if (n == 0) return;
            dest.append(buf, static_cast<std::size_t>(n));
        }
    };
    std::thread err_reader([&] { read_all(err, child.stderr_read); });
    read_all(out, child.stdout_read);
    err_reader.join();
    int status = 0;
    while (::waitpid(static_cast<pid_t>(child.pid), &status, 0) < 0 && errno == EINTR) {
    }
    if (forward_stderr && !err.empty()) {
        std::size_t at = 0;
        while (at < err.size()) {
            const ssize_t n = ::write(STDERR_FILENO, err.data() + at, err.size() - at);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            at += static_cast<std::size_t>(n);
        }
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        return trim_go_space(out);
    }
    return std::unexpected(fail(EIO, "git " + join_arg_words(args) + ": " + git_status_text(status)));
}

std::string git_capture_status_text(int code) {
    if (code < 0) {
        return "signal: killed";
    }
    return "exit status " + std::to_string(code);
}

// initBorrowing (project.go:1171-1185): a bare repository borrowing canonical
// objects. Errors are Go's.
std::expected<void, IoError> init_borrowing(const std::string &repo, const std::string &objects) {
    auto init = git_capture({"init", "-q", "--bare", repo});
    if (init.code != 0) {
        return std::unexpected(fail(EIO, "init " + repo + ": " + git_capture_status_text(init.code) + ": " +
                                            trim_go_space(init.out + init.err)));
    }
    auto config = git_capture({"-C", repo, "config", "uploadpack.allowAnySHA1InWant", "true"});
    if (config.code != 0) {
        return std::unexpected(fail(EIO, "configure " + repo + ": " + git_capture_status_text(config.code) + ": " +
                                            trim_go_space(config.out + config.err)));
    }
    auto fsync = git_capture({"config", "--file", join_path(repo, "config"), "core.fsync", std::string(kGitFsync)});
    if (fsync.code != 0) {
        return std::unexpected(fail(EIO, "set core.fsync=" + std::string(kGitFsync) + " in " + repo + ": " +
                                            git_capture_status_text(fsync.code) + ": " +
                                            trim_go_space(fsync.out + fsync.err)));
    }
    if (!objects.empty()) {
        const std::string info = join_path(join_path(repo, "objects"), "info");
        if (auto made = ensure_dir(info, 0700); !made) {
            return std::unexpected(made.error());
        }
        if (auto wrote = atomic_write(join_path(info, "alternates"), objects + "\n"); !wrote) {
            return std::unexpected(wrote.error());
        }
    }
    return {};
}

// nearestGeneration (folder.go:601-618): the nearest first-parent ancestor
// with a committed snapshot, itself first.
std::expected<std::pair<std::string, std::string>, IoError>
nearest_generation(const ProjectRecord &project, const std::string &repo, const std::string &commit,
                   const SnapshotRecords &records) {
    auto ran = git_capture({"-C", repo, "rev-list", "--first-parent", "--max-count=256", commit, "--"});
    if (ran.code != 0) {
        return std::unexpected(fail(EIO, "folder: list the first-parent history of " + commit + ": " +
                                            git_capture_status_text(ran.code)));
    }
    const std::string prefix = project.name + "." + std::to_string(project.epoch) + ".git-";
    std::istringstream fields(ran.out);
    std::string oid;
    while (fields >> oid) {
        const std::string name = prefix + oid;
        if (auto found = records.find(name);
            found != records.end() && found->second == std::string(kSnapshotCommitted)) {
            return std::make_pair(name, oid);
        }
        const std::string flat = "flat-" + name;
        if (auto found = records.find(flat);
            found != records.end() && found->second == std::string(kSnapshotCommitted)) {
            return std::make_pair(name, oid);
        }
    }
    return std::unexpected(fail(EINVAL, "folder: no snapshot " + prefix + "<oid> for " + commit +
                                            " or any of its 256 nearest first-parent ancestors"));
}

std::expected<std::string, IoError> read_stream_fd(int fd) {
    std::string out;
    char buf[65536];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(fail(errno, "read objects-fd: " + go_errno_text(errno)));
        }
        if (n == 0) {
            return out;
        }
        out.append(buf, static_cast<std::size_t>(n));
    }
}

} // namespace

std::expected<FolderCreatePlan, IoError> folder_create_plan(const LifecycleWorld &world,
                                                            const ProjectRecord &project, int uid,
                                                            std::string_view id) {
    FolderCreatePlan plan;
    plan.id = std::string(id);
    plan.project = project.name;
    plan.path_in_container = project.file.path;
    plan.owner_uid = uid;
    plan.owner_gid = uid;
    if (const passwd *pw = ::getpwuid(static_cast<uid_t>(uid)); pw != nullptr && pw->pw_name != nullptr) {
        plan.owner_gid = static_cast<int>(pw->pw_gid);
    }
    const std::uint64_t default_reservation =
        world.default_worktree_reservation_bytes == 0 ? (std::uint64_t{256} << 20)
                                                       : world.default_worktree_reservation_bytes;
    std::uint64_t max_upper = std::uint64_t{2} * default_reservation;
    std::uint64_t trash_max = std::uint64_t{1} << 30;
    if (project.file.has_folder) {
        if (!project.file.folder.max_upper_bytes.empty()) {
            auto parsed = parse_size(project.file.folder.max_upper_bytes);
            max_upper = parsed ? *parsed : 0;
        }
        if (!project.file.folder.trash_max_bytes.empty()) {
            auto parsed = parse_size(project.file.folder.trash_max_bytes);
            trash_max = parsed ? *parsed : 0;
        }
    }
    plan.max_upper_bytes = max_upper;
    plan.trash_max_bytes = trash_max;
    // folderKindForBase(p.state.Kind): "" and "git" are the git kind; any
    // other name than "overlay" is refused here.
    if (project.kind.empty() || project.kind == "git") {
        plan.kind = "git";
    } else if (project.kind == "overlay") {
        plan.kind = "overlay";
    } else {
        return std::unexpected(fail(EINVAL, "folder : its record names kind " + go_quote(clip_client(project.kind)) +
                                               ", and this release knows only \"git\" and \"overlay\""));
    }
    // Record fields (folder.go:675-691).
    plan.folders_dir = folder_folders_dir(world);
    plan.parent = join_path(plan.folders_dir, plan.id);
    plan.mount = join_path(plan.parent, folder_path_base(plan.path_in_container));
    plan.store = join_path(join_path(world.layout.root, "folders"), plan.id);
    plan.view = "folder-" + plan.id + "-1";
    plan.views = 1;
    // folderWorkRules (folder_shadow.go:105-117): folderBuildPaths then the
    // ignored_work globs; a path with ',' or ':' cannot be passed to the fork.
    std::vector<std::string> build;
    if (project.file.has_folder) {
        for (const std::string &dir : project.file.folder.build_dirs) {
            const std::string rel = clean_path(folder_trim_slashes(dir));
            if (rel != "." && !rel.empty() && !rel.starts_with("..") &&
                std::find(build.begin(), build.end(), rel) == build.end()) {
                build.push_back(rel);
            }
        }
    }
    std::sort(build.begin(), build.end());
    std::vector<std::string> globs;
    if (project.file.has_folder) {
        globs = project.file.folder.ignored_work;
    }
    auto check_rule = [&](const std::string &entry) -> std::expected<void, IoError> {
        if (entry.find_first_of(",:") != std::string::npos) {
            IoError refused = fail(EINVAL, "project " + project.name +
                                               ": folder build path or ignored_work glob " + go_quote(entry) +
                                               " contains ',' or ':'");
            refused.classification = IoError::Classification::Usage;
            return std::unexpected(refused);
        }
        return {};
    };
    for (const std::string &entry : build) {
        if (auto ok = check_rule(entry); !ok) return std::unexpected(ok.error());
    }
    for (const std::string &entry : globs) {
        if (auto ok = check_rule(entry); !ok) return std::unexpected(ok.error());
    }
    plan.build_dirs = std::move(build);
    plan.ignored_work = std::move(globs);
    if (plan.kind == "git") {
        plan.canonical = project.repo;
        plan.repo = folder_repo_path(world, project.name, plan.id);
        plan.empty_hooks = folder_empty_hooks_path(world, project.name);
    }
    return plan;
}

std::expected<FolderCreateStarted, IoError> folder_create_start(LifecycleWorld &world,
                                                                const FolderCreatePlan &plan) {
    FolderRecord record;
    record.id = plan.id;
    record.project = plan.project;
    record.owner_uid = plan.owner_uid;
    record.owner_gid = plan.owner_gid;
    record.kind = plan.kind;
    record.store = plan.store;
    record.parent = plan.parent;
    record.path_in_container = plan.path_in_container;
    record.mount = plan.mount;
    record.max_upper_bytes = static_cast<std::int64_t>(plan.max_upper_bytes);
    record.trash_max_bytes = static_cast<std::int64_t>(plan.trash_max_bytes);
    record.created = utc_now();
    record.build_dirs = plan.build_dirs;
    record.ignored_work = plan.ignored_work;
    // Go's record at journal time has a nil Lowers slice; encoding/json
    // writes null, not an empty array.
    record.lowers_null = true;
    record.views = plan.views;
    record.view = plan.view;
    if (plan.kind == "git") {
        FolderGit git;
        git.repo = plan.repo;
        git.empty_hooks = plan.empty_hooks;
        git.canonical = plan.canonical;
        git.repo_parent = join_path(plan.folders_dir, plan.id + ".repo");
        git.repo_mount = join_path(git.repo_parent, plan.id + ".git");
        record.git = std::move(git);
    }
    // folder.go:696-701: the create journal exists before anything of the
    // folder does.
    if (auto made = ensure_dir(folder_state_dir(world.layout), 0700); !made) {
        return std::unexpected(made.error());
    }
    if (auto wrote = write_folder_create_journal(world.layout, record); !wrote) {
        return std::unexpected(wrote.error());
    }
    WS_KILL_POINT("folder-create-journaled");
    // folder.go:704-710: the store directory.
    const std::string store_parent = std::filesystem::path(record.store).parent_path().string();
    if (auto made = ensure_dir(store_parent, 0700); !made) {
        return std::unexpected(made.error());
    }
    if (::mkdir(record.store.c_str(), 0700) != 0) {
        const int err = errno;
        (void)remove_file(folder_create_path(world.layout, record.id));
        return std::unexpected(fail(err, "folder " + record.id + ": create its store " + record.store +
                                            ": mkdir " + record.store + ": " + go_errno_text(err)));
    }
    // folder.go:711-716: dial the snapshotter; a failure removes the store and
    // the journal before returning the dial error.
    auto store = RecoveryStore::open(world);
    if (!store) {
        (void)remove_tree(record.store);
        (void)remove_file(folder_create_path(world.layout, record.id));
        return std::unexpected(store.error());
    }
    FolderCreateStarted started;
    started.record = std::move(record);
    started.store = std::move(*store);
    return started;
}

std::expected<void, IoError> folder_create_overlay(LifecycleWorld &world, FolderRecord &record,
                                                    std::string_view base) {
    auto fail_with_undo = [&](IoError error) -> std::expected<void, IoError> {
        if (auto undone = undo_create(world, record); !undone) {
            IoError combined = fail(error.errno_value, error.to_string() + "; undoing the create: " +
                                                             undone.error().to_string() +
                                                             " (the next recovery pass retries)");
            combined.classification = error.classification;
            return std::unexpected(std::move(combined));
        }
        return std::unexpected(std::move(error));
    };
    if (!base.empty()) {
        IoError refused =
            fail(EINVAL, "folder: project " + record.project +
                             " is an overlay base: its folders pin the base's current version, and --base names a "
                             "commit, which it has none of");
        refused.classification = IoError::Classification::Usage;
        return fail_with_undo(std::move(refused));
    }
    auto gen = pin_overlay_folder(world, base, record.path_in_container, record);
    if (!gen) {
        return fail_with_undo(gen.error());
    }
    record.lowers_null = false;
    WS_KILL_POINT("folder-create-view");
    auto job = run_folder_job(world, record, *record.pending);
    if (!job) {
        return fail_with_undo(job.error());
    }
    auto report = json::parse(*job);
    if (!report || !report->is_object()) {
        const std::string why = report ? "not an object" : report.error();
        return fail_with_undo(fail(EIO, "folder " + record.id + ": the prepare job printed no report: " + why +
                                           ": \"" + *job + "\""));
    }
    record.pending.reset();
    if (auto saved = save_folder(world.layout, record); !saved) {
        return fail_with_undo(saved.error());
    }
    WS_KILL_POINT("folder-create-prepared");
    if (auto mounted = start_folder_mount_units(world, record); !mounted) {
        return fail_with_undo(mounted.error());
    }
    WS_KILL_POINT("folder-create-mounted");
    if (auto cleared = remove_folder_create_journal(world.layout, record.id); !cleared) {
        return fail_with_undo(cleared.error());
    }
    return {};
}

std::expected<std::string, IoError> folder_create_git(LifecycleWorld &world, FolderRecord &record,
                                                       const ProjectRecord &project, std::string_view base,
                                                       int objects_fd) {
    auto fail_with_undo = [&](IoError error) -> std::expected<std::string, IoError> {
        if (auto undone = undo_create(world, record); !undone) {
            IoError combined = fail(error.errno_value, error.to_string() + "; undoing the create: " +
                                                             undone.error().to_string() +
                                                             " (the next recovery pass retries)");
            combined.classification = error.classification;
            return std::unexpected(std::move(combined));
        }
        return std::unexpected(std::move(error));
    };
    if (!record.git) {
        return fail_with_undo(fail(EINVAL, "folder_lifecycle: git create needs a git record"));
    }
    std::string resolved_base(base);
    std::string repo = project.repo;
    if (resolved_base.empty()) {
        auto published = git_output_go(project.repo,
                                       {"rev-parse", "--verify", "refs/heads/published^{commit}"}, true);
        if (!published) {
            return fail_with_undo(fail(published.error().errno_value,
                                       "folder: project " + project.name + " has no published line: " +
                                           published.error().to_string()));
        }
        resolved_base = *published;
    } else if (objects_fd >= 0) {
        record.git->sent_objects = join_path(record.store, "sent.git");
        auto stream = read_stream_fd(objects_fd);
        if (!stream) {
            return fail_with_undo(stream.error());
        }
        if (auto init = init_borrowing(record.git->sent_objects, join_path(project.repo, "objects")); !init) {
            return fail_with_undo(init.error());
        }
        if (auto received = receive_objects(record.git->sent_objects, *stream); !received) {
            return fail_with_undo(received.error());
        }
        repo = record.git->sent_objects;
    }
    if (auto checked = git_output_go(repo, {"cat-file", "-e", resolved_base + "^{commit}"}, true); !checked) {
        IoError refused = fail(EINVAL, "folder: base " + resolved_base +
                                           " is not a commit the service has (send it with --base from your repository)");
        refused.classification = IoError::Classification::Usage;
        return fail_with_undo(std::move(refused));
    }
    if (world.snaps == nullptr) {
        return fail_with_undo(fail(EINVAL, "folder_lifecycle: git create needs a snapshot store"));
    }
    auto records = pinned_records(*world.snaps);
    if (!records) {
        return fail_with_undo(records.error());
    }
    record.git->base = resolved_base;
    auto generation = nearest_generation(project, repo, resolved_base, *records);
    if (!generation) {
        return fail_with_undo(generation.error());
    }
    record.generation = generation->first;
    record.git->gen_commit = generation->second;
    if (auto chained = chain_lowers(world, record.generation, record.view, record.lowers); !chained) {
        return fail_with_undo(chained.error());
    }
    record.lowers_null = false;
    WS_KILL_POINT("folder-create-view");
    record.git->head = record.git->gen_commit;
    record.pending = FolderPending{"prepare", {}, resolved_base, {}, {}};
    if (auto saved = save_folder(world.layout, record); !saved) {
        return fail_with_undo(saved.error());
    }
    auto job = run_folder_job(world, record, *record.pending);
    if (!job) {
        return fail_with_undo(job.error());
    }
    auto report = json::parse(*job);
    if (!report || !report->is_object()) {
        const std::string why = report ? "not an object" : report.error();
        return fail_with_undo(fail(EIO, "folder " + record.id + ": the prepare job printed no report: " + why +
                                           ": \"" + *job + "\""));
    }
    if (record.git->gen_commit != resolved_base) {
        record.git->head = resolved_base;
        record.git->materialized.clear();
        for (const char *key : {"written", "deleted"}) {
            const json::Value *value = report->field(key);
            if (value == nullptr || !value->is_array()) continue;
            for (const json::Value &item : value->array()) {
                if (item.kind() == json::Value::Kind::String) {
                    record.git->materialized.push_back(item.str());
                }
            }
        }
    }
    record.pending.reset();
    if (auto saved = save_folder(world.layout, record); !saved) {
        return fail_with_undo(saved.error());
    }
    WS_KILL_POINT("folder-create-prepared");
    if (auto mounted = start_folder_mount_units(world, record); !mounted) {
        return fail_with_undo(mounted.error());
    }
    WS_KILL_POINT("folder-create-mounted");
    if (auto cleared = remove_folder_create_journal(world.layout, record.id); !cleared) {
        return fail_with_undo(cleared.error());
    }
    return resolved_base;
}

std::expected<FolderCreateResult, IoError> folder_create(LifecycleWorld &world, const FolderCreateSpec &spec) {
    if (spec.path_in_container.empty()) {
        return std::unexpected(fail(EINVAL, "project " + spec.project +
                                               " declares no path: a folder stands on its source snapshots"));
    }
    if (world.check_linger) {
        if (auto lingered = check_linger(); !lingered) {
            return std::unexpected(lingered.error());
        }
    }
    std::string id = spec.id;
    if (id.empty()) {
        auto token = random_hex(4);
        if (!token) {
            return std::unexpected(token.error());
        }
        id = spec.project + "-" + *token;
    }
    if (!folder_id_ok(id)) {
        return std::unexpected(fail(EINVAL, "folder id \"" + id + "\" must match " + std::string(kFolderIdPattern)));
    }
    if (spec.kind != "overlay" && spec.kind != "git") {
        return std::unexpected(fail(EINVAL, "folder_lifecycle: kind " + spec.kind + " is neither overlay nor git"));
    }
    auto held = lock_folder(world.layout, id, world.lock_timeout);
    if (!held) {
        return std::unexpected(held.error());
    }
    if (exists_stat(folder_record_file(world.layout, id))) {
        return std::unexpected(fail(EEXIST, "folder " + id + " exists"));
    }
    FolderRecord record;
    record.id = id;
    record.project = spec.project;
    record.owner_uid = spec.owner_uid;
    record.owner_gid = spec.owner_gid < 0 ? spec.owner_uid : spec.owner_gid;
    record.kind = spec.kind;
    record.store = join_path(join_path(world.layout.root, "folders"), id);
    record.parent = join_path(folder_folders_dir(world), id);
    record.path_in_container = spec.path_in_container;
    record.mount = join_path(record.parent, folder_path_base(spec.path_in_container));
    record.max_upper_bytes = spec.max_upper_bytes;
    record.trash_max_bytes = spec.trash_max_bytes;
    record.created = spec.created.empty() ? utc_now() : spec.created;
    record.build_dirs = spec.build_dirs;
    record.ignored_work = spec.ignored_work;
    record.views = 1;
    record.view = "folder-" + id + "-1";
    if (spec.kind == "git") {
        FolderGit git;
        git.repo = spec.repo;
        git.empty_hooks = spec.empty_hooks;
        git.canonical = spec.canonical;
        git.repo_parent = join_path(folder_folders_dir(world), id + ".repo");
        git.repo_mount = join_path(git.repo_parent, id + ".git");
        git.base = spec.base;
        git.gen_commit = spec.gen_commit;
        record.git = std::move(git);
    }
    if (auto wrote = write_folder_create_journal(world.layout, record); !wrote) {
        return std::unexpected(wrote.error());
    }
    WS_KILL_POINT("folder-create-journaled");
    const std::string store_parent = std::filesystem::path(record.store).parent_path().string();
    if (auto made = ensure_dir(store_parent, 0700); !made) {
        (void)remove_folder_create_journal(world.layout, id);
        return std::unexpected(made.error());
    }
    if (auto made = mkdir_mode(record.store, 0700, false); !made) {
        (void)remove_folder_create_journal(world.layout, id);
        return std::unexpected(fail(made.error().errno_value, "folder " + id + ": create its store " + record.store + ": " +
                                                               made.error().to_string()));
    }
    bool created = false;
    auto undo_on_error = [&](IoError error) -> std::unexpected<IoError> {
        if (!created) {
            if (auto undone = undo_create(world, record); !undone) {
                error = fail(error.errno_value, error.to_string() + "; undoing the create: " + undone.error().to_string() +
                                                   " (the next recovery pass retries)");
            }
        }
        return std::unexpected(error);
    };
    std::string base = spec.base;
    if (spec.kind == "overlay") {
        // pinOverlayFolder: the version is the base's current one, read under
        // the base's up lock; spec.generation is not read for an overlay base.
        // The journal and the record are saved there, under that lock.
        auto pinned = pin_overlay_folder(world, base, spec.path_in_container, record);
        if (!pinned) {
            return undo_on_error(pinned.error());
        }
    } else {
        if (base.empty()) {
            auto published = published_commit(spec.canonical);
            if (!published) {
                return undo_on_error(fail(published.error().errno_value, "folder: project " + spec.project +
                                                                             " has no published line: " +
                                                                             published.error().to_string()));
            }
            base = *published;
        }
        if (spec.gen_commit.empty() || spec.generation.empty()) {
            return undo_on_error(fail(EINVAL, "folder_lifecycle: git create needs gen_commit and generation"));
        }
        if (record.git->repo.empty() || record.git->empty_hooks.empty()) {
            return undo_on_error(fail(EINVAL, "folder_lifecycle: git create needs repo and empty_hooks"));
        }
        record.git->base = base;
        record.generation = spec.generation;
        if (auto chained = chain_lowers(world, spec.generation, record.view, record.lowers); !chained) {
            return undo_on_error(chained.error());
        }
        WS_KILL_POINT("folder-create-view");
        record.git->head = spec.gen_commit;
        record.pending = FolderPending{"prepare", {}, base, {}, {}};
        if (auto saved = save_folder(world.layout, record); !saved) {
            return undo_on_error(saved.error());
        }
    }
    if (spec.kind == "overlay") {
        WS_KILL_POINT("folder-create-view");
    }
    if (auto prepared = prepare_dirs(record); !prepared) {
        return undo_on_error(prepared.error());
    }
    if (spec.kind == "git") {
        if (auto built = build_folder_repo(record, spec.gen_commit); !built) {
            return undo_on_error(built.error());
        }
        if (spec.gen_commit != base) {
            auto ran = run_rechain(record, world.fuse_bin, "materialize", join_path(spec.canonical, "objects"),
                                   record.lowers, record.lowers, base);
            if (!ran) {
                return undo_on_error(ran.error());
            }
            (void)remove_tree(join_path(record.store, "rechain-plan"));
        }
    }
    record.pending.reset();
    if (auto saved = save_folder(world.layout, record); !saved) {
        return undo_on_error(saved.error());
    }
    WS_KILL_POINT("folder-create-prepared");
    if (world.fuse_bin.empty()) {
        return undo_on_error(fail(EINVAL, "folder_lifecycle: fuse binary is empty"));
    }
    auto mounted = start_folder_mount(world.fuse_bin, mount_request_of(record));
    if (!mounted) {
        return undo_on_error(mounted.error());
    }
    WS_KILL_POINT("folder-create-mounted");
    if (auto cleared = remove_folder_create_journal(world.layout, id); !cleared) {
        (void)stop_folder_mount(*mounted);
        return undo_on_error(cleared.error());
    }
    created = true;
    FolderCreateResult result;
    result.record = std::move(record);
    if (spec.as_json) {
        result.printed = folder_record_compact_json(result.record) + "\n";
    }
    (void)held;
    return result;
}

namespace {

std::string lease_holder(const FolderLease &lease) {
    return "pid " + std::to_string(lease.pid) + " (uid " + std::to_string(lease.uid) + ", label \"" + lease.label +
           "\", leased " + lease.at + ")";
}

bool lease_is_live(const FolderLease &lease, double idle_seconds) {
    auto start = proc_start(static_cast<pid_t>(lease.pid));
    if (!start || *start != static_cast<std::uint64_t>(lease.start)) {
        return false;
    }
    if (idle_seconds > 0 && lease.renewed > 0) {
        const auto renewed = std::chrono::system_clock::time_point(std::chrono::nanoseconds(lease.renewed));
        const auto since = std::chrono::system_clock::now() - renewed;
        if (since > std::chrono::duration<double>(idle_seconds)) {
            return false;
        }
    }
    return true;
}

} // namespace

std::expected<std::string, IoError> folder_release(LifecycleWorld &world, int uid, std::string_view id) {
    auto held = lock_folder(world.layout, id, world.lock_timeout);
    if (!held) {
        return std::unexpected(held.error());
    }
    auto record = load_folder(world.layout, id);
    if (!record) {
        return std::unexpected(record.error());
    }
    if (uid != static_cast<int>(::geteuid()) && uid != static_cast<int>(record->owner_uid)) {
        IoError refused = fail(EPERM, "folder " + record->id + " belongs to uid " +
                                          std::to_string(record->owner_uid) + ", not to the caller (uid " +
                                          std::to_string(uid) + ")");
        refused.classification = IoError::Classification::Usage;
        return std::unexpected(refused);
    }
    if (record->lease && lease_is_live(*record->lease, world.lease_idle_seconds)) {
        IoError leased = fail(
            EBUSY, "folder release " + std::string(id) + " refused: it is leased by " + lease_holder(*record->lease) +
                       "; the holder releases it, or the lease frees when the holder exits or stops renewing");
        leased.classification = IoError::Classification::Usage;
        return std::unexpected(leased);
    }
    if (auto stopped = stop_folder_daemon(*record); !stopped) {
        return std::unexpected(stopped.error());
    }
    const bool has_repo = record->git && !record->git->repo.empty();
    std::string shadow;
    if (!record->lost && has_repo && folder_lost_reason(*record).empty()) {
        if (!world.take_shadow) {
            auto remounted = start_folder_mount(world.fuse_bin, mount_request_of(*record));
            std::string text = "folder release " + std::string(id) +
                               " refused: its shadow could not be taken, so its upper stays: no shadow taker";
            if (!remounted) {
                text += "; and the folder could not be mounted again: " + remounted.error().to_string();
            }
            return std::unexpected(fail(EAGAIN, text));
        }
        auto took = world.take_shadow(*record);
        if (!took) {
            auto remounted = start_folder_mount(world.fuse_bin, mount_request_of(*record));
            std::string text = "folder release " + std::string(id) +
                               " refused: its shadow could not be taken, so its upper stays: " + took.error().to_string();
            if (!remounted) {
                text += "; and the folder could not be mounted again: " + remounted.error().to_string();
            }
            return std::unexpected(fail(took.error().errno_value, text));
        }
        if (record->git && record->git->shadow) {
            shadow = record->git->shadow->commit;
        }
    }
    if (auto removed = finish_remove(world, *record); !removed) {
        return std::unexpected(removed.error());
    }
    folder_info_record(world, "folder released",
                       {{"folder", std::string(id)},
                        {"project", record->project},
                        {"owner_uid", std::to_string(record->owner_uid)},
                        {"shadow", shadow}});
    return "released " + std::string(id) + "\n";
}

std::string live_lease_holder(const LifecycleWorld &world, const FolderRecord &record) {
    if (!record.lease || !lease_is_live(*record.lease, world.lease_idle_seconds)) {
        return {};
    }
    return lease_holder(*record.lease);
}

} // namespace ws

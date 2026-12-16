// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/git_source.hpp"

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <thread>
#include <utility>

#include "core/cancel_context.hpp"
#include "core/killpoint.hpp"
#include "core/lock.hpp"
#include "core/modules.hpp"
#include "core/path_util.hpp"
#include "core/sysx.hpp"
#include "sys/io.hpp"
#include "sys/process.hpp"
#include "sys/stdfs.hpp"
#include "util.hpp"

namespace ws {

std::string trim_space(std::string_view text);

namespace {

std::mutex g_argv_mu;
bool g_argv_on = false;
std::vector<GitArgv> g_argv;

int quarantine_nonce() {
    static int counter = 0;
    return counter++;
}

bool is_hex_oid(std::string_view s, bool tip) {
    const auto hex = [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    };
    if (tip) {
        if (s.size() != 40 && s.size() != 64) {
            return false;
        }
    } else if (s.size() < 40 || s.size() > 64) {
        return false;
    }
    return std::all_of(s.begin(), s.end(), hex);
}

std::string exit_text(int code) {
    if (code < 0) {
        return "signal: killed";
    }
    return "exit status " + std::to_string(code);
}

std::string trim_right_nl(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
        s.pop_back();
    }
    return s;
}

std::string join_args(const std::vector<std::string> &args) {
    std::string out;
    for (const std::string &a : args) {
        if (!out.empty()) {
            out.push_back(' ');
        }
        out += a;
    }
    return out;
}

struct GitResult {
    int code = 0;
    std::string out;
    std::string err;
};

// sessionCommand("git", args...): argv is git plus ARGS, in that order.
// ENV is added on top of the inherited environment, as Command.Env append does
// for index-pack. Stdin is STREAM; the write end is closed after it, so
// index-pack sees EOF.
GitResult git_run(const std::vector<std::string> &args, std::string_view stream,
                  const std::vector<std::pair<std::string, std::string>> &env, bool merge_stderr = false,
                  const CancelContext *ctx = nullptr) {
    if (ctx != nullptr && ctx->done()) {
        GitResult cancelled;
        cancelled.code = -1;
        cancelled.err = ctx->error();
        return cancelled;
    }
    {
        std::lock_guard<std::mutex> lock(g_argv_mu);
        if (g_argv_on) {
            GitArgv recorded;
            recorded.argv.push_back("git");
            recorded.argv.insert(recorded.argv.end(), args.begin(), args.end());
            recorded.env = env;
            g_argv.push_back(std::move(recorded));
        }
    }
    static std::once_flag sigpipe_once;
    std::call_once(sigpipe_once, [] { ovl::sys::ignore_sigpipe(); });

    // R13: a git child is its own session, as Go's sessionCommand Setsid does.
    // spawn_piped does not call setsid; the fork is not edited (R9).
    auto spawned = sysx::spawn_piped_session("git", args, env, "", merge_stderr);
    if (!spawned) {
        GitResult failed;
        failed.code = 127;
        failed.err = "spawn git: " + ovl::io_error_display(spawned.error());
        return failed;
    }
    ovl::sys::Spawned child = std::move(*spawned);

    std::string out;
    std::string err;
    int out_errno = 0;
    int err_errno = 0;
    std::thread out_reader([&] {
        auto got = ovl::sys::stdfs::read_to_end(child.stdout_read);
        if (!got) {
            out_errno = got.error();
            return;
        }
        out.assign(reinterpret_cast<const char *>(got->data()), got->size());
    });
    std::thread err_reader;
    if (!merge_stderr) {
        err_reader = std::thread([&] {
            auto got = ovl::sys::stdfs::read_to_end(child.stderr_read);
            if (!got) {
                err_errno = got.error();
                return;
            }
            err.assign(reinterpret_cast<const char *>(got->data()), got->size());
        });
    }

    if (!stream.empty()) {
        auto wrote = ovl::sys::stdfs::write_all(child.stdin_write, stream);
        if (!wrote && wrote.error() != EPIPE) {
            err += "write git stdin: " + ovl::io_error_display(wrote.error());
        }
    }
    child.stdin_write.reset();
    std::atomic<bool> git_finished{false};
    std::thread cancel_watcher;
    if (ctx != nullptr) {
        const auto child_pid = child.pid;
        cancel_watcher = std::thread([&, child_pid] {
            while (!git_finished.load()) {
                if (ctx->done()) {
                    ::kill(-child_pid, SIGKILL);
                    ::kill(child_pid, SIGKILL);
                    return;
                }
                ::poll(nullptr, 0, 20);
            }
        });
    }
    out_reader.join();
    if (err_reader.joinable()) {
        err_reader.join();
    }
    (void)out_errno;
    (void)err_errno;

    auto waited = ovl::sys::wait(child.pid);
    git_finished.store(true);
    if (cancel_watcher.joinable()) {
        cancel_watcher.join();
    }
    GitResult result;
    result.out = std::move(out);
    result.err = std::move(err);
    if (!waited) {
        result.code = 127;
        result.err += "wait git: " + ovl::io_error_display(waited.error());
        return result;
    }
    result.code = *waited;
    return result;
}

std::expected<std::string, IoError> git_in(const std::string &dir, const std::vector<std::string> &args,
                                           const CancelContext *ctx = nullptr) {
    std::vector<std::string> full;
    full.push_back("-C");
    full.push_back(dir);
    full.insert(full.end(), args.begin(), args.end());
    GitResult ran = git_run(full, {}, {}, false, ctx);
    if (ctx != nullptr && ctx->done()) {
        return std::unexpected(IoError{EINTR, ctx->error()});
    }
    if (ran.code != 0) {
        return std::unexpected(IoError{
            EIO, "git -C " + dir + " " + join_args(args) + ": " + exit_text(ran.code) + ": " +
                     trim_space(ran.err)});
    }
    return trim_right_nl(std::move(ran.out));
}

std::expected<void, IoError> git_ok(const std::vector<std::string> &args, std::string_view stream,
                                    const std::vector<std::pair<std::string, std::string>> &env,
                                    const std::string &prefix) {
    GitResult ran = git_run(args, stream, env);
    if (ran.code != 0) {
        return std::unexpected(
            IoError{EIO, prefix + join_args(args) + ": " + exit_text(ran.code) + ": " + trim_space(ran.err)});
    }
    return {};
}

void remove_all(const std::string &path) {
    auto st = ovl::sys::stdfs::symlink_metadata(path);
    if (!st) {
        return;
    }
    if (S_ISDIR(st->st_mode)) {
        (void)ovl::sys::stdfs::remove_dir_all(path);
        return;
    }
    (void)ovl::sys::stdfs::remove_file(path);
}

std::string parent_dir(const std::string &path) {
    const auto slash = path.rfind('/');
    if (slash == std::string::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return path.substr(0, slash);
}

std::expected<void, IoError> import_modules(const GitSourceProject &project, const std::string *modules,
                                            std::string_view tip, const std::string &repo) {
    // importGitSourceModules: a project file with no build path does not
    // require submodule commits, and does not read the stream.
    if (project.path.empty()) {
        return {};
    }
    auto imported = import_modules_in(project, modules, tip, repo);
    if (!imported) {
        return std::unexpected(IoError{
            imported.error().errno_value,
            "up: " + imported.error().to_string() + " (up --source from a checkout that has it)"});
    }
    return {};
}

} // namespace

void git_argv_record(bool on) {
    std::lock_guard<std::mutex> lock(g_argv_mu);
    g_argv_on = on;
}

void git_argv_clear() {
    std::lock_guard<std::mutex> lock(g_argv_mu);
    g_argv.clear();
}

std::vector<GitArgv> git_argv_log() {
    std::lock_guard<std::mutex> lock(g_argv_mu);
    return g_argv;
}

std::expected<ovl::sys::UniqueFd, IoError>
project_flock(const std::string &state, const std::string &file_name, std::chrono::milliseconds timeout,
              std::string_view what) {
    const std::string dir = state + "/locks";
    if (auto made = ovl::sys::stdfs::create_dir_all(dir); !made) {
        return std::unexpected(IoError{made.error(), "open " + std::string(what) + " lock: " +
                                                         ovl::io_error_display(made.error())});
    }
    const std::string path = dir + "/" + file_name;
    return lock_verified(path, LockMode::Exclusive, timeout, what);
}

std::expected<void, IoError> fsync_ref(const std::string &repo, std::string_view ref) {
    const std::string path = repo + "/" + std::string(ref);
    const std::string dir = parent_dir(path);
    for (const std::string &p : {path, dir}) {
        if (p == path && !ovl::sys::stdfs::path_exists(p)) {
            continue;
        }
        auto synced = ovl::sys::sync_dir(p);
        if (!synced) {
            return std::unexpected(
                IoError{synced.error().err, "fsync " + p + ": " + synced.error().to_string()});
        }
    }
    return {};
}

std::expected<void, IoError> receive_objects(const std::string &repo, std::string_view stream) {
    const std::string store = repo + "/objects";
    std::string quarantine;
    for (int n = 0; n < 100; ++n) {
        quarantine = store + "/incoming-" + std::to_string(ovl::sys::geteuid()) + "-" +
                     std::to_string(quarantine_nonce());
        auto made = ovl::sys::stdfs::create_dir(quarantine);
        if (made) {
            break;
        }
        if (made.error() != EEXIST) {
            return std::unexpected(IoError{
                made.error(), "receive objects: create quarantine in " + store + ": " +
                                  ovl::io_error_display(made.error())});
        }
        quarantine.clear();
    }
    if (quarantine.empty()) {
        return std::unexpected(IoError{EEXIST, "receive objects: create quarantine in " + store + ": exists"});
    }
    struct Quarantine {
        std::string path;
        ~Quarantine() { remove_all(path); }
    } hold{quarantine};

    if (auto made = ovl::sys::stdfs::create_dir_all(quarantine + "/pack"); !made) {
        return std::unexpected(IoError{made.error()});
    }
    const std::vector<std::pair<std::string, std::string>> env = {
        {"GIT_OBJECT_DIRECTORY", quarantine},
        {"GIT_ALTERNATE_OBJECT_DIRECTORIES", store},
    };
    GitResult indexed = git_run({"-C", repo, "index-pack", "--stdin", "--fix-thin", "--strict"}, stream, env);
    if (indexed.code != 0) {
        IoError error{EIO, "receive objects into " + repo + ": " + exit_text(indexed.code) + ": " +
                               trim_space(indexed.err)};
        // Go wraps the *exec.ExitError with %w (project.go:927), so main.go
        // exitCode returns index-pack's positive status.
        if (indexed.code > 0) error.exit_code = indexed.code;
        return std::unexpected(std::move(error));
    }

    auto entries = ovl::sys::stdfs::read_dir(quarantine + "/pack");
    if (!entries) {
        return std::unexpected(IoError{entries.error()});
    }
    std::vector<std::string> packs;
    for (const auto &entry : *entries) {
        packs.push_back(entry.path);
    }
    // Go sorts by fmt.Sprint(strings.HasSuffix(name, ".idx"), name), so every
    // non-index moves before every index, and names are lexicographic inside
    // that. git uses a pack once its index exists, so the .idx is last.
    std::sort(packs.begin(), packs.end(), [](const std::string &a, const std::string &b) {
        const bool a_idx = a.size() >= 4 && a.compare(a.size() - 4, 4, ".idx") == 0;
        const bool b_idx = b.size() >= 4 && b.compare(b.size() - 4, 4, ".idx") == 0;
        if (a_idx != b_idx) {
            return !a_idx && b_idx;
        }
        return a < b;
    });
    for (const std::string &file : packs) {
        const auto slash = file.rfind('/');
        const std::string base = slash == std::string::npos ? file : file.substr(slash + 1);
        const std::string dest = store + "/pack/" + base;
        if (auto moved = ovl::sys::stdfs::rename(file, dest); !moved) {
            return std::unexpected(IoError{
                moved.error(), "receive objects: move " + file + " into " + store + ": " +
                                   ovl::io_error_display(moved.error())});
        }
    }
    return {};
}

std::expected<void, IoError>
create_git_source_repository(const GitSourceProject &project, std::string_view objects,
                             const std::string *modules, std::string_view tip) {
    if (!is_hex_oid(tip, true)) {
        return std::unexpected(IoError{EINVAL, "up: -tip " + go_quote(tip) + " is not a full commit id"});
    }
    const std::string staging = project.repo + ".new";
    remove_all(staging);
    const std::vector<std::vector<std::string>> setup = {
        {"init", "-q", "--bare", staging},
        {"-C", staging, "config", "core.sharedRepository", "0640"},
        {"-C", staging, "config", "core.fsync", std::string(kGitFsync)},
        {"-C", staging, "symbolic-ref", "HEAD", std::string(kPublishedRef)},
    };
    for (const auto &args : setup) {
        if (auto ran = git_ok(args, {}, {}, "up: git "); !ran) {
            return ran;
        }
    }
    if (auto received = receive_objects(staging, objects); !received) {
        return received;
    }
    if (auto imported = import_modules(project, modules, tip, staging); !imported) {
        return imported;
    }
    GitResult published = git_run(
        {"-C", staging, "update-ref", std::string(kPublishedRef), std::string(tip), ""}, {}, {});
    if (published.code != 0) {
        return std::unexpected(IoError{
            EIO, "up: publish the first commit " + std::string(tip) + ": " + exit_text(published.code) + ": " +
                     trim_space(published.out + published.err)});
    }
    if (auto synced = fsync_ref(staging, kPublishedRef); !synced) {
        return std::unexpected(IoError{synced.error().errno_value, "up: publish the first commit " +
                                                                       std::string(tip) + ": " +
                                                                       synced.error().to_string()});
    }
    // After the ref is durable in the staging repository, before that
    // repository is renamed onto the name a reader can open.
    WS_KILL_POINT("canonical-staged");
    if (auto renamed = ovl::sys::stdfs::rename(staging, project.repo); !renamed) {
        return std::unexpected(IoError{renamed.error()});
    }
    // The rename, recorded in the projects directory (fsyncRef(dir, base)).
    const std::string projects_dir = parent_dir(project.repo);
    const std::string repo_base = project.repo.substr(projects_dir == "/" ? 1 : projects_dir.size() + 1);
    return fsync_ref(projects_dir, repo_base);
}

std::expected<bool, IoError>
fast_forward_git_source(const GitSourceProject &project, std::string_view objects, const std::string *modules,
                        std::string_view tip) {
    if (!is_hex_oid(tip, true)) {
        return std::unexpected(IoError{EINVAL, "up: -tip " + go_quote(tip) + " is not a full commit id"});
    }
    auto old = git_in(project.repo, {"rev-parse", "--verify", std::string(kPublishedRef)});
    if (!old) {
        return std::unexpected(IoError{old.error().errno_value, "up: read the published line of " + project.name +
                                                                   ": " + old.error().to_string()});
    }
    const std::string published = trim_space(*old);
    if (published == tip) {
        if (auto imported = import_modules(project, modules, tip, project.repo); !imported) {
            return std::unexpected(imported.error());
        }
        return false;
    }
    if (auto received = receive_objects(project.repo, objects); !received) {
        return std::unexpected(received.error());
    }
    GitResult ancestor = git_run({"-C", project.repo, "merge-base", "--is-ancestor", published, std::string(tip)}, {}, {});
    if (ancestor.code != 0) {
        return std::unexpected(IoError{
            EINVAL, "up: --source HEAD " + std::string(tip) + " does not descend from the published " + published +
                        " of project " + project.name + "; only a fast-forward is accepted"});
    }
    if (auto imported = import_modules(project, modules, tip, project.repo); !imported) {
        return std::unexpected(imported.error());
    }
    auto state = project_flock(project.state, "project-" + project.name + ".lock", project.lock_timeout,
                               "project " + project.name + " state");
    if (!state) {
        return std::unexpected(state.error());
    }
    GitResult moved = git_run(
        {"-C", project.repo, "update-ref", std::string(kPublishedRef), std::string(tip), published}, {}, {});
    if (moved.code != 0) {
        return std::unexpected(IoError{
            EIO, "up: move the published line of " + project.name + " from " + published + " to " + std::string(tip) +
                     ": " + exit_text(moved.code) + ": " + trim_space(moved.out + moved.err)});
    }
    if (auto synced = fsync_ref(project.repo, kPublishedRef); !synced) {
        return std::unexpected(IoError{synced.error().errno_value, "up: move the published line of " + project.name +
                                                                       " to " + std::string(tip) + ": " +
                                                                       synced.error().to_string()});
    }
    if (project.info) {
        project.info("published line advanced", {Attr::str("project", project.name), Attr::str("from", published),
                                                 Attr::str("to", std::string(tip))});
    }
    return true;
}

GitCaptured git_capture(const std::vector<std::string> &args, std::string_view stream,
                        const std::vector<std::pair<std::string, std::string>> &env, bool merge_stderr,
                        const CancelContext *ctx) {
    GitResult ran = git_run(args, stream, env, merge_stderr, ctx);
    return GitCaptured{ran.code, std::move(ran.out), std::move(ran.err)};
}

std::expected<std::string, IoError> git_in_dir(const std::string &dir, const std::vector<std::string> &args,
                                               const CancelContext *ctx) {
    return git_in(dir, args, ctx);
}

std::expected<void, IoError> git_must(const std::vector<std::string> &args) {
    GitResult ran = git_run(args, {}, {});
    if (ran.code != 0) {
        return std::unexpected(IoError{
            EIO, join_args(args) + ": " + exit_text(ran.code) + ": " + trim_space(ran.out + ran.err)});
    }
    return {};
}

void sweep_quarantines(std::string_view projects) {
    if (projects.empty()) {
        return;
    }
    const std::string root(projects);
    std::vector<std::string> repos;
    auto top = ovl::sys::stdfs::read_dir(root);
    if (!top) {
        return;
    }
    std::vector<std::string> module_tops;
    for (const auto &entry : *top) {
        if (!entry.ok() || !S_ISDIR(entry.metadata->st_mode)) {
            continue;
        }
        if (entry.name.size() >= 4 && entry.name.compare(entry.name.size() - 4, 4, ".git") == 0) {
            repos.push_back(entry.path);
        } else if (entry.name.size() >= 8 &&
                   entry.name.compare(entry.name.size() - 8, 8, ".modules") == 0) {
            module_tops.push_back(entry.path);
        }
    }
    const auto walk = [&](auto &&self, const std::string &dir) -> void {
        auto listed = ovl::sys::stdfs::read_dir(dir);
        if (!listed) {
            return;
        }
        for (const auto &entry : *listed) {
            if (!entry.ok() || !S_ISDIR(entry.metadata->st_mode)) {
                continue;
            }
            if (entry.name.size() >= 4 && entry.name.compare(entry.name.size() - 4, 4, ".git") == 0) {
                repos.push_back(entry.path);
                continue;
            }
            self(self, entry.path);
        }
    };
    for (const std::string &dir : module_tops) {
        walk(walk, dir);
    }

    const auto age_of = [](const struct stat &st) {
        const auto mtime = std::chrono::system_clock::from_time_t(st.st_mtime);
        return std::chrono::system_clock::now() - mtime;
    };
    const auto newest_change = [&](const std::string &path) -> std::chrono::seconds {
        auto newest = std::chrono::seconds::max();
        bool failed = false;
        const auto visit = [&](auto &&self, const std::string &at) -> void {
            auto st = ovl::sys::stdfs::symlink_metadata(at);
            if (!st) {
                failed = true;
                return;
            }
            const auto age = std::chrono::duration_cast<std::chrono::seconds>(age_of(*st));
            if (age < newest) {
                newest = age;
            }
            if (!S_ISDIR(st->st_mode)) {
                return;
            }
            auto listed = ovl::sys::stdfs::read_dir(at);
            if (!listed) {
                failed = true;
                return;
            }
            for (const auto &entry : *listed) {
                self(self, entry.path);
            }
        };
        visit(visit, path);
        if (failed) {
            return std::chrono::seconds::zero();
        }
        return newest;
    };

    for (const std::string &repo : repos) {
        const std::string store = repo + "/objects";
        auto objects = ovl::sys::stdfs::read_dir(store);
        if (objects) {
            for (const auto &entry : *objects) {
                if (entry.name.rfind("incoming-", 0) != 0) {
                    continue;
                }
                if (newest_change(entry.path) >= kGitLockAge) {
                    remove_all(entry.path);
                }
            }
        }
        auto packs = ovl::sys::stdfs::read_dir(store + "/pack");
        if (!packs) {
            continue;
        }
        for (const auto &entry : *packs) {
            if (entry.name.size() < 5 || entry.name.compare(entry.name.size() - 5, 5, ".pack") != 0) {
                continue;
            }
            const std::string base = entry.path.substr(0, entry.path.size() - 5);
            if (ovl::sys::stdfs::path_exists(base + ".idx")) {
                continue;
            }
            if (newest_change(entry.path) < kGitLockAge) {
                continue;
            }
            const std::string prefix = entry.name.substr(0, entry.name.size() - 5);
            for (const auto &other : *packs) {
                if (other.path == entry.path) {
                    continue;
                }
                if (other.name.rfind(prefix + ".", 0) == 0) {
                    (void)ovl::sys::stdfs::remove_file(other.path);
                }
            }
            (void)ovl::sys::stdfs::remove_file(entry.path);
        }
    }
}

} // namespace ws

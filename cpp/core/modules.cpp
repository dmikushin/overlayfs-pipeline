// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/modules.hpp"

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <limits>
#include <map>
#include <string>

#include "core/killpoint.hpp"
#include "core/tar_writer.hpp"
#include "sys/stdfs.hpp"
#include "util.hpp"

namespace ws {

namespace {

bool oid_line(std::string_view s) {
    if (s.size() < 40 || s.size() > 64) {
        return false;
    }
    for (char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

std::string go_quote(std::string_view s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '\\' || c == '"') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    out.push_back('"');
    return out;
}

// path.Clean of a slash path. receiveModules rejects an entry whose cleaned
// name is not the name itself, so "a/../b" and "a//b" never become a mirror path.
std::string slash_clean(std::string_view in) {
    std::vector<std::string> parts;
    std::string cur;
    auto flush = [&] {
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
    for (char c : in) {
        if (c == '/') {
            flush();
        } else {
            cur.push_back(c);
        }
    }
    flush();
    // path.Clean("") is ".", not "". A tar entry ".pack" has an empty module
    // path; Clean makes it "." so the bad-entry check rejects it instead of
    // creating projects/<p>.modules/.git.
    if (parts.empty()) {
        if (!in.empty() && in.front() == '/') {
            return "/";
        }
        return ".";
    }
    std::string out;
    if (!in.empty() && in.front() == '/') {
        out.push_back('/');
    }
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i != 0) {
            out.push_back('/');
        }
        out += parts[i];
    }
    return out;
}

struct TarEntry {
    std::string name;
    std::map<std::string, std::string> pax;
    std::string body;
};

// archive/tar as Go's tar.Writer emits it: a typeflag 'x' pax header, then the
// file header. Measured against archive/tar on this host (PaxHeaders.0/<name>,
// ustar, checksum field counted as spaces).
class TarReader {
public:
    explicit TarReader(std::string_view bytes) : bytes_(bytes) {}

    std::expected<std::optional<TarEntry>, IoError> next() {
        std::map<std::string, std::string> pending;
        for (;;) {
            auto header = read_block();
            if (!header) {
                return std::unexpected(header.error());
            }
            if (!header->has_value()) {
                return std::optional<TarEntry>{};
            }
            const std::string block = std::move(**header);
            if (zero_block(block)) {
                auto second = read_block();
                if (!second) {
                    return std::unexpected(second.error());
                }
                return std::optional<TarEntry>{};
            }
            const char typeflag = block[156];
            std::uint64_t size = 0;
            if (auto parsed = octal(block.substr(124, 12)); !parsed) {
                return std::unexpected(IoError{EINVAL, "receive submodules: bad tar size"});
            } else {
                size = *parsed;
            }
            std::string name = cstr(block, 0, 100);
            if (block.compare(257, 5, "ustar") == 0) {
                const std::string prefix = cstr(block, 345, 155);
                if (!prefix.empty()) {
                    name = prefix + "/" + name;
                }
            }
            auto body = read_bytes(size);
            if (!body) {
                return std::unexpected(body.error());
            }
            const std::uint64_t pad = (512 - (size % 512)) % 512;
            if (auto skipped = read_bytes(pad); !skipped) {
                return std::unexpected(skipped.error());
            }
            if (typeflag == 'x' || typeflag == 'g') {
                auto records = parse_pax(*body);
                if (!records) {
                    return std::unexpected(records.error());
                }
                for (const auto &kv : *records) {
                    pending[kv.first] = kv.second;
                }
                continue;
            }
            if (typeflag != '0' && typeflag != '\0') {
                return std::unexpected(IoError{EINVAL, "receive submodules: bad entry " + go_quote(name)});
            }
            if (pending.count("path") != 0) {
                name = pending["path"];
            }
            TarEntry entry;
            entry.name = std::move(name);
            entry.pax = std::move(pending);
            entry.body = std::move(*body);
            return std::optional<TarEntry>{std::move(entry)};
        }
    }

private:
    static bool zero_block(const std::string &block) {
        return block.find_first_not_of('\0') == std::string::npos;
    }

    static std::string cstr(const std::string &block, std::size_t at, std::size_t n) {
        const std::string field = block.substr(at, n);
        const auto end = field.find('\0');
        return field.substr(0, end);
    }

    static std::expected<std::uint64_t, IoError> octal(std::string_view field) {
        std::uint64_t value = 0;
        bool any = false;
        for (char c : field) {
            if (c == '\0' || c == ' ') {
                if (any) {
                    break;
                }
                continue;
            }
            if (c < '0' || c > '7') {
                return std::unexpected(IoError{EINVAL, "receive submodules: bad tar octal"});
            }
            any = true;
            value = (value << 3) + static_cast<std::uint64_t>(c - '0');
        }
        return value;
    }

    static std::expected<std::map<std::string, std::string>, IoError> parse_pax(const std::string &body) {
        std::map<std::string, std::string> out;
        std::size_t i = 0;
        while (i < body.size() && body[i] != '\0') {
            std::size_t j = i;
            while (j < body.size() && body[j] >= '0' && body[j] <= '9') {
                ++j;
            }
            if (j == i || j >= body.size() || body[j] != ' ') {
                return std::unexpected(IoError{EINVAL, "receive submodules: bad pax record"});
            }
            // strconv.Atoi, not stoi: a length that does not fit in int is an
            // error ("bad pax length"), not an uncaught exception that aborts
            // the process. Forty nines is the probe that showed the throw.
            std::int64_t len = 0;
            bool overflow = false;
            for (std::size_t k = i; k < j; ++k) {
                const int digit = body[k] - '0';
                if (len > (std::numeric_limits<std::int64_t>::max() - digit) / 10) {
                    overflow = true;
                    break;
                }
                len = len * 10 + digit;
            }
            if (overflow || len <= 0 || static_cast<std::uint64_t>(len) > body.size() - i) {
                return std::unexpected(IoError{EINVAL, "receive submodules: bad pax length"});
            }
            const std::string rec = body.substr(i, static_cast<std::size_t>(len));
            const auto eq = rec.find('=');
            if (eq == std::string::npos || rec.back() != '\n') {
                return std::unexpected(IoError{EINVAL, "receive submodules: bad pax record"});
            }
            out[rec.substr(j - i + 1, eq - (j - i + 1))] = rec.substr(eq + 1, rec.size() - eq - 2);
            i += static_cast<std::size_t>(len);
        }
        return out;
    }

    std::expected<std::optional<std::string>, IoError> read_block() {
        if (at_ >= bytes_.size()) {
            return std::optional<std::string>{};
        }
        if (bytes_.size() - at_ < 512) {
            return std::unexpected(IoError{EINVAL, "receive submodules: truncated tar header"});
        }
        std::string block(bytes_.substr(at_, 512));
        at_ += 512;
        return std::optional<std::string>{std::move(block)};
    }

    std::expected<std::string, IoError> read_bytes(std::uint64_t n) {
        if (bytes_.size() - at_ < n) {
            return std::unexpected(IoError{EINVAL, "receive submodules: truncated tar body"});
        }
        std::string out(bytes_.substr(at_, static_cast<std::size_t>(n)));
        at_ += static_cast<std::size_t>(n);
        return out;
    }

    std::string_view bytes_;
    std::size_t at_ = 0;
};

} // namespace

std::string mirror_path(const GitSourceProject &project, std::string_view mod_path) {
    return project.projects + "/" + project.name + ".modules/" + std::string(mod_path) + ".git";
}

std::expected<std::vector<Gitlink>, IoError> gitlinks(const std::string &dir, std::string_view commit) {
    // gitIn: git -C DIR ls-tree -r -z COMMIT, then config --blob when it succeeds.
    auto listed = git_in_dir(dir, {"ls-tree", "-r", "-z", std::string(commit)});
    if (!listed) {
        return std::unexpected(listed.error());
    }
    std::map<std::string, std::string> names;
    auto config = git_in_dir(dir, {"config", "--blob", std::string(commit) + ":.gitmodules", "--get-regexp",
                                 R"(^submodule\..*\.path$)"});
    if (config) {
        std::string_view rest = *config;
        while (!rest.empty()) {
            const auto nl = rest.find('\n');
            const std::string_view line = rest.substr(0, nl);
            const auto sp = line.find(' ');
            if (sp != std::string_view::npos) {
                const std::string_view key = line.substr(0, sp);
                const std::string_view value = line.substr(sp + 1);
                constexpr std::string_view head = "submodule.";
                constexpr std::string_view tail = ".path";
                std::string name(key);
                if (name.rfind(head, 0) == 0) {
                    name = name.substr(head.size());
                }
                if (name.size() >= tail.size() &&
                    name.compare(name.size() - tail.size(), tail.size(), tail) == 0) {
                    name.resize(name.size() - tail.size());
                }
                names[std::string(value)] = name;
            }
            if (nl == std::string_view::npos) {
                break;
            }
            rest.remove_prefix(nl + 1);
        }
    }
    std::vector<Gitlink> links;
    std::string_view out = *listed;
    while (!out.empty()) {
        const auto nul = out.find('\0');
        const std::string_view entry = out.substr(0, nul);
        const auto tab = entry.find('\t');
        if (tab != std::string_view::npos) {
            const std::string_view meta = entry.substr(0, tab);
            const std::string_view file = entry.substr(tab + 1);
            std::string fields[3];
            int n = 0;
            std::size_t i = 0;
            while (i < meta.size() && n < 3) {
                while (i < meta.size() && meta[i] == ' ') {
                    ++i;
                }
                const std::size_t start = i;
                while (i < meta.size() && meta[i] != ' ') {
                    ++i;
                }
                if (start < i) {
                    fields[n++] = std::string(meta.substr(start, i - start));
                }
            }
            if (n == 3 && fields[0] == "160000") {
                Gitlink link;
                link.path = std::string(file);
                const auto named = names.find(link.path);
                link.name = named == names.end() || named->second.empty() ? link.path : named->second;
                link.commit = fields[2];
                links.push_back(std::move(link));
            }
        }
        if (nul == std::string_view::npos) {
            break;
        }
        out.remove_prefix(nul + 1);
    }
    return links;
}

std::expected<std::string, IoError> module_packs(const std::string &repo_dir, std::string_view commit, std::string_view old) {
    auto git_dir = git_in_dir(repo_dir, {"rev-parse", "--path-format=absolute", "--git-common-dir"});
    if (!git_dir) {
        return std::unexpected(git_dir.error());
    }
    std::vector<TarWriteEntry> entries;
    std::function<std::expected<void, IoError>(const std::string &, std::string_view, std::string_view, std::string_view)> collect;
    collect = [&](const std::string &dir, std::string_view at, std::string_view before_commit,
                  std::string_view prefix) -> std::expected<void, IoError> {
        auto links = gitlinks(dir, at);
        if (!links) return std::unexpected(links.error());
        std::map<std::string, std::string> before;
        if (!before_commit.empty()) {
            if (auto previous = gitlinks(dir, before_commit); previous) {
                for (const Gitlink &link : *previous) before[link.path] = link.commit;
            }
        }
        for (const Gitlink &link : *links) {
            const std::string previous = before[link.path];
            if (!before_commit.empty() && previous == link.commit) continue;
            const std::string module_dir = dir + "/modules/" + link.name;
            if (!ovl::sys::stdfs::path_exists(module_dir)) continue;
            if (!git_in_dir(module_dir, {"cat-file", "-e", link.commit + "^{commit}"})) continue;
            const GitCaptured packed = git_capture({"-C", module_dir, "pack-objects", "--stdout", "--revs", "-q"}, link.commit + "\n");
            if (packed.code != 0) {
                return std::unexpected(IoError{EINVAL, "client: pack submodule " + std::string(prefix) + link.path +
                                                        " at " + link.commit + ": exit status " + std::to_string(packed.code)});
            }
            TarWriteEntry entry;
            entry.name = std::string(prefix) + link.path + ".pack";
            entry.body = packed.out;
            entry.pax["OVERLAY.commit"] = link.commit;
            entries.push_back(std::move(entry));
            if (auto nested = collect(module_dir, link.commit, previous, std::string(prefix) + link.path + "/"); !nested) return nested;
        }
        return {};
    };
    if (auto result = collect(*git_dir, commit, old, ""); !result) return std::unexpected(result.error());
    return tar_write(entries);
}

std::expected<void, IoError> receive_modules(const GitSourceProject &project, std::string_view stream) {
    TarReader reader(stream);
    for (int entries = 0;; ++entries) {
        if (entries > kMaxModuleEntries) {
            return std::unexpected(
                IoError{E2BIG, "receive submodules: more than " + std::to_string(kMaxModuleEntries) + " entries"});
        }
        auto next = reader.next();
        if (!next) {
            return std::unexpected(next.error());
        }
        if (!next->has_value()) {
            return {};
        }
        const TarEntry &header = **next;
        const bool suffix = header.name.size() >= 5 && header.name.compare(header.name.size() - 5, 5, ".pack") == 0;
        const std::string mod_path = suffix ? header.name.substr(0, header.name.size() - 5) : header.name;
        const std::string clean = slash_clean(mod_path);
        const auto commit_it = header.pax.find("OVERLAY.commit");
        const std::string commit = commit_it == header.pax.end() ? std::string() : commit_it->second;
        if (!suffix || clean != mod_path || mod_path.rfind("../", 0) == 0 || mod_path.rfind('/', 0) == 0 ||
            clean == "." || !oid_line(commit)) {
            return std::unexpected(
                IoError{EINVAL, "receive submodules: bad entry " + go_quote(header.name) + " (commit " +
                                    go_quote(commit) + ")"});
        }
        const std::string mirror = mirror_path(project, mod_path);
        if (!ovl::sys::stdfs::path_exists(mirror)) {
            if (auto made = ovl::sys::stdfs::create_dir_all(mirror.substr(0, mirror.rfind('/'))); !made) {
                return std::unexpected(IoError{made.error()});
            }
            const std::vector<std::vector<std::string>> setup = {
                {"init", "-q", "--bare", mirror},
                {"-C", mirror, "config", "core.sharedRepository", "0640"},
                {"-C", mirror, "config", "core.fsync", std::string(kGitFsync)},
                {"-C", mirror, "config", "uploadpack.allowAnySHA1InWant", "true"},
            };
            for (const auto &args : setup) {
                if (auto ran = git_must(args); !ran) {
                    return std::unexpected(IoError{
                        ran.error().errno_value,
                        "receive submodules: git " + ran.error().to_string()});
                }
            }
        }
        if (auto received = receive_objects(mirror, header.body); !received) {
            return std::unexpected(IoError{received.error().errno_value,
                                           "receive submodule " + mod_path + ": " + received.error().to_string()});
        }
        if (auto pinned = git_in_dir(mirror, {"update-ref", "refs/pipeline/" + commit, commit}); !pinned) {
            return std::unexpected(IoError{pinned.error().errno_value,
                                           "receive submodule " + mod_path + ": " + pinned.error().to_string()});
        }
        WS_KILL_POINT("modules-ref-created");
    }
}

std::expected<void, IoError> check_modules(const GitSourceProject &project, const std::string &dir,
                                           std::string_view commit, std::string_view prefix) {
    auto links = gitlinks(dir, commit);
    if (!links) {
        return std::unexpected(links.error());
    }
    for (const Gitlink &link : *links) {
        const std::string mirror = mirror_path(project, std::string(prefix) + link.path);
        auto have = git_in_dir(mirror, {"cat-file", "-e", link.commit + "^{commit}"});
        if (!have) {
            return std::unexpected(IoError{
                ENOENT, "submodule " + std::string(prefix) + link.path + " at " + link.commit +
                            " is not available to the pipeline: the client did not send it (its checkout lacks "
                            "that commit); fetch the submodule and send it again"});
        }
        if (auto nested = check_modules(project, mirror, link.commit, std::string(prefix) + link.path + "/");
            !nested) {
            return nested;
        }
    }
    return {};
}

std::expected<void, IoError> import_modules_in(const GitSourceProject &project, const std::string *modules,
                                               std::string_view commit, const std::string &repo) {
    auto lock = project_flock(project.state, "project-" + project.name + ".modules.lock", project.lock_wait,
                              "project " + project.name + " modules");
    if (!lock) {
        return std::unexpected(lock.error());
    }
    if (modules != nullptr) {
        if (auto received = receive_modules(project, *modules); !received) {
            return received;
        }
    }
    return check_modules(project, repo, commit, "");
}

std::expected<std::string, IoError> spool(const std::string &projects, int fd, std::string_view what,
                                          std::chrono::milliseconds idle) {
    const std::string dir = projects + "/.incoming";
    if (auto made = ovl::sys::stdfs::create_dir_all(dir); !made) {
        return std::unexpected(IoError{made.error()});
    }
    const std::string name = dir + "/" + std::string(what) + "-" + std::to_string(::getpid());
    auto created = ovl::sys::stdfs::open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (!created) {
        return std::unexpected(IoError{created.error()});
    }
    // Anonymous, as Go's spool: the name is gone before the copy, so a kill
    // during the copy leaves no name. A kill between create and this unlink is
    // what sweep_incoming removes.
    (void)ovl::sys::stdfs::remove_file(name);
    std::string out;
    char buf[1 << 20];
    for (;;) {
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int n = 0;
        do {
            n = ::poll(&pfd, 1, static_cast<int>(idle.count()));
        } while (n < 0 && errno == EINTR);
        if (n < 0) {
            return std::unexpected(IoError{errno, "receive " + std::string(what) + ": " + ovl::io_error_display(errno)});
        }
        if (n == 0) {
            return std::unexpected(IoError{
                ETIMEDOUT, "receive " + std::string(what) + ": the client sent nothing for " +
                               std::to_string(idle.count()) + "ms (request_timeout_seconds); cut off"});
        }
        ssize_t got = 0;
        do {
            got = ::read(fd, buf, sizeof(buf));
        } while (got < 0 && (errno == EINTR || errno == EAGAIN));
        if (got < 0) {
            return std::unexpected(IoError{errno, "receive " + std::string(what) + ": " + ovl::io_error_display(errno)});
        }
        if (got == 0) {
            return out;
        }
        if (static_cast<std::int64_t>(out.size()) + got > kMaxSpoolBytes) {
            return std::unexpected(IoError{
                EFBIG, "receive " + std::string(what) + ": more than " + std::to_string(kMaxSpoolBytes) + " bytes"});
        }
        out.append(buf, static_cast<std::size_t>(got));
    }
}

void sweep_incoming(std::string_view projects) {
    if (projects.empty()) {
        return;
    }
    const std::string dir = std::string(projects) + "/.incoming";
    auto listed = ovl::sys::stdfs::read_dir(dir);
    if (!listed) {
        return;
    }
    const auto now = std::chrono::system_clock::now();
    for (const auto &entry : *listed) {
        if (!entry.ok() || !S_ISREG(entry.metadata->st_mode)) {
            continue;
        }
        const auto mtime = std::chrono::system_clock::from_time_t(entry.metadata->st_mtime);
        if (now - mtime < kAtomicTempAge) {
            continue;
        }
        (void)ovl::sys::stdfs::remove_file(entry.path);
    }
}

} // namespace ws

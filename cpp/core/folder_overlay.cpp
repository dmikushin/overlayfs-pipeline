// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/folder_overlay.hpp"

#include "core/path_util.hpp"
#include "sys/dir.hpp"
#include "sys/stdfs.hpp"
#include "sys/xattr.hpp"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <algorithm>
#include <optional>
#include <set>
#include <utility>

#include "core/json_go.hpp"

namespace ws {
namespace {

constexpr const char *kOpaqueSentinel = ".wh..wh..opq";
constexpr const char *kWhiteoutPrefix = ".wh.";

struct Fd {
    int fd = -1;
    Fd() = default;
    explicit Fd(int raw) : fd(raw) {}
    Fd(const Fd &) = delete;
    Fd &operator=(const Fd &) = delete;
    Fd(Fd &&other) noexcept : fd(other.fd) { other.fd = -1; }
    Fd &operator=(Fd &&other) noexcept {
        if (this != &other) {
            reset();
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }
    ~Fd() { reset(); }
    void reset() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
    int release() {
        const int raw = fd;
        fd = -1;
        return raw;
    }
};

IoError io_errno(int err) { return IoError(err); }

IoError refused(std::string path, std::string why) {
    RefusedPath detail{std::move(path), std::move(why)};
    return IoError(ELOOP, detail.message());
}

std::string join_root(const std::string &root, const std::vector<std::string> &parts) {
    std::string out = root;
    for (const std::string &part : parts) {
        out.push_back('/');
        out += part;
    }
    return out;
}

std::string join_slash(const std::vector<std::string> &parts) {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i != 0) {
            out.push_back('/');
        }
        out += parts[i];
    }
    return out;
}

bool is_kind(const struct stat &st, mode_t kind) { return (st.st_mode & S_IFMT) == kind; }

bool is_whiteout_stat(const struct stat &st) {
    return is_kind(st, S_IFCHR) && st.st_rdev == makedev(0, 0);
}

int fstatat_nofollow(int fd, const char *name, struct stat *st) {
    return ::fstatat(fd, name, st, AT_SYMLINK_NOFOLLOW);
}

bool whiteout_at(int fd, const std::string &name) {
    struct stat st {};
    if (fstatat_nofollow(fd, name.c_str(), &st) == 0 && is_whiteout_stat(st)) {
        return true;
    }
    return fstatat_nofollow(fd, (std::string(kWhiteoutPrefix) + name).c_str(), &st) == 0;
}

bool opaque_fd(int fd) {
    uint8_t buf[8] = {};
    for (const char *name : {"trusted.overlay.opaque", "user.overlay.opaque", "user.fuseoverlayfs.opaque"}) {
        const auto got = ovl::sys::fgetxattr(fd, name, buf, sizeof buf);
        if (got && *got > 0 && buf[0] == 'y') {
            return true;
        }
    }
    struct stat st {};
    return fstatat_nofollow(fd, kOpaqueSentinel, &st) == 0;
}

IoError refuse_at(int dirfd, const std::string &name, const std::string &root,
                  const std::vector<std::string> &done, int err) {
    if (err != ELOOP && err != ENOTDIR) {
        return io_errno(err);
    }
    std::string why = "not a directory";
    struct stat st {};
    if (fstatat_nofollow(dirfd, name.c_str(), &st) == 0 && is_kind(st, S_IFLNK)) {
        why = "a symlink";
    }
    return refused(join_root(root, done), std::move(why));
}

std::expected<Fd, IoError> open_dir_nofollow(const std::string &root, const std::vector<std::string> &parts,
                                             uint32_t mkdir_mode) {
    Fd fd(::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (fd.fd < 0) {
        return std::unexpected(IoError(errno, "open " + root + ": " + std::strerror(errno)));
    }
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const std::string &name = parts[i];
        int nfd = ::openat(fd.fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (nfd < 0 && errno == ENOENT && mkdir_mode != 0) {
            if (::mkdirat(fd.fd, name.c_str(), mkdir_mode) == 0 || errno == EEXIST) {
                nfd = ::openat(fd.fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            }
        }
        if (nfd < 0) {
            const int err = errno;
            std::vector<std::string> done(parts.begin(), parts.begin() + static_cast<std::ptrdiff_t>(i) + 1);
            if (err == ENOENT) {
                return std::unexpected(IoError(ENOENT, "open " + join_root(root, done) + ": no such file"));
            }
            return std::unexpected(refuse_at(fd.fd, name, root, done, err));
        }
        fd = Fd(nfd);
    }
    return fd;
}

std::expected<std::pair<Fd, std::string>, IoError> open_parent_nofollow(const std::string &root,
                                                                        std::string_view rel, uint32_t mkdir_mode) {
    auto parts = split_rel(rel);
    if (!parts) {
        return std::unexpected(parts.error());
    }
    if (parts->empty()) {
        return std::unexpected(IoError(EINVAL, "folder path \"" + std::string(rel) + "\": empty"));
    }
    std::string name = parts->back();
    parts->pop_back();
    auto fd = open_dir_nofollow(root, *parts, mkdir_mode);
    if (!fd) {
        return std::unexpected(fd.error());
    }
    return std::pair<Fd, std::string>{std::move(*fd), std::move(name)};
}

std::expected<struct stat, IoError> lstat_nofollow(const std::string &root, std::string_view rel) {
    auto parent = open_parent_nofollow(root, rel, 0);
    if (!parent) {
        return std::unexpected(parent.error());
    }
    struct stat st {};
    if (fstatat_nofollow(parent->first.fd, parent->second.c_str(), &st) != 0) {
        if (errno == ENOENT) {
            return std::unexpected(IoError(ENOENT));
        }
        return std::unexpected(io_errno(errno));
    }
    return st;
}

std::expected<std::string, IoError> read_file_nofollow(const std::string &root, std::string_view rel) {
    auto parent = open_parent_nofollow(root, rel, 0);
    if (!parent) {
        return std::unexpected(parent.error());
    }
    const int raw = ::openat(parent->first.fd, parent->second.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (raw < 0) {
        auto parts = split_rel(rel);
        return std::unexpected(refuse_at(parent->first.fd, parent->second, root, parts ? *parts : std::vector<std::string>{},
                                         errno));
    }
    Fd file(raw);
    std::string out;
    char buf[8192];
    for (;;) {
        const ssize_t got = ::read(file.fd, buf, sizeof buf);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(io_errno(errno));
        }
        if (got == 0) {
            break;
        }
        out.append(buf, static_cast<std::size_t>(got));
    }
    return out;
}

std::expected<std::string, IoError> readlink_nofollow(const std::string &root, std::string_view rel) {
    auto parent = open_parent_nofollow(root, rel, 0);
    if (!parent) {
        return std::unexpected(parent.error());
    }
    char buf[4096];
    const ssize_t n = ::readlinkat(parent->first.fd, parent->second.c_str(), buf, sizeof buf);
    if (n < 0) {
        return std::unexpected(IoError(errno, "readlink " + root + "/" + std::string(rel) + ": " + std::strerror(errno)));
    }
    return std::string(buf, static_cast<std::size_t>(n));
}

std::expected<std::string, IoError> layer_lookup(const std::string &layer, const std::vector<std::string> &parts) {
    Fd fd(::open(layer.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (fd.fd < 0) {
        if (errno == ENOENT) {
            return std::string("pass");
        }
        return std::unexpected(io_errno(errno));
    }
    bool opaque = false;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) {
        const std::string &name = parts[i];
        if (whiteout_at(fd.fd, name)) {
            return std::string("hidden");
        }
        struct stat st {};
        if (fstatat_nofollow(fd.fd, name.c_str(), &st) != 0) {
            if (errno == ENOENT) {
                return std::string(opaque ? "stop" : "pass");
            }
            return std::unexpected(io_errno(errno));
        }
        if (!is_kind(st, S_IFDIR)) {
            return std::string("hidden");
        }
        const int nfd = ::openat(fd.fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (nfd < 0) {
            return std::unexpected(io_errno(errno));
        }
        fd = Fd(nfd);
        opaque = opaque || opaque_fd(fd.fd);
    }
    const std::string &name = parts.back();
    if (whiteout_at(fd.fd, name)) {
        return std::string("hidden");
    }
    struct stat st {};
    if (fstatat_nofollow(fd.fd, name.c_str(), &st) == 0) {
        return std::string("file");
    }
    if (errno != ENOENT) {
        return std::unexpected(io_errno(errno));
    }
    return std::string(opaque ? "stop" : "pass");
}

std::expected<void, IoError> drop_whiteout(int fd, const std::string &name) {
    struct stat st {};
    if (fstatat_nofollow(fd, name.c_str(), &st) == 0 && is_whiteout_stat(st)) {
        if (::unlinkat(fd, name.c_str(), 0) != 0) {
            return std::unexpected(io_errno(errno));
        }
    }
    if (::unlinkat(fd, (std::string(kWhiteoutPrefix) + name).c_str(), 0) != 0 && errno != ENOENT) {
        return std::unexpected(io_errno(errno));
    }
    return {};
}

std::expected<void, IoError> make_whiteout(int fd, const std::string &name) {
    if (::mknodat(fd, name.c_str(), S_IFCHR | 0600, makedev(0, 0)) == 0) {
        return {};
    }
    const int raw = ::openat(fd, (std::string(kWhiteoutPrefix) + name).c_str(),
                             O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (raw < 0) {
        return std::unexpected(io_errno(errno));
    }
    ::close(raw);
    return {};
}

std::expected<void, IoError> set_opaque(int fd) {
    const uint8_t yes[] = {'y'};
    for (const char *name : {"trusted.overlay.opaque", "user.overlay.opaque"}) {
        if (ovl::sys::fsetxattr(fd, name, yes, 1, 0)) {
            break;
        }
    }
    const int raw = ::openat(fd, kOpaqueSentinel, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (raw < 0) {
        return std::unexpected(io_errno(errno));
    }
    ::close(raw);
    return {};
}

std::expected<void, IoError> remove_tree_at(int fd, const std::string &name) {
    struct stat st {};
    if (fstatat_nofollow(fd, name.c_str(), &st) != 0) {
        if (errno == ENOENT) {
            return {};
        }
        return std::unexpected(io_errno(errno));
    }
    if (!is_kind(st, S_IFDIR)) {
        if (::unlinkat(fd, name.c_str(), 0) != 0) {
            return std::unexpected(io_errno(errno));
        }
        return {};
    }
    const int raw = ::openat(fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (raw < 0) {
        return std::unexpected(io_errno(errno));
    }
    Fd dir(raw);
    // fdopendir takes the fd. Duplicate first, as Go does.
    const int listed = ::dup(dir.fd);
    if (listed < 0) {
        return std::unexpected(io_errno(errno));
    }
    auto stream = ovl::sys::DirStream::from_fd(ovl::sys::UniqueFd(listed));
    if (!stream) {
        return std::unexpected(io_errno(stream.error().err));
    }
    std::vector<std::string> names;
    for (;;) {
        const std::optional<ovl::sys::RawDirEntry> entry = stream->next_entry();
        if (!entry) {
            break;
        }
        if (entry->name == "." || entry->name == "..") {
            continue;
        }
        names.push_back(entry->name);
    }
    for (const std::string &child : names) {
        auto removed = remove_tree_at(dir.fd, child);
        if (!removed) {
            return removed;
        }
    }
    dir.reset();
    if (::unlinkat(fd, name.c_str(), AT_REMOVEDIR) != 0) {
        return std::unexpected(io_errno(errno));
    }
    return {};
}

std::expected<void, IoError> restore_file_nofollow(const std::string &root, std::string_view rel,
                                                   std::string_view data, const struct stat &source) {
    auto parent = open_parent_nofollow(root, rel, 0755);
    if (!parent) return std::unexpected(parent.error());
    struct stat current {};
    if (fstatat_nofollow(parent->first.fd, parent->second.c_str(), &current) == 0 && is_kind(current, S_IFLNK)) {
        auto parts = split_rel(rel);
        return std::unexpected(refused(join_root(root, parts ? *parts : std::vector<std::string>{}), "a symlink"));
    }
    const std::string temporary = parent->second + ".undelete";
    if (fstatat_nofollow(parent->first.fd, temporary.c_str(), &current) == 0) {
        if (is_kind(current, S_IFLNK)) {
            auto parts = split_rel(rel);
            if (parts) parts->back() = temporary;
            return std::unexpected(refused(join_root(root, parts ? *parts : std::vector<std::string>{}), "a symlink"));
        }
        if (::unlinkat(parent->first.fd, temporary.c_str(), 0) != 0) return std::unexpected(io_errno(errno));
    }
    const int raw = ::openat(parent->first.fd, temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                             source.st_mode & 0777);
    if (raw < 0) return std::unexpected(refuse_at(parent->first.fd, temporary, root, {}, errno));
    Fd file(raw);
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t wrote = ::write(file.fd, data.data() + offset, data.size() - offset);
        if (wrote < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(io_errno(errno));
        }
        offset += static_cast<std::size_t>(wrote);
    }
    if (::fchmod(file.fd, source.st_mode & 0777) != 0) return std::unexpected(io_errno(errno));
    const timespec times[] = {source.st_mtim, source.st_mtim};
    if (::futimens(file.fd, times) != 0) return std::unexpected(io_errno(errno));
    if (::fsync(file.fd) != 0) return std::unexpected(io_errno(errno));
    file.reset();
    if (::renameat(parent->first.fd, temporary.c_str(), parent->first.fd, parent->second.c_str()) != 0) {
        return std::unexpected(io_errno(errno));
    }
    if (::fsync(parent->first.fd) != 0) return std::unexpected(io_errno(errno));
    return {};
}

struct TrashEntry { std::string stamp; std::string path; };

std::expected<void, IoError> list_trash_tree(int fd, std::string_view prefix, const std::string &stamp,
                                             std::vector<TrashEntry> &out) {
    const int listed = ::dup(fd);
    if (listed < 0) return std::unexpected(io_errno(errno));
    auto stream = ovl::sys::DirStream::from_fd(ovl::sys::UniqueFd(listed));
    if (!stream) return std::unexpected(io_errno(stream.error().err));
    std::vector<std::string> names;
    for (;;) {
        auto entry = stream->next_entry();
        if (!entry) break;
        if (entry->name == "." || entry->name == "..") continue;
        names.push_back(entry->name);
    }
    // filepath.WalkDir visits each directory's entries sorted by name.
    std::sort(names.begin(), names.end());
    for (const std::string &name : names) {
        struct stat st {};
        if (fstatat_nofollow(fd, name.c_str(), &st) != 0) return std::unexpected(io_errno(errno));
        const std::string rel = prefix.empty() ? name : std::string(prefix) + "/" + name;
        if (!is_kind(st, S_IFDIR)) {
            out.push_back({stamp, rel});
            continue;
        }
        const int child = ::openat(fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child < 0) return std::unexpected(refuse_at(fd, name, "", {}, errno));
        Fd child_fd(child);
        auto nested = list_trash_tree(child_fd.fd, rel, stamp, out);
        if (!nested) return nested;
    }
    return {};
}

std::expected<std::vector<TrashEntry>, IoError> trash_entries(const FolderRecord &record) {
    Fd root(::open((record.store + "/trash").c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (root.fd < 0) {
        if (errno == ENOENT) return std::vector<TrashEntry>{};
        const int err = errno;
        return std::unexpected(IoError(err, "open " + record.store + "/trash: " + go_errno_text(err)));
    }
    const int listed = ::dup(root.fd);
    if (listed < 0) return std::unexpected(io_errno(errno));
    auto stream = ovl::sys::DirStream::from_fd(ovl::sys::UniqueFd(listed));
    if (!stream) return std::unexpected(io_errno(stream.error().err));
    std::vector<TrashEntry> out;
    for (;;) {
        auto entry = stream->next_entry();
        if (!entry) break;
        if (entry->name == "." || entry->name == "..") continue;
        struct stat st {};
        if (fstatat_nofollow(root.fd, entry->name.c_str(), &st) != 0) return std::unexpected(io_errno(errno));
        if (!is_kind(st, S_IFDIR)) continue;
        const int stamp_fd = ::openat(root.fd, entry->name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (stamp_fd < 0) return std::unexpected(refuse_at(root.fd, entry->name, record.store + "/trash", {}, errno));
        Fd held(stamp_fd);
        auto listed_tree = list_trash_tree(held.fd, "", entry->name, out);
        if (!listed_tree) return std::unexpected(listed_tree.error());
    }
    const auto parse_uint = [](std::string_view text) {
        uint64_t value = 0;
        const auto [at, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        return error == std::errc{} && at == text.data() + text.size() ? value : uint64_t{0};
    };
    const auto stamp_after = [&](const std::string &a, const std::string &b) {
        const auto dash_a = a.find('-'), dash_b = b.find('-');
        const uint64_t an = parse_uint(dash_a == std::string::npos ? std::string_view(a) : std::string_view(a).substr(0, dash_a));
        const uint64_t bn = parse_uint(dash_b == std::string::npos ? std::string_view(b) : std::string_view(b).substr(0, dash_b));
        if (an != bn) return an > bn;
        const uint64_t as = parse_uint(dash_a == std::string::npos ? std::string_view() : std::string_view(a).substr(dash_a + 1));
        const uint64_t bs = parse_uint(dash_b == std::string::npos ? std::string_view() : std::string_view(b).substr(dash_b + 1));
        return as > bs;
    };
    std::stable_sort(out.begin(), out.end(), [&](const TrashEntry &a, const TrashEntry &b) {
        if (a.stamp == b.stamp) return a.path < b.path;
        return stamp_after(a.stamp, b.stamp);
    });
    return out;
}

std::expected<Fd, IoError> upper_dirs(const std::string &upper, const std::vector<std::string> &lowers,
                                      const std::vector<std::string> &parts) {
    Fd fd(::open(upper.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (fd.fd < 0) {
        return std::unexpected(io_errno(errno));
    }
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const std::string &name = parts[i];
        struct stat st {};
        const int stat_rc = fstatat_nofollow(fd.fd, name.c_str(), &st);
        const bool white = (stat_rc == 0 && is_whiteout_stat(st)) || (stat_rc != 0 && whiteout_at(fd.fd, name));
        if (white) {
            auto dropped = drop_whiteout(fd.fd, name);
            if (!dropped) {
                return std::unexpected(dropped.error());
            }
            if (::mkdirat(fd.fd, name.c_str(), 0755) != 0) {
                return std::unexpected(io_errno(errno));
            }
            const int opaque_raw = ::openat(fd.fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (opaque_raw < 0) {
                return std::unexpected(io_errno(errno));
            }
            Fd opaque(opaque_raw);
            auto marked = set_opaque(opaque.fd);
            if (!marked) {
                return std::unexpected(marked.error());
            }
        }
        int nfd = ::openat(fd.fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (nfd < 0 && errno == ENOENT) {
            std::vector<std::string> prefix(parts.begin(), parts.begin() + static_cast<std::ptrdiff_t>(i) + 1);
            auto low = lower_shown(upper, lowers, join_slash(prefix));
            if (!low) {
                return std::unexpected(low.error());
            }
            uint32_t mode = 0755;
            bool copied = false;
            if (!low->empty()) {
                auto st_low = lstat_nofollow(*low, join_slash(prefix));
                if (st_low && is_kind(*st_low, S_IFDIR)) {
                    mode = st_low->st_mode & 0777;
                    copied = true;
                }
            }
            if (::mkdirat(fd.fd, name.c_str(), mode) == 0) {
                nfd = ::openat(fd.fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (nfd >= 0 && copied) {
                    struct stat made {};
                    if (::fstat(nfd, &made) == 0 && (made.st_mode & 0777) != mode) {
                        // Copy-up keeps the lower permissions. Special bits a
                        // mkdir inherited from the upper parent stay (f890ac1).
                        if (::fchmod(nfd, (made.st_mode & 07000) | mode) != 0) {
                            ::close(nfd);
                            return std::unexpected(io_errno(errno));
                        }
                    } else if (::fstat(nfd, &made) != 0) {
                        ::close(nfd);
                        return std::unexpected(io_errno(errno));
                    }
                }
            }
        }
        if (nfd < 0) {
            std::vector<std::string> done(parts.begin(), parts.begin() + static_cast<std::ptrdiff_t>(i) + 1);
            return std::unexpected(refuse_at(fd.fd, name, upper, done, errno));
        }
        fd = Fd(nfd);
    }
    return fd;
}

} // namespace

std::string RefusedPath::message() const {
    return "refused " + path + ": " + why +
           "; a service-side operation never follows a link the client placed (ruling F1)";
}

std::string overlay_error_class(const IoError &error) {
    if (error.text.rfind("refused ", 0) == 0) {
        return "refused";
    }
    return error.text.empty() ? std::strerror(error.errno_value) : error.text;
}

std::expected<std::vector<std::string>, IoError> split_rel(std::string_view rel) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= rel.size()) {
        const std::size_t slash = rel.find('/', start);
        const std::string_view piece = rel.substr(start, slash == std::string_view::npos ? rel.size() - start : slash - start);
        if (piece == "..") {
            return std::unexpected(IoError(EINVAL, "folder path \"" + std::string(rel) + "\": '..' is not allowed"));
        }
        if (!piece.empty() && piece != ".") {
            parts.emplace_back(piece);
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    return parts;
}

std::expected<std::string, IoError> lower_shown(const std::string &upper, const std::vector<std::string> &lowers,
                                                std::string_view rel) {
    auto parts = split_rel(rel);
    if (!parts) {
        return std::unexpected(parts.error());
    }
    if (parts->empty()) {
        return std::unexpected(IoError(EINVAL, "folder path \"" + std::string(rel) + "\": empty"));
    }
    Fd fd(::open(upper.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (fd.fd >= 0) {
        bool complete = true;
        for (std::size_t i = 0; i + 1 < parts->size(); ++i) {
            const std::string &name = (*parts)[i];
            if (whiteout_at(fd.fd, name)) {
                return std::string();
            }
            struct stat st {};
            if (fstatat_nofollow(fd.fd, name.c_str(), &st) != 0) {
                if (errno == ENOENT) {
                    complete = false;
                    break;
                }
                return std::unexpected(io_errno(errno));
            }
            if (is_kind(st, S_IFLNK)) {
                std::vector<std::string> done(parts->begin(), parts->begin() + static_cast<std::ptrdiff_t>(i) + 1);
                return std::unexpected(refused(join_root(upper, done), "a symlink"));
            }
            if (!is_kind(st, S_IFDIR)) {
                return std::string();
            }
            const int nfd = ::openat(fd.fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (nfd < 0) {
                std::vector<std::string> done(parts->begin(), parts->begin() + static_cast<std::ptrdiff_t>(i) + 1);
                return std::unexpected(refuse_at(fd.fd, name, upper, done, errno));
            }
            fd = Fd(nfd);
            if (opaque_fd(fd.fd)) {
                return std::string();
            }
        }
        if (complete && whiteout_at(fd.fd, parts->back())) {
            return std::string();
        }
    } else if (errno != ENOENT) {
        return std::unexpected(io_errno(errno));
    }
    for (const std::string &lower : lowers) {
        auto what = layer_lookup(lower, *parts);
        if (!what) {
            return std::unexpected(what.error());
        }
        if (*what == "file") {
            return lower;
        }
        if (*what == "hidden" || *what == "stop") {
            return std::string();
        }
    }
    return std::string();
}

std::expected<void, IoError> overlay_put(const std::string &upper, const std::vector<std::string> &lowers,
                                         std::string_view rel, std::string_view kind, std::string_view data,
                                         uint32_t mode, bool was_link) {
    auto parts = split_rel(rel);
    if (!parts) {
        return std::unexpected(parts.error());
    }
    if (parts->empty()) {
        return std::unexpected(IoError(EINVAL, "folder path \"" + std::string(rel) + "\": empty"));
    }
    std::vector<std::string> parent_parts(parts->begin(), parts->end() - 1);
    const std::string name = parts->back();
    std::expected<Fd, IoError> opened = std::unexpected(IoError(0));
    bool have = false;
    if (kind == "absent") {
        opened = open_dir_nofollow(upper, parent_parts, 0);
        if (!opened && opened.error().errno_value == ENOENT) {
            opened = std::unexpected(IoError(0));
        }
    } else {
        opened = upper_dirs(upper, lowers, parent_parts);
    }
    if (!opened && opened.error().errno_value != 0) {
        return std::unexpected(opened.error());
    }
    if (opened && opened->fd >= 0) {
        have = true;
    }
    Fd fd = have ? std::move(*opened) : Fd();
    if (have) {
        struct stat st {};
        if (fstatat_nofollow(fd.fd, name.c_str(), &st) == 0) {
            if (is_kind(st, S_IFLNK) && !was_link) {
                return std::unexpected(refused(upper + "/" + std::string(rel), "a symlink"));
            }
            auto removed = remove_tree_at(fd.fd, name);
            if (!removed) {
                return removed;
            }
        }
        auto dropped = drop_whiteout(fd.fd, name);
        if (!dropped) {
            return dropped;
        }
    }
    if (kind == "absent") {
        auto low = lower_shown(upper, lowers, rel);
        if (!low) {
            return std::unexpected(low.error());
        }
        if (low->empty()) {
            return {};
        }
        if (!have) {
            auto made = upper_dirs(upper, lowers, parent_parts);
            if (!made) {
                return std::unexpected(made.error());
            }
            fd = std::move(*made);
        }
        return make_whiteout(fd.fd, name);
    }
    if (kind == "symlink") {
        if (::symlinkat(std::string(data).c_str(), fd.fd, name.c_str()) != 0) {
            return std::unexpected(io_errno(errno));
        }
        return {};
    }
    const int raw = ::openat(fd.fd, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (raw < 0) {
        return std::unexpected(io_errno(errno));
    }
    Fd file(raw);
    std::size_t off = 0;
    while (off < data.size()) {
        const ssize_t wrote = ::write(file.fd, data.data() + off, data.size() - off);
        if (wrote < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(io_errno(errno));
        }
        off += static_cast<std::size_t>(wrote);
    }
    if (::fchmod(file.fd, mode) != 0) {
        return std::unexpected(io_errno(errno));
    }
    return {};
}

std::expected<void, IoError> chmod_shown(const std::string &upper, const std::vector<std::string> &lowers,
                                         std::string_view rel, uint32_t mode) {
    auto st = lstat_nofollow(upper, rel);
    if (!st && st.error().errno_value == ENOENT) {
        auto low = lower_shown(upper, lowers, rel);
        if (!low || low->empty()) {
            return low ? std::expected<void, IoError>{} : std::unexpected(low.error());
        }
        auto ls = lstat_nofollow(*low, rel);
        if (!ls || !is_kind(*ls, S_IFREG)) {
            return ls ? std::expected<void, IoError>{} : std::unexpected(ls.error());
        }
        auto data = read_file_nofollow(*low, rel);
        if (!data) {
            return std::unexpected(data.error());
        }
        return overlay_put(upper, lowers, rel, "file", *data, mode, false);
    }
    if (!st) {
        return std::unexpected(st.error());
    }
    if (is_kind(*st, S_IFLNK) || is_whiteout_stat(*st)) {
        return {};
    }
    auto parent = open_parent_nofollow(upper, rel, 0);
    if (!parent) {
        return std::unexpected(parent.error());
    }
    if (::fchmodat(parent->first.fd, parent->second.c_str(), mode, 0) != 0) {
        return std::unexpected(io_errno(errno));
    }
    return {};
}

std::expected<void, IoError> check_puts(const std::string &upper, const std::vector<OverlayPutEntry> &entries) {
    std::vector<std::string> replaced;
    for (const OverlayPutEntry &entry : entries) {
        if (entry.was_link) {
            replaced.push_back(entry.rel);
        }
    }
    auto replaced_at = [&](const std::string &path) {
        for (const std::string &item : replaced) {
            if (item == path) {
                return true;
            }
        }
        return false;
    };
    for (const OverlayPutEntry &entry : entries) {
        auto parts = split_rel(entry.rel);
        if (!parts) {
            return std::unexpected(parts.error());
        }
        Fd fd(::open(upper.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        if (fd.fd < 0) {
            return std::unexpected(io_errno(errno));
        }
        for (std::size_t i = 0; i < parts->size(); ++i) {
            struct stat st {};
            const int rc = fstatat_nofollow(fd.fd, (*parts)[i].c_str(), &st);
            if (rc != 0 || (!is_kind(st, S_IFDIR) && !is_kind(st, S_IFLNK))) {
                break;
            }
            if (is_kind(st, S_IFLNK)) {
                const std::string so_far = join_slash(std::vector<std::string>(parts->begin(), parts->begin() + static_cast<std::ptrdiff_t>(i) + 1));
                if ((i + 1 == parts->size() && !entry.was_link) || (i + 1 < parts->size() && !replaced_at(so_far))) {
                    return std::unexpected(refused(upper + "/" + so_far, "a symlink"));
                }
                break;
            }
            if (i + 1 == parts->size()) {
                break;
            }
            const int nfd = ::openat(fd.fd, (*parts)[i].c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (nfd < 0) {
                return std::unexpected(io_errno(errno));
            }
            fd = Fd(nfd);
        }
    }
    return {};
}

// folder_agent.go shown: undelete asks its own visibility question. Unlike
// lower_shown, it does not interpret opaque attributes or whiteouts in parent
// components; it checks PATH then the leaf's whiteout in each layer.
std::expected<bool, IoError> undelete_shown(const FolderRecord &record, std::string_view rel) {
    auto parts = split_rel(rel);
    if (!parts) return std::unexpected(parts.error());
    const std::string parent = parts->size() == 1 ? "." : join_slash(std::vector<std::string>(parts->begin(), parts->end() - 1));
    const std::string whiteout = parent + "/.wh." + parts->back();
    std::vector<std::string> layers{record.store + "/upper"};
    layers.insert(layers.end(), record.lowers.begin(), record.lowers.end());
    for (const std::string &layer : layers) {
        auto current = lstat_nofollow(layer, rel);
        if (current) return !is_whiteout_stat(*current);
        // Go stops only on a refusedPathError (encoded as ELOOP by refused()); any
        // other error falls through to the whiteout check (folder_agent.go shown).
        if (current.error().errno_value == ELOOP && layer == record.store + "/upper") {
            return std::unexpected(current.error());
        }
        if (lstat_nofollow(layer, whiteout)) return false;
    }
    return false;
}

std::expected<std::string, IoError> folder_undelete(const FolderRecord &record) {
    auto entries = trash_entries(record);
    if (!entries) return std::unexpected(entries.error());
    std::set<std::string> wanted(record.pending->paths.begin(), record.pending->paths.end());
    std::set<std::string> seen;
    std::vector<std::string> restored;
    std::vector<std::string> exists;
    for (const TrashEntry &entry : *entries) {
        if (seen.contains(entry.path) || (!wanted.empty() && !wanted.contains(entry.path)) || entry.path == ".git") continue;
        seen.insert(entry.path);
        auto shown = undelete_shown(record, entry.path);
        if (!shown) return std::unexpected(shown.error());
        if (*shown) {
            exists.push_back(entry.path);
            continue;
        }
        auto parts = split_rel(entry.path);
        if (!parts) return std::unexpected(parts.error());
        auto dropped = open_parent_nofollow(record.store + "/upper", entry.path, 0);
        if (dropped) {
            auto clear = drop_whiteout(dropped->first.fd, dropped->second);
            if (!clear) return std::unexpected(clear.error());
        } else if (dropped.error().errno_value != ENOENT) {
            return std::unexpected(dropped.error());
        }
        const std::string source = entry.stamp + "/" + entry.path;
        auto source_stat = lstat_nofollow(record.store + "/trash", source);
        if (!source_stat) return std::unexpected(source_stat.error());
        if (is_kind(*source_stat, S_IFLNK)) {
            auto target = readlink_nofollow(record.store + "/trash", source);
            if (!target) return std::unexpected(target.error());
            auto destination = open_parent_nofollow(record.store + "/upper", entry.path, 0755);
            if (!destination) return std::unexpected(destination.error());
            if (::symlinkat(target->c_str(), destination->first.fd, destination->second.c_str()) != 0) {
                return std::unexpected(io_errno(errno));
            }
        } else {
            auto data = read_file_nofollow(record.store + "/trash", source);
            if (!data) return std::unexpected(data.error());
            auto copied = restore_file_nofollow(record.store + "/upper", entry.path, *data, *source_stat);
            if (!copied) return std::unexpected(copied.error());
        }
        restored.push_back(entry.path);
    }
    std::vector<std::string> missing;
    for (const std::string &path : wanted) {
        if (!seen.contains(path)) missing.push_back(path);
    }
    std::sort(missing.begin(), missing.end());
    return json::Value::object({{"exists", json::Value::strings(exists)},
                                {"not_in_trash", json::Value::strings(missing)},
                                {"restored", json::Value::strings(restored)}}).dump() + "\n";
}

std::expected<bool, IoError> same_as_lower(const std::string &upper, std::string_view rel, const std::string &lower) {
    auto a = lstat_nofollow(upper, rel);
    if (!a) {
        return false;
    }
    auto b = lstat_nofollow(lower, rel);
    if (!b) {
        return false;
    }
    if (is_kind(*a, S_IFLNK) && is_kind(*b, S_IFLNK)) {
        auto x = readlink_nofollow(upper, rel);
        if (!x) {
            return std::unexpected(x.error());
        }
        auto y = readlink_nofollow(lower, rel);
        if (!y) {
            return std::unexpected(y.error());
        }
        return *x == *y;
    }
    if (!is_kind(*a, S_IFREG) || !is_kind(*b, S_IFREG) || a->st_size != b->st_size ||
        (a->st_mode & 0111) != (b->st_mode & 0111)) {
        return false;
    }
    auto x = read_file_nofollow(upper, rel);
    if (!x) {
        return std::unexpected(x.error());
    }
    auto y = read_file_nofollow(lower, rel);
    if (!y) {
        return std::unexpected(y.error());
    }
    return *x == *y;
}

std::expected<std::string, IoError> lower_layer_of(const std::vector<std::string> &lowers, std::string_view rel) {
    auto parts = split_rel(rel);
    if (!parts) {
        return std::unexpected(parts.error());
    }
    for (const std::string &lower : lowers) {
        auto what = layer_lookup(lower, *parts);
        if (!what) {
            return std::unexpected(what.error());
        }
        if (*what != "pass") {
            return *what == "file" ? lower : std::string();
        }
    }
    return std::string();
}

std::expected<struct stat, IoError> lstat_no_follow(const std::string &root, std::string_view rel) {
    return lstat_nofollow(root, rel);
}

std::expected<bool, IoError> overlay_dir_opaque(const std::string &path) {
    const Fd fd(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (fd.fd < 0) {
        return std::unexpected(io_errno(errno));
    }
    return opaque_fd(fd.fd);
}

bool under_build_dir(std::string_view rel, const std::vector<std::string> &builds) {
    for (std::string build : builds) {
        while (!build.empty() && build.back() == '/') {
            build.pop_back();
        }
        if (rel == build || (rel.size() > build.size() && rel.substr(0, build.size()) == build && rel[build.size()] == '/')) {
            return true;
        }
    }
    return false;
}

std::expected<std::string, IoError> overlay_gitfile_mask(const std::string &upper, const std::string &git_dir,
                                                         const std::string &scratch,
                                                         const std::vector<std::string> &build_dirs) {
    std::vector<std::string> found;
    std::vector<std::string> stack{upper};
    while (!stack.empty()) {
        const std::string dir = stack.back();
        stack.pop_back();
        auto entries = ovl::sys::stdfs::read_dir(dir);
        if (!entries) {
            return std::unexpected(io_errno(entries.error()));
        }
        for (const auto &entry : *entries) {
            if (!entry.ok()) {
                return std::unexpected(io_errno(entry.metadata.error()));
            }
            const struct stat &st = *entry.metadata;
            const bool is_dir = S_ISDIR(st.st_mode);
            std::string rel = entry.path.substr(upper.size());
            if (!rel.empty() && rel.front() == '/') {
                rel.erase(rel.begin());
            }
            if (entry.name == ".git" && rel != ".git") {
                if (S_ISCHR(st.st_mode)) {
                    continue;
                }
                const auto slash = rel.rfind('/');
                found.push_back(slash == std::string::npos ? std::string() : rel.substr(0, slash));
                continue;
            }
            if (is_dir) {
                stack.push_back(entry.path);
            }
        }
    }
    if (found.empty()) {
        return std::string();
    }
    const std::string mask = scratch + "/gitmask";
    auto removed = ovl::sys::stdfs::remove_dir_all(mask);
    if (!removed && removed.error() != ENOENT) {
        return std::unexpected(io_errno(removed.error()));
    }
    auto made = ovl::sys::stdfs::create_dir_all(mask);
    if (!made) {
        return std::unexpected(io_errno(made.error()));
    }
    for (const std::string &dir : found) {
        const std::string dst = dir.empty() ? mask : mask + "/" + dir;
        auto parent = ovl::sys::stdfs::create_dir_all(dir.empty() ? mask : dst.substr(0, dst.rfind('/')));
        if (!parent) {
            return std::unexpected(io_errno(parent.error()));
        }
        auto created = ovl::sys::stdfs::create_dir(dst);
        if (!created && created.error() != EEXIST) {
            return std::unexpected(io_errno(created.error()));
        }
        if (under_build_dir(dir, build_dirs)) {
            auto wrote = ovl::sys::stdfs::write(dst + "/.wh..git", "");
            if (!wrote) {
                return std::unexpected(io_errno(wrote.error()));
            }
            continue;
        }
        const std::string module = git_dir + "/modules/" + dir;
        auto head = ovl::sys::stdfs::metadata(module + "/HEAD");
        if (!head) {
            return std::unexpected(refused(upper + "/" + dir + "/.git",
                                           "a .git the client placed where the folder has no submodule; the engine does not follow it"));
        }
        auto wrote = ovl::sys::stdfs::write(dst + "/.git", "gitdir: " + module + "\n");
        if (!wrote) {
            return std::unexpected(io_errno(wrote.error()));
        }
    }
    return mask;
}

std::vector<std::string> no_sym_follow(std::string_view mountpoint) {
    return {"/usr/bin/unshare", "--map-root-user", "--mount", "--", "/bin/sh", "-c",
            "mount --bind -o ro,nosymfollow \"$0\" \"$0\" && exec \"$@\"", std::string(mountpoint)};
}

} // namespace ws

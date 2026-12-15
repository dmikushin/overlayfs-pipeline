// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine/overlay_base.go overlaySeed and of the seed script
// overlayExtract, run in this process instead of through `run -commit`.
//
// The script runs on the host in Go, inside the sandbox a project build gets
// (mount worker, minimal root, pivot_root; isolation.go pivot). Three steps of
// that script have an exact host equivalent here, and each is written at its
// step:
//
//   mkdir -p -- "$2"      mkdir_p, 0755 for every directory it creates
//   find "$2" -mindepth 1 -delete
//                         clear_tree, without descending into a symlink
//   tar --extract --file "$1" --directory "$2" --no-same-owner
//                         extract_member, one member at a time
//
// Neither mkdir -p nor the extraction is reached with the most derived
// permissions: the last pass sets every member's mode as the archive holds it
// (GNU tar's --same-permissions does so itself). The owner is the build user
// (-no-same-owner).
//
// The fourth step, `mount --bind "$PWD" "$2"`, has no host equivalent: the
// extraction writes into the target directory itself, which is the result the
// script's own comment states it wants ("what the tar extracts is the
// snapshot"). Measured on this host, a project build cannot exec the engine's
// own binary, so `run -commit` exits before the script starts, and in that
// sandbox the bind fails too: GNU tar then writes into "$PWD/$2", that is into
// the snapshot without the requested path. See the report of this slice.
//
// The snapshot carries no parent: a version is the tar the client sent, not a
// layer over the version before it (Go's overlaySeed comments).
//
// A committed snapshot under KEY is reused only when <N>.seeded names this
// tar's sha256 (Go's overlaySeededFrom); otherwise it is removed and seeded
// again.

#include "core/overlay_seed.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "core/lock.hpp"
#include "sys/io.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

std::string join_path(std::string_view dir, std::string_view name) {
    std::string out(dir);
    if (out.empty() || out.back() != '/') {
        out.push_back('/');
    }
    out.append(name);
    return out;
}

IoError err_text(int errno_value, std::string text) { return IoError{errno_value, std::move(text)}; }

std::string cwd() {
    // getcwd grows to fit: a deep relative target can exceed PATH_MAX's first
    // guess.
    std::vector<char> buf(4096);
    for (;;) {
        if (::getcwd(buf.data(), buf.size()) != nullptr) {
            return std::string(buf.data());
        }
        if (errno != ERANGE) {
            return {};
        }
        buf.resize(buf.size() * 2);
    }
}

// A member path the extractor accepts: relative, and its cleaned form stays
// inside the tree. The engine checked the names it was given before
// publishing (validate_overlay_tar); this checks the path that resolving
// "a/../.." produces.
std::expected<std::string, IoError> clean_member(std::string_view name) {
    if (name.empty() || name.front() == '/') {
        return std::unexpected(err_text(EINVAL, "overlay seed: refused a member path outside the tree: " + std::string(name)));
    }
    std::vector<std::string> parts;
    std::size_t i = 0;
    while (i < name.size()) {
        while (i < name.size() && name[i] == '/') {
            ++i;
        }
        if (i >= name.size()) {
            break;
        }
        const std::size_t slash = name.find('/', i);
        const std::size_t end = slash == std::string_view::npos ? name.size() : slash;
        const std::string part(name.substr(i, end - i));
        i = end;
        if (part == ".") {
            continue;
        }
        if (part == "..") {
            if (parts.empty()) {
                return std::unexpected(
                    err_text(EINVAL, "overlay seed: refused a member path outside the tree: " + std::string(name)));
            }
            parts.pop_back();
            continue;
        }
        parts.push_back(part);
    }
    std::string out;
    for (const std::string &part : parts) {
        if (!out.empty()) {
            out.push_back('/');
        }
        out += part;
    }
    return out;
}

// How an existing directory is found: Lstat for mkdir -p (a symlink to a
// directory satisfies it, as mkdir -p's does), O_NOFOLLOW for a member path
// (Go's extraction opens each parent with O_NOFOLLOW). ENOENT means absent.
std::expected<void, IoError> want_directory(const std::string &path, bool no_follow, std::string_view op) {
    if (no_follow) {
        auto opened = ovl::sys::stdfs::open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
        if (opened) {
            return {};
        }
        if (opened.error() == ENOENT) {
            return std::unexpected(IoError{ENOENT});
        }
        return std::unexpected(
            err_text(opened.error(), std::string(op) + " " + path + ": " + IoError{opened.error()}.to_string()));
    }
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        if (errno == ENOENT) {
            return std::unexpected(IoError{ENOENT});
        }
        return std::unexpected(err_text(errno, std::string(op) + " " + path + ": " + IoError{errno}.to_string()));
    }
    if (!S_ISDIR(st.st_mode)) {
        return std::unexpected(err_text(ENOTDIR, std::string(op) + " " + path + ": not a directory"));
    }
    return {};
}

// mkdir -p of the seed script: MODE for every directory it creates, an
// existing directory is kept as it is, a component that is not a directory is
// the script's mkdir failure.
std::expected<void, IoError> mkdir_p(std::string_view path, unsigned mode, std::string_view op) {
    if (path.empty() || path == "/") {
        return {};
    }
    std::size_t i = path.front() == '/' ? 1 : 0;
    for (;;) {
        const std::size_t slash = path.find('/', i);
        const std::size_t end = slash == std::string_view::npos ? path.size() : slash;
        if (end > 0) {
            const std::string prefix(path.substr(0, end));
            if (::mkdir(prefix.c_str(), mode) != 0 && errno != EEXIST) {
                return std::unexpected(err_text(errno, std::string(op) + " " + prefix + ": " + IoError{errno}.to_string()));
            }
            if (auto found = want_directory(prefix, false, op); !found && found.error().errno_value != ENOENT) {
                return std::unexpected(found.error());
            }
        }
        if (slash == std::string_view::npos) {
            return {};
        }
        i = slash + 1;
    }
}

// The directory of a relative path, "" for a bare name.
std::string dir_of(const std::string &path) {
    const std::size_t slash = path.rfind('/');
    if (slash == std::string::npos) {
        return {};
    }
    return path.substr(0, slash);
}

// The absolute path of MEMBER below ROOT, its parent directories created when
// missing (the extraction's arriveInDir). An existing component must be a
// directory; a symlink there is refused rather than followed, as Go's
// extraction opens each parent with O_NOFOLLOW.
std::expected<std::string, IoError> arrive_in_dir(const std::string &root, const std::string &member) {
    const std::string dir = dir_of(member);
    std::string prefix_rel;
    std::size_t i = 0;
    while (i < dir.size()) {
        const std::size_t slash = dir.find('/', i);
        const std::size_t end = slash == std::string::npos ? dir.size() : slash;
        if (!prefix_rel.empty()) {
            prefix_rel.push_back('/');
        }
        prefix_rel.append(dir, i, end - i);
        const std::string prefix = join_path(root, prefix_rel);
        if (::mkdir(prefix.c_str(), 0755) != 0 && errno != EEXIST) {
            return std::unexpected(err_text(errno, "overlay seed: create a member's directory " + prefix + ": " +
                                                      IoError{errno}.to_string()));
        }
        if (auto found = want_directory(prefix, true, "overlay seed: a member's directory"); !found) {
            return std::unexpected(found.error().errno_value == ENOENT
                                       ? err_text(ENOENT, "overlay seed: create a member's directory " + prefix +
                                                              " disappeared while it was extracted")
                                       : found.error());
        }
        i = end + 1;
    }
    return join_path(root, member);
}

// remove a directory's entries without following a symlink into anything
// outside it (find -mindepth 1 -delete).
std::expected<void, IoError> clear_tree(const std::string &dir) {
    DIR *listing = ::opendir(dir.c_str());
    if (listing == nullptr) {
        return std::unexpected(err_text(errno, "overlay seed: read the target directory " + dir + ": " +
                                                  IoError{errno}.to_string()));
    }
    std::vector<std::string> names;
    for (;;) {
        errno = 0;
        const dirent *entry = ::readdir(listing);
        if (entry == nullptr) {
            const int read_errno = errno;
            ::closedir(listing);
            if (read_errno != 0) {
                return std::unexpected(err_text(read_errno, "overlay seed: read the target directory " + dir + ": " +
                                                                 IoError{read_errno}.to_string()));
            }
            break;
        }
        const std::string name(entry->d_name);
        if (name != "." && name != "..") {
            names.push_back(name);
        }
    }
    std::sort(names.begin(), names.end());
    for (const std::string &name : names) {
        const std::string path = join_path(dir, name);
        struct stat st {};
        if (::lstat(path.c_str(), &st) != 0) {
            if (errno == ENOENT) {
                continue;
            }
            return std::unexpected(err_text(errno, "overlay seed: clear the target directory " + path + ": " +
                                                      IoError{errno}.to_string()));
        }
        if (S_ISDIR(st.st_mode)) {
            // A directory the tree holds is a path the snapshot's own seed
            // wrote: moving it aside and removing it keeps read_dir's refusal
            // of anything but a directory out of the path.
            const std::string aside = path + ".cleared-" + std::to_string(::getpid());
            if (::rename(path.c_str(), aside.c_str()) != 0) {
                return std::unexpected(err_text(errno, "overlay seed: clear the target directory " + path + ": " +
                                                          IoError{errno}.to_string()));
            }
            if (auto removed = ovl::sys::stdfs::remove_dir_all(aside); !removed) {
                return std::unexpected(err_text(removed.error(), "overlay seed: clear the target directory " + aside + ": " +
                                                                     ovl::sys::stdfs::io_error_text(removed.error())));
            }
            continue;
        }
        if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
            return std::unexpected(err_text(errno, "overlay seed: clear the target directory " + path + ": " +
                                                      IoError{errno}.to_string()));
        }
    }
    return {};
}

std::expected<void, IoError> write_all(int fd, const char *data, std::size_t n) {
    while (n > 0) {
        const ssize_t wrote = ::write(fd, data, n);
        if (wrote < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(IoError{errno});
        }
        data += wrote;
        n -= static_cast<std::size_t>(wrote);
    }
    return {};
}


struct Member {
    std::string name;
    char typeflag = '0';
    unsigned mode = 0;
    int64_t size = 0;
    int64_t data_at = 0;
    std::string link;

    bool is_dir() const { return typeflag == '5'; }
    bool is_symlink() const { return typeflag == '2'; }
};

// One regular file or symlink into ROOT. The parent directories of its
// cleaned path are created first.
std::expected<void, IoError> extract_member(const std::string &root, const Member &member, const std::string &tar,
                                            const std::string &tar_path) {
    auto cleaned = clean_member(member.name);
    if (!cleaned) {
        return std::unexpected(cleaned.error());
    }
    auto path = arrive_in_dir(root, *cleaned);
    if (!path) {
        return std::unexpected(path.error());
    }
    if (member.is_dir()) {
        if (::mkdir(path->c_str(), 0755) != 0 && errno != EEXIST) {
            return std::unexpected(err_text(errno, "overlay seed: " + tar_path + " holds \"" + member.name +
                                                      "\", which could not be made a directory: " + IoError{errno}.to_string()));
        }
        if (auto found = want_directory(*path, true, "overlay seed: a member's directory"); !found) {
            return std::unexpected(found.error());
        }
        return {}; // its mode is set in the last pass
    }
    if (member.is_symlink()) {
        if (member.link.empty()) {
            // A symlink with no target is not one a base takes; the engine's
            // validator refuses it before this point.
            return std::unexpected(err_text(EINVAL, "overlay seed: " + tar_path + " holds \"" + member.name +
                                                      "\", a symlink with no target"));
        }
        (void)::unlink(path->c_str()); // absent, or the duplicate the engine let through
        if (::symlink(member.link.c_str(), path->c_str()) != 0) {
            return std::unexpected(err_text(errno, "overlay seed: " + tar_path + " holds \"" + member.name +
                                                      "\", whose symlink could not be made at " + *path + ": " +
                                                      IoError{errno}.to_string()));
        }
        return {};
    }
    if (member.size < 0 || static_cast<uint64_t>(member.data_at) + static_cast<uint64_t>(member.size) > tar.size()) {
        return std::unexpected(err_text(EINVAL, "overlay seed: " + tar_path + " holds \"" + member.name +
                                                  "\", whose data runs past the archive"));
    }
    (void)::unlink(path->c_str()); // absent, or the duplicate the engine let through
    const int fd = ::open(path->c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        return std::unexpected(err_text(errno, "overlay seed: " + tar_path + " holds \"" + member.name +
                                                  "\", which could not be written at " + *path + ": " +
                                                  IoError{errno}.to_string()));
    }
    auto wrote = write_all(fd, tar.data() + member.data_at, static_cast<std::size_t>(member.size));
    const int close_errno = ::close(fd) == 0 ? 0 : errno;
    if (!wrote) {
        return std::unexpected(err_text(wrote.error().errno_value, "overlay seed: write the member \"" + member.name +
                                                                        "\": " + wrote.error().to_string()));
    }
    if (close_errno != 0) {
        return std::unexpected(err_text(close_errno, "overlay seed: close the member \"" + member.name + "\": " +
                                                         IoError{close_errno}.to_string()));
    }
    return {};
}

bool zero_header(const char header[512]) {
    for (int i = 0; i < 512; ++i) {
        if (header[i] != 0) {
            return false;
        }
    }
    return true;
}

// Skip N bytes: skipping a member's padding. A short read is the archive's
// unexpected EOF, as the first pass's skip_exact reports it (overlay_base.cpp).
std::expected<void, IoError> skip_exact(int fd, int64_t n) {
    char buf[1 << 16];
    while (n > 0) {
        const std::size_t chunk = static_cast<std::size_t>(std::min<int64_t>(n, static_cast<int64_t>(sizeof buf)));
        const ssize_t got = ::read(fd, buf, chunk);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(IoError{errno});
        }
        if (got == 0) {
            return std::unexpected(err_text(EINVAL, "unexpected EOF"));
        }
        n -= got;
    }
    return {};
}

// Read exactly N bytes; a short read is "unexpected EOF".
std::expected<void, IoError> read_exact(int fd, char *dst, std::size_t n) {
    std::size_t got = 0;
    while (got < n) {
        const ssize_t read = ::read(fd, dst + got, n - got);
        if (read < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected(IoError{errno});
        }
        if (read == 0) {
            return std::unexpected(err_text(EINVAL, "unexpected EOF"));
        }
        got += static_cast<std::size_t>(read);
    }
    return {};
}

// GNU long link and long name bodies: the text before the first NUL.
std::string long_record(std::string_view body) {
    const std::size_t nul = body.find('\0');
    return std::string(nul == std::string_view::npos ? body : body.substr(0, nul));
}

// Every file and directory below ROOT, relative to it, sorted (the mode pass).
void collect_tree(const std::string &root, const std::string &rel, std::vector<std::string> &out) {
    DIR *listing = ::opendir(rel.empty() ? root.c_str() : join_path(root, rel).c_str());
    if (listing == nullptr) {
        return;
    }
    std::vector<std::string> names;
    while (const dirent *entry = ::readdir(listing)) {
        const std::string name(entry->d_name);
        if (name != "." && name != "..") {
            names.push_back(name);
        }
    }
    ::closedir(listing);
    std::sort(names.begin(), names.end());
    for (const std::string &name : names) {
        const std::string child = rel.empty() ? name : rel + "/" + name;
        struct stat st {};
        if (::lstat(join_path(root, child).c_str(), &st) != 0 || S_ISLNK(st.st_mode)) {
            continue;
        }
        out.push_back(child);
        if (S_ISDIR(st.st_mode)) {
            collect_tree(root, child, out);
        }
    }
}

// Go's newID (ops.go): 16 bytes of crypto/rand as 32 lowercase hex digits.
std::expected<std::string, std::string> new_id() {
    auto random = ovl::sys::stdfs::open("/dev/urandom", O_RDONLY, 0);
    if (!random) {
        return std::unexpected("overlay seed: open /dev/urandom: " + ovl::sys::stdfs::io_error_text(random.error()));
    }
    unsigned char bytes[16];
    std::size_t filled = 0;
    while (filled < sizeof bytes) {
        const ssize_t n = ::read(random->as_raw_fd(), bytes + filled, sizeof bytes - filled);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return std::unexpected("overlay seed: read /dev/urandom: " + IoError{errno}.to_string());
        }
        if (n == 0) {
            return std::unexpected("overlay seed: read /dev/urandom: " + IoError{EIO}.to_string());
        }
        filled += static_cast<std::size_t>(n);
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(32);
    for (unsigned char b : bytes) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0xf]);
    }
    return out;
}

std::expected<void, IoError> seed(SnapshotStore &store, const OverlayConfig &cfg, const OverlayProject &project,
                                  std::string_view key, int64_t n, std::string_view sha256_hex, unsigned owner) {
    const std::string what = "seed version " + std::string(key) + " of project " + project.name;
    // Go's overlaySeed reuses a committed snapshot only when <N>.seeded proves
    // it is THIS tar (overlaySeededFrom); a snapshot without the marker, or
    // one another sha names, is this attempt's to remove.
    auto info = store.stat(key);
    if (info && info->kind == SnapKind::Committed) {
        if (!sha256_hex.empty() && overlay_seeded_from(cfg, project.name, n, sha256_hex)) {
            return {};
        }
        // Not proven: remove and seed again. Its lower layers, never
        // extracted, cannot carry a member the new tar dropped.
        if (info->parent.empty()) {
            if (auto removed = store.remove(key); !removed) {
                return std::unexpected(err_text(removed.error().errno_value,
                                                what + ": a snapshot of another input is there and was not removed: " +
                                                    removed.error().text));
            }
        } else {
            // The version's parent is a lower layer this slice does not
            // flatten: remove keeps the committed upper as a lower, so the
            // new tree would sit over the old one.
            return std::unexpected(err_text(EBUSY, what + ": a snapshot of another input is there with the lower " +
                                                       info->parent + ", and removing it keeps that lower; a seed over " +
                                                       "it would show the members the new tar dropped"));
        }
    }
    const std::string tar_path = overlay_tar_path(cfg, project.name, n);
    auto opened = ovl::sys::stdfs::open(tar_path, O_RDONLY | O_CLOEXEC, 0);
    if (!opened) {
        return std::unexpected(err_text(opened.error(), what + " from " + tar_path + ": " +
                                                            IoError{opened.error()}.to_string()));
    }
    const int tar_fd = opened->as_raw_fd();
    // The members in one pass (Go's Next; what validate_overlay_tar reads),
    // then the seed pass: each header classified, each member extracted, the
    // fat32 boundaries checked inside each header. Types are decided before a
    // member's bytes are read, as Go's Next returns the header first.
    auto members = read_tar_members_fd(tar_fd);
    if (!members) {
        return std::unexpected(members.error());
    }
    for (const TarMember &member : *members) {
        if (member.typeflag != '0' && member.typeflag != '5' && member.typeflag != '2') {
            return std::unexpected(err_text(EINVAL, "overlay seed: " + tar_path + " holds \"" + member.name +
                                                      "\", which is not a regular file, a directory or a symlink; a base takes only those"));
        }
    }
    // The target: the project path below the working directory when it is
    // relative, the path itself when absolute.
    std::string target;
    if (!project.path.empty() && project.path.front() == '/') {
        target = project.path;
    } else {
        const std::string here = cwd();
        if (here.empty()) {
            return std::unexpected(err_text(errno, what + ": working directory: " + IoError{errno}.to_string()));
        }
        target = project.path.empty() ? here : join_path(here, project.path);
    }
    if (auto made = mkdir_p(target, kOverlaySeedDirMode, "overlay seed: create the target directory"); !made) {
        return std::unexpected(made.error());
    }
    // Go's overlaySeed runs the extraction through `run -commit`, which
    // prepares its active snapshot as "build-"+id (publication.go runBuild:
    // id := newID(); active := "build-" + id) and commits KEY over it. The
    // same form here: the lock sweep and the GC treat build-<32 lowercase hex>
    // as a managed transient, "seed-"+key as a name of nobody's.
    auto id = new_id();
    if (!id) {
        return std::unexpected(err_text(EIO, what + ": " + id.error()));
    }
    const std::string active = "build-" + *id;
    // The version is a snapshot of its own, not a layer over the version
    // before it: no parent (Go's overlaySeed calls run -commit with KEY alone).
    if (cfg.info) {
        // overlaySeed invokes `run -commit`; run's admission logs this before
        // publication.go's build lifecycle records.
        cfg.info("automatic maintenance",
                 {Attr::str("reason", "scheduled"), Attr::str("where", "background")});
        cfg.info("preparing build", {Attr::str("build", active), Attr::str("parent", ""), Attr::str("layer", "")});
    }
    auto prepared = store.prepare(active, "");
    if (!prepared) {
        return std::unexpected(err_text(prepared.error().errno_value, what + ": prepare the snapshot: " +
                                                                           prepared.error().text));
    }
    if (cfg.info) {
        cfg.info("build prepared", {Attr::str("build", active), Attr::str("parent", ""), Attr::str("layer", ""),
                                    Attr::str("commit", std::string(key))});
    }
    // The snapshot's own tree: snapshots/<id>/fs, the upper the commit measures.
    std::string upper;
    for (const SnapMount &mount : *prepared) {
        if (mount.type == "bind" && !mount.source.empty()) {
            upper = mount.source;
            break;
        }
    }
    if (upper.empty()) {
        (void)store.remove(active);
        return std::unexpected(err_text(EINVAL, what + ": the prepared snapshot has no bind mount naming its tree"));
    }
    // Nothing committed is left on a failure: the active snapshot is removed
    // before the commit and the committed one after it.
    bool committed = false;
    auto fail = [&](IoError error) -> std::expected<void, IoError> {
        auto removed = store.remove(committed ? key : active);
        if (!removed && !removed.error().is_not_found()) {
            return std::unexpected(err_text(error.errno_value, error.to_string() + "; and the " +
                                                                  (committed ? "committed" : "active") +
                                                                  " snapshot was not removed: " + removed.error().text));
        }
        return std::unexpected(error);
    };
    if (auto cleared = clear_tree(upper); !cleared) {
        return fail(cleared.error());
    }
    // The seed pass re-reads the archive from its start.
    if (::lseek(tar_fd, 0, SEEK_SET) != 0) {
        return fail(err_text(errno, what + ": rewind the tar " + tar_path + ": " + IoError{errno}.to_string()));
    }
    std::vector<std::pair<std::string, unsigned>> modes;
    std::optional<std::string> long_link;
    std::optional<std::string> long_name;
    for (;;) {
        char header[512];
        std::size_t got = 0;
        while (got < 512) {
            const ssize_t read = ::read(tar_fd, header + got, 512 - got);
            if (read < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return fail(err_text(errno, what + ": read the tar " + tar_path + ": " + IoError{errno}.to_string()));
            }
            if (read == 0) {
                return fail(err_text(EINVAL, what + ": the tar " + tar_path + ": unexpected EOF"));
            }
            got += static_cast<std::size_t>(read);
        }
        if (zero_header(header)) {
            break;
        }
        const char typeflag = header[156] == '\0' ? '0' : header[156];
        // The header's size field; read_tar_members_fd parsed the same field
        // and refused an invalid one before this pass.
        const int64_t size_field = tar_member_header(header, std::nullopt).size;
        if (typeflag == 'x' || typeflag == 'X' || typeflag == 'L' || typeflag == 'K') {
            // A pax or long-name body is a member-adjacent record: read as
            // a file would be (Go's readSpecialFile caps it at 1 MiB).
            if (size_field > (1 << 20)) {
                return fail(err_text(EINVAL, what + ": the tar " + tar_path + ": extended header too large"));
            }
            std::string body(static_cast<std::size_t>(size_field), '\0');
            if (auto read = read_exact(tar_fd, body.data(), body.size()); !read) {
                return fail(read.error());
            }
            if (auto skipped = skip_exact(tar_fd, (512 - (size_field % 512)) % 512); !skipped) {
                return fail(skipped.error());
            }
            if (typeflag == 'L') {
                long_name = long_record(body);
            } else if (typeflag == 'K') {
                long_link = long_record(body);
            }
            // 'x'/'X' pax records rename nothing this slice acts on: the
            // engine's validation read them with the same parser, and a
            // member's extracted name is the one it then checked.
            continue;
        }
        const TarHeader member = tar_member_header(header, long_link);
        long_link.reset();
        long_name.reset();
        std::string data;
        if (member.member.typeflag == '0') {
            data.resize(static_cast<std::size_t>(member.size));
            if (auto read = read_exact(tar_fd, data.data(), data.size()); !read) {
                return fail(read.error());
            }
        }
        if (auto skipped = skip_exact(tar_fd, (512 - (member.size % 512)) % 512); !skipped) {
            return fail(skipped.error());
        }
        Member to_extract;
        to_extract.name = member.member.name;
        to_extract.typeflag = member.member.typeflag;
        to_extract.mode = member.mode;
        to_extract.size = member.size;
        to_extract.data_at = 0;
        to_extract.link = member.link;
        if (auto extracted = extract_member(upper, to_extract, data, tar_path); !extracted) {
            return fail(extracted.error());
        }
        auto cleaned = clean_member(to_extract.name);
        if (!cleaned) {
            return fail(cleaned.error());
        }
        modes.emplace_back(*cleaned, to_extract.mode);
    }
    // Ownership of the extractor: tar --no-same-owner makes every member
    // belong to the user running it.
    if (owner != 0 && ::geteuid() == 0) {
        std::vector<std::string> tree;
        collect_tree(upper, "", tree);
        for (const std::string &rel : tree) {
            if (::lchown(join_path(upper, rel).c_str(), static_cast<uid_t>(owner), static_cast<gid_t>(owner)) != 0) {
                return fail(err_text(errno, what + ": give " + join_path(upper, rel) + " to uid " +
                                                std::to_string(owner) + ": " + IoError{errno}.to_string()));
            }
        }
    }
    // The modes last and deepest first, so a directory the tar names 0500 is
    // written into before it closes.
    std::stable_sort(modes.begin(), modes.end(), [](const auto &a, const auto &b) {
        const auto depth = [](const std::string &path) { return static_cast<int>(std::count(path.begin(), path.end(), '/')); };
        if (depth(a.first) != depth(b.first)) {
            return depth(a.first) > depth(b.first);
        }
        return a.first < b.first;
    });
    for (const auto & [rel, mode] : modes) {
        struct stat st {};
        const std::string path = join_path(upper, rel);
        if (::lstat(path.c_str(), &st) != 0) {
            if (errno == ENOENT) {
                continue; // a parent's mode was set first, the child is gone: nothing to carry
            }
            return fail(err_text(errno, what + ": stat " + path + ": " + IoError{errno}.to_string()));
        }
        const mode_t want = S_ISLNK(st.st_mode) ? 0777 : static_cast<mode_t>(mode & 07777);
        if ((st.st_mode & 07777) != want && (S_ISLNK(st.st_mode) ? ::lchown(path.c_str(), static_cast<uid_t>(-1), static_cast<gid_t>(-1))
                                                                : ::chmod(path.c_str(), want)) != 0) {
            return fail(err_text(errno, what + ": set the mode of " + path + ": " + IoError{errno}.to_string()));
        }
    }
    if (auto committed = store.commit(key, active); !committed) {
        return fail(err_text(committed.error().errno_value, what + ": commit the snapshot: " + committed.error().text));
    }
    // Marked before the measurement below: from here a failure removes the
    // snapshot this call committed, so nothing it validated is left committed.
    committed = true;
    if (cfg.info) {
        cfg.info("snapshot committed", {Attr::str("build", active), Attr::str("snapshot", std::string(key)),
                                        Attr::str("parent", "")});
    }
    // The commit stores the tree's usage; a committed snapshot without it
    // fails usage, and the version is then a committed tree the next attempt
    // finds under KEY. Measured against the extraction, not assumed.
    auto usage = store.usage(key);
    if (!usage) {
        return fail(err_text(usage.error().errno_value, what + ": the committed snapshot has no usage: " +
                                                            usage.error().text));
    }
    return {};
}

} // namespace

OverlaySeedFn fill_overlay_seed(SnapshotStore &store, const OverlayConfig &cfg, unsigned owner) {
    return [&store, &cfg, owner](const OverlayProject &project, std::string_view key, int64_t n,
                                 std::string_view sha256_hex) {
        return seed(store, cfg, project, key, n, sha256_hex, owner);
    };
}

} // namespace ws

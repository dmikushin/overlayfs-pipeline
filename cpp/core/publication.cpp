// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine/publication.go countAdmission (127-153) and
// publishHead (502-523). Neither contains a killPoint or storeKillPoint call in
// Go; the atomic writes both do go through writeAtomic, whose atomic-temp hooks
// are already exported from atomic_write.cpp.

#include "core/publication.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <string>

#include "core/archive_transient.hpp"
#include "core/control_protocol.hpp"
#include "core/killpoint.hpp"
#include "core/lock.hpp"
#include "core/mount_worker.hpp"
#include "core/path_util.hpp"
#include "core/project_claim.hpp"
#include "core/snapshot_chain.hpp"
#include "core/snapstore.hpp"
#include "core/sysx.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

// Go's strconv.Atoi of a trimmed decimal: optional sign, then digits, and the
// int64 range. atoiFile (ops.go:365-376) also wants the value non-negative;
// ok=false is its valid=false, an err=true return is a filesystem error.
std::expected<std::int64_t, IoError> atoi_file(std::string_view path, bool &ok) {
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (!data) {
        if (data.error() == ENOENT) {
            ok = true;
            return std::int64_t{0};
        }
        return std::unexpected(IoError{data.error()});
    }
    const std::string text = trim_space(*data);
    ok = false;
    std::size_t i = 0;
    bool negative = false;
    if (i < text.size() && (text[i] == '+' || text[i] == '-')) {
        negative = text[i] == '-';
        ++i;
    }
    if (i == text.size()) {
        return std::int64_t{0};
    }
    std::int64_t value = 0;
    for (; i < text.size(); ++i) {
        const char c = text[i];
        if (c < '0' || c > '9') {
            return std::int64_t{0};
        }
        const int digit = c - '0';
        if (value > (INT64_MAX - digit) / 10) {
            return std::int64_t{0}; // out of range: Atoi's error, so invalid
        }
        value = value * 10 + digit;
    }
    // atoiFile reads "-0" as 0 and any other negative as invalid.
    ok = !negative || value == 0;
    return value;
}

// quoting is Go's %q for the two generation names of the stale refusal.
//
// A name Go admits is printable ASCII without '"' or '\\' (checkName allows only
// [A-Za-z0-9._-]), so %q prints it as a JSON-quoted string and nothing else can
// be said about a name the engine produces. The empty expectation is Go's
// `""`. This port used to carry a non-ASCII escaping branch said to differ from
// Go's %#U form; that claim was wrong (Go's %q prints "café" as "café"), and a
// name outside the allowed set cannot reach this sentence, so the branch is
// gone rather than corrected.
std::string quoting(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 2);
    out.push_back('"');
    out.append(value);
    out.push_back('"');
    return out;
}

} // namespace

std::string locks_dir(std::string_view state) { return join_path(state, "locks"); }
std::string admissions_path(std::string_view state) { return join_path(state, "admissions"); }
std::string head_path(std::string_view state) { return join_path(state, "head"); }
std::string publish_lock_path(std::string_view state) { return join_path(state, "publish.lock"); }

std::expected<std::string, IoError> read_head(std::string_view state) {
    const std::string path = head_path(state);
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (!data) {
        if (data.error() == ENOENT) {
            return std::string();
        }
        return std::unexpected(
            IoError{data.error(), "read generation head: " + ovl::sys::stdfs::io_error_text(data.error())});
    }
    const std::string head = trim_space(*data);
    if (head.empty()) {
        return std::unexpected(
            IoError{0, "generation head file " + path +
                           " is empty; restore it with `restore -head` or remove it to reseed"});
    }
    return head;
}

std::expected<void, IoError> check_snapshot_name(std::string_view kind, std::string_view name) {
    const bool first = !name.empty() && ((name.front() >= 'A' && name.front() <= 'Z') ||
                                         (name.front() >= 'a' && name.front() <= 'z') ||
                                         (name.front() >= '0' && name.front() <= '9'));
    const bool body = name.size() <= 201 && std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
    });
    const auto managed = [](std::string_view value) {
        for (const std::string_view prefix : {"build-", "ckpt-", "arch-", "rest-"}) {
            if (!value.starts_with(prefix) || value.size() < prefix.size() + 32) {
                continue;
            }
            const std::string_view id = value.substr(prefix.size(), 32);
            if (std::all_of(id.begin(), id.end(), [](char c) {
                    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                })) {
                return true;
            }
        }
        return false;
    };
    if (!first || !body || managed(name)) {
        return std::unexpected(IoError{EINVAL, std::string(kind) + " " + go_quote(clip_client(name)) +
                                                  " must match ^[A-Za-z0-9][A-Za-z0-9._-]{0,200}$ and must not use a managed prefix (build-, ckpt-, arch-, rest-)"});
    }
    return {};
}

std::expected<BuildResolution, IoError> resolve_build(SnapshotStore &store, std::string_view name,
                                                       std::string_view parent, int checkpoint_depth) {
    auto destination = store.stat(name);
    if (destination) {
        return std::unexpected(IoError{EEXIST, "snapshot \"" + std::string(name) + "\" already exists; refusing to run build"});
    }
    if (!destination.error().is_not_found()) {
        return std::unexpected(IoError{destination.error().errno_value, "inspect destination \"" + std::string(name) +
                                                                    "\": " + destination.error().text});
    }
    BuildResolution out;
    out.parent = parent;
    int depth = 0;
    if (!parent.empty()) {
        const std::string flat = "flat-" + std::string(parent);
        auto checkpoint = store.stat(flat);
        if (checkpoint) {
            if (checkpoint->kind != SnapKind::Committed || !checkpoint->parent.empty()) {
                return std::unexpected(IoError{0, "invalid checkpoint \"" + flat + "\""});
            }
            out.physical = flat;
            depth = 1;
        } else if (!checkpoint.error().is_not_found()) {
            return std::unexpected(IoError{checkpoint.error().errno_value, "inspect checkpoint \"" + flat +
                                                                         "\": " + checkpoint.error().text});
        }
    }
    if (out.physical.empty()) {
        for (std::string key(parent); !key.empty(); ++depth) {
            auto info = store.stat(key);
            if (!info) {
                return std::unexpected(IoError{info.error().errno_value, "inspect parent \"" + key + "\": " + info.error().text});
            }
            if (info->kind != SnapKind::Committed) {
                return std::unexpected(IoError{0, "parent \"" + key + "\" is not committed"});
            }
            key = info->parent;
        }
        out.physical = parent;
    }
    if (depth >= checkpoint_depth) {
        out.physical.clear();
        out.compact = true;
    }
    return out;
}

std::expected<std::vector<SnapMount>, IoError> checkpoint_fork_mounts(std::vector<SnapMount> mounts) {
    for (SnapMount &mount : mounts) {
        if (mount.type != "overlay") {
            continue;
        }
        std::vector<std::string> options;
        bool has_lower = false;
        for (const std::string &option : mount.options) {
            if (option.starts_with("lowerdir=") || option.starts_with("upperdir=") || option.starts_with("workdir=")) {
                options.push_back(option);
                has_lower = has_lower || option.starts_with("lowerdir=");
            }
        }
        if (!has_lower) {
            return std::unexpected(IoError{EINVAL, "verification folder: an overlay mount without lowerdir"});
        }
        options.push_back("verify_cost");
        mount.type = "fuse-overlayfs-fork";
        mount.source = WS_FUSE_BIN;
        mount.options = std::move(options);
    }
    return mounts;
}

std::string mount_json(const std::vector<SnapMount> &mounts) {
    std::string out{"["};
    for (std::size_t i = 0; i < mounts.size(); ++i) {
        if (i != 0) {
            out.push_back(',');
        }
        out += marshal_mount(mounts[i]);
    }
    out.push_back(']');
    return out;
}

std::expected<std::string, IoError> checkpoint_snapshot(const Layout &layout, SnapshotStore &store,
                                                         const ArchiveAdmissionConfig &admission,
                                                         const ArchiveHeadroom &headroom, std::string_view view,
                                                         std::string_view parent,
                                                         std::chrono::milliseconds lock_timeout) {
    const std::string name = "flat-" + std::string(parent);
    if (auto made = mkdir_all_0700(locks_dir(layout.state)); !made) {
        return std::unexpected(made.error());
    }
    auto checkpoint_lock = lock_verified(join_path(locks_dir(layout.state), name + ".lock"), LockMode::Exclusive,
                                         lock_timeout, "checkpoint " + name);
    if (!checkpoint_lock) {
        return std::unexpected(checkpoint_lock.error());
    }
    auto transient = ArchiveTransient::create(layout, store, "ckpt", lock_timeout);
    if (!transient) {
        return std::unexpected(transient.error());
    }
    auto maint = lock_maintenance_shared(layout, lock_timeout);
    if (!maint) {
        return std::unexpected(maint.error());
    }
    auto source = snapshot_depth(store, parent);
    if (!source) {
        return std::unexpected(source.error());
    }
    if (source->depth == 1) {
        return source->source;
    }
    auto need = chain_usage(store, source->source);
    if (!need) {
        return std::unexpected(need.error());
    }
    if (const std::string shortfall = archive_shortfall(headroom, admission, *need); !shortfall.empty()) {
        return std::unexpected(IoError{0, "checkpoint of \"" + std::string(parent) + "\" (" +
                                              std::to_string(source->depth) + " layers, up to " +
                                              std::to_string(*need) + " bytes) refused: " + shortfall});
    }
    auto source_mounts = store.view(transient->id() + "-view", source->source);
    if (!source_mounts) {
        return std::unexpected(IoError{source_mounts.error().errno_value, source_mounts.error().text});
    }
    transient->track(transient->id() + "-view");
    auto root_mounts = store.prepare(transient->id() + "-root", "");
    if (!root_mounts) {
        return std::unexpected(IoError{root_mounts.error().errno_value, root_mounts.error().text});
    }
    transient->track(transient->id() + "-root");
    maint->reset();
    auto forked = checkpoint_fork_mounts(std::move(*source_mounts));
    if (!forked) {
        return std::unexpected(forked.error());
    }
    char executable[4096];
    const ssize_t executable_len = ::readlink("/proc/self/exe", executable, sizeof(executable) - 1);
    if (executable_len <= 0 || executable_len >= static_cast<ssize_t>(sizeof(executable) - 1)) {
        return std::unexpected(IoError{errno, "checkpoint: readlink /proc/self/exe: " + go_errno_text(errno)});
    }
    executable[executable_len] = '\0';
    const int status = run_mount_worker(transient->mountpoint(), *root_mounts,
                                        {executable, "mount-worker", std::string(view), mount_json(*forked), "null",
                                         "cp", "-a", "--", std::string(view) + "/.", transient->mountpoint()},
                                        transient->lease_fd());
    if (status != 0) {
        return std::unexpected(IoError{status, "copy merged snapshot: exit status " + std::to_string(status)});
    }
    maint = lock_maintenance_shared(layout, lock_timeout);
    if (!maint) {
        return std::unexpected(maint.error());
    }
    if (auto committed = store.commit(name, transient->id() + "-root"); !committed) {
        return std::unexpected(IoError{committed.error().errno_value,
                                       "commit checkpoint \"" + name + "\": " + committed.error().text});
    }
    transient->forget(transient->id() + "-root");
    note("INFO", "compacted parent=" + std::string(parent) + " layers=" + std::to_string(source->depth) +
                     " checkpoint=" + name + " bytes_bound=" + std::to_string(*need));
    return name;
}

std::expected<bool, IoError> count_admission(std::string_view state, int maintenance_every,
                                             std::chrono::milliseconds lock_timeout) {
    if (maintenance_every < 1) {
        return std::unexpected(IoError{0, "maintenance_every must be at least 1"});
    }
    const std::string dir = locks_dir(state);
    if (auto made = mkdir_all_0700(dir); !made) {
        return std::unexpected(made.error());
    }
    const std::string lock_path = join_path(dir, "admission.lock");
    auto opened = ovl::sys::stdfs::open(lock_path, O_CREAT | O_RDWR, 0600);
    if (!opened) {
        return std::unexpected(IoError{opened.error(),
                                       "admission: open counter lock: " +
                                           ovl::sys::stdfs::io_error_text(opened.error())});
    }
    const int fd = opened->as_raw_fd();
    if (auto locked = lock_within(fd, LockMode::Exclusive, lock_timeout, "admission counter", lock_path);
        !locked) {
        return std::unexpected(locked.error());
    }
    const std::string path = admissions_path(state);
    bool valid = false;
    auto read = atoi_file(path, valid);
    if (!read) {
        return std::unexpected(
            IoError{read.error().errno_value, "admission: read counter: " + read.error().to_string()});
    }
    std::int64_t count = *read;
    if (!valid) {
        note("WARN", "invalid admission counter; resetting and scheduling maintenance path=" + path);
        count = 0;
    }
    const bool due = count % maintenance_every == 0;
    // Go's (count + 1) % every. Go's int addition wraps, so at MaxInt64 the
    // sum is MinInt64, and Go's % is truncated toward zero and keeps the
    // dividend's sign: MinInt64 % 10 == -8. C++ int + 1 is undefined at
    // MaxInt64, so only the addition is unsigned (modulo 2^64) and cast back to
    // the value Go's two's complement holds; the % after the cast is C++'s,
    // which truncates the same way.
    const std::int64_t sum = static_cast<std::int64_t>(static_cast<std::uint64_t>(count) + 1);
    const std::int64_t next = sum % maintenance_every;
    // fmt.Sprintln((count+1)%EVERY), which writeAtomic is given: with one
    // operand that is "N\n" (Sprintln's space is only BETWEEN operands), the
    // same bytes as fmt.Sprint plus a newline.
    const std::string line = std::to_string(next) + "\n";
    if (auto wrote = atomic_write(path, line); !wrote) {
        return std::unexpected(
            IoError{wrote.error().errno_value, "admission: write counter: " + wrote.error().to_string()});
    }
    return due;
}

std::expected<void, IoError> request_maintenance(std::string_view state) {
    const std::string path = join_path(state, "maintenance.request");
    // maintenance.go:touch: first try Chtimes, then OpenFile(O_CREATE|O_WRONLY,
    // 0600). Do not write a payload: the Go request is an inode and its mtime.
    if (::utimensat(AT_FDCWD, path.c_str(), nullptr, 0) == 0) {
        return {};
    }
    auto opened = ovl::sys::stdfs::open(path, O_CREAT | O_WRONLY, 0600);
    if (!opened) {
        return std::unexpected(IoError{opened.error(), "automatic maintenance: touch " + path + ": " +
                                                         ovl::sys::stdfs::io_error_text(opened.error())});
    }
    return {};
}

std::expected<void, IoError> publish_head(std::string_view state, std::string_view expected,
                                          std::string_view next) {
    const std::string lock_path = publish_lock_path(state);
    auto opened = ovl::sys::stdfs::open(lock_path, O_CREAT | O_RDWR, 0600);
    if (!opened) {
        return std::unexpected(IoError{opened.error()});
    }
    // Go: unix.Flock(int(lock.Fd()), LOCK_EX), waited for without a bound. A
    // timeout here would turn a slow holder into a refusal Go never produces;
    // EINTR is the only retry, because the loop running again is that retry.
    const int fd = opened->as_raw_fd();
    while (::flock(fd, LOCK_EX) != 0) {
        const int lock_errno = errno;
        if (lock_errno == EINTR) {
            continue;
        }
        return std::unexpected(
            IoError{lock_errno, "lock publication: " + ovl::sys::stdfs::io_error_text(lock_errno)});
    }
    auto current = read_head(state);
    if (!current) {
        return std::unexpected(current.error());
    }
    // Testhook: widens the window between this read and the write below, so
    // that ConcurrentPublishKeepsOneWinner sees the lost update the flock
    // prevents. Inside the lock on purpose: a delay outside it would also be
    // observed without a lock. It is empty in the release.
    testhook::publish_delay();
    if (*current != expected) {
        return std::unexpected(IoError{0, std::string(kStaleHead) + ": built on " + quoting(expected) +
                                              ", head is " + quoting(*current) + "; " + quoting(next) +
                                              " was not published"});
    }
    std::string bytes(next);
    bytes.push_back('\n');
    if (auto wrote = atomic_write(head_path(state), bytes); !wrote) {
        return std::unexpected(IoError{wrote.error().errno_value,
                                       "publish " + quoting(next) + ": " + wrote.error().to_string()});
    }
    return {};
}

} // namespace ws

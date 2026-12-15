// SPDX-License-Identifier: GPL-2.0-or-later
//
// See commands.hpp. The request child is this process: stdout and stderr are
// the descriptors the client sent, and the exit code is the reply's exit.

#include "core/commands.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "core/audit.hpp"
#include "core/control_config.hpp"
#include "core/control_protocol.hpp"
#include "core/control_sweep.hpp"
#include "core/folder_restore_state.hpp"
#include "core/gc_sweep.hpp"
#include "core/git_source.hpp"
#include "core/gc_plan.hpp"
#include "core/identity.hpp"
#include "core/journal.hpp"
#include "core/json_go.hpp"
#include "core/killpoint.hpp"
#include "core/overlay_base.hpp"
#include "core/path_util.hpp"
#include "core/project.hpp"
#include "core/project_claim.hpp"
#include "core/runtime_state.hpp"
#include "core/store_loss.hpp"
#include "core/snapstore.hpp"
#include "core/space_ledger.hpp"
#include "core/space_loop.hpp"
#include "core/sysx.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/stdfs.hpp"

namespace ws::commands {
namespace {

constexpr int kReserveSpares = 4;
constexpr int64_t kReserveSpareBytes = 64 << 10;
// The error the Go dispatch would return for the running command; its text
// is the message of the deferred func's record (request_main, below).
std::string g_last_error;

constexpr std::string_view kConfigEnv = "BUILD_SNAPSHOTTER_CONFIG";
// init's defaults (config.go:431-433): log_keep 4, log_max_bytes 16 MiB.
constexpr int kDefaultLogKeep = 4;
constexpr int64_t kDefaultLogMaxBytes = 16LL << 20;
// exitUsage and exitFailure of main.go: a refusal this program states is a
// usage error (exit 2); anything else that fails is exit 1.
constexpr int kExitUsage = 2;
constexpr int kExitFailure = 1;
constexpr int kExitTemporary = 75;

// g_recorded: the record of this process's failure has been written already
// (usage_error, or main.go's audit.recorded state for a usage error: Go's
// flushClient then only exits), so request_main writes none for it.
bool g_recorded = false;

// logger.Error(err, "exit", code): main.go's deferred func, the record on the
// client's stderr in slog's text format and in the audit log in slog's JSON
// format, appended before it returns as flushAudit appends before Go's
// process ends.
void log_error(int exit_code);

void write_fd(int fd, std::string_view bytes) {
    while (!bytes.empty()) {
        auto n = ovl::sys::write(fd, bytes);
        if (!n || *n == 0) {
            return;
        }
        bytes.remove_prefix(*n);
    }
}

std::string read_file(std::string_view path, bool *missing) {
    if (missing != nullptr) {
        *missing = false;
    }
    auto bytes = ovl::sys::stdfs::read(path);
    if (!bytes) {
        if (missing != nullptr && bytes.error() == ENOENT) {
            *missing = true;
        }
        return {};
    }
    return std::string(bytes->begin(), bytes->end());
}

int64_t json_int(const json::Value *field, int64_t fallback) {
    if (field == nullptr || field->kind() != json::Value::Kind::Int) {
        return fallback;
    }
    return field->integer();
}

std::string json_string(const json::Value *field) {
    if (field == nullptr || field->kind() != json::Value::Kind::String) {
        return {};
    }
    return field->str();
}

bool has_flag(const std::vector<std::string> &args, std::string_view name) {
    return std::find(args.begin(), args.end(), name) != args.end();
}

json::Value sorted_object(std::vector<std::pair<std::string, json::Value>> fields) {
    std::sort(fields.begin(), fields.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    return json::Value::object(std::move(fields));
}

void add(std::vector<std::pair<std::string, json::Value>> &fields, std::string key, json::Value value) {
    fields.emplace_back(std::move(key), std::move(value));
}

// atoiFile: a missing file is 0, valid. A non-numeric body is the parsed
// prefix's failure: valid is false, err is nil.
bool atoi_file(std::string_view path, int &count, bool &valid) {
    bool missing = false;
    const std::string data = read_file(path, &missing);
    if (missing) {
        count = 0;
        valid = true;
        return true;
    }
    if (data.empty() && !missing) {
        // Unreadable, or empty. Empty is Atoi failure: valid false, err nil.
        auto st = ovl::sys::stdfs::symlink_metadata(path);
        if (!st) {
            return false;
        }
    }
    const std::string text = trim_space(data);
    int value = 0;
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    valid = parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && value >= 0;
    count = valid ? value : 0;
    return true;
}

// readHead (publication.go): the head file's trimmed text. A missing file is
// empty without error; an empty (or whitespace-only) one is the Go sentence;
// any other text is returned as it is, whatever it holds.
std::expected<std::string, std::string> read_head(const EngineConfig &cfg) {
    bool missing = false;
    const std::string path = join_path(cfg.state, "head");
    const std::string data = read_file(path, &missing);
    if (missing) {
        return std::string{};
    }
    const std::string head = trim_space(data);
    if (head.empty()) {
        return std::unexpected("generation head file " + path +
                               " is empty; restore it with `restore -head` or remove it to reseed");
    }
    return head;
}

struct ReserveState {
    std::string dir;
    int spares = 0;
    int want = kReserveSpares;
    int64_t free_bytes = 0;
    std::vector<std::string> missing;
    std::vector<std::string> short_files;
    bool counter = false;
    bool ok = false;
};

int64_t blocks_bytes(const struct stat &st) { return static_cast<int64_t>(st.st_blocks) * 512; }

ReserveState read_reserve(const std::string &dir) {
    ReserveState st;
    st.dir = dir;
    auto check = [&](const std::string &name, int64_t size) -> int64_t {
        auto meta = ovl::sys::stdfs::symlink_metadata(join_path(dir, name));
        if (!meta) {
            st.missing.push_back(name);
            return -1;
        }
        const int64_t got = blocks_bytes(*meta);
        if (got < size) {
            st.short_files.push_back(name + ":" + std::to_string(got) + "/" + std::to_string(size));
        }
        return got;
    };
    for (int i = 0; i < kReserveSpares; ++i) {
        const int64_t got = check("spare-" + std::to_string(i), kReserveSpareBytes);
        if (got >= 0) {
            st.free_bytes += got;
            if (got >= kReserveSpareBytes) {
                ++st.spares;
            }
        }
    }
    st.counter = check(std::string(kReserveCounter), kReserveCounterBytes) >= 0;
    st.ok = st.missing.empty() && st.short_files.empty();
    return st;
}

json::Value reserve_json(const ReserveState &st) {
    std::vector<std::pair<std::string, json::Value>> fields;
    add(fields, "dir", json::Value::string(st.dir));
    add(fields, "spares", json::Value::integer(st.spares));
    add(fields, "want", json::Value::integer(st.want));
    add(fields, "free_bytes", json::Value::integer(st.free_bytes));
    if (!st.missing.empty()) {
        add(fields, "missing", json::Value::strings(st.missing));
    }
    if (!st.short_files.empty()) {
        add(fields, "short", json::Value::strings(st.short_files));
    }
    add(fields, "counter", json::Value::boolean(st.counter));
    add(fields, "ok", json::Value::boolean(st.ok));
    return sorted_object(std::move(fields));
}

std::vector<std::string> project_names(const EngineConfig &cfg, std::string &error) {
    std::vector<std::string> names;
    if (cfg.projects.empty()) {
        return names;
    }
    auto entries = ovl::sys::stdfs::read_dir(cfg.projects);
    if (!entries) {
        if (entries.error() == ENOENT) {
            return names;
        }
        error = "list projects: " + ovl::sys::stdfs::io_error_text(entries.error());
        return names;
    }
    constexpr std::string_view kSuffix = ".json";
    for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
        if (!entry.ok() || !S_ISREG(entry.metadata->st_mode)) {
            continue;
        }
        const std::string &name = entry.name;
        if (name.size() <= kSuffix.size() ||
            name.compare(name.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
            continue;
        }
        names.push_back(name.substr(0, name.size() - kSuffix.size()));
    }
    std::sort(names.begin(), names.end());
    return names;
}

int count_dir(std::string_view path, bool &ok) {
    auto entries = ovl::sys::stdfs::read_dir(path);
    if (!entries) {
        ok = false;
        return 0;
    }
    ok = true;
    return static_cast<int>(entries->size());
}

bool held_read_only(const std::string &path) {
    auto fd = ovl::sys::stdfs::open(path, O_RDONLY, 0);
    if (!fd) {
        return false;
    }
    if (::flock(fd->as_raw_fd(), LOCK_EX | LOCK_NB) != 0) {
        return errno == EWOULDBLOCK || errno == EAGAIN;
    }
    return false;
}

/// struct if_dqblk of <linux/quota.h> (72 bytes), the reply of Q_GETQUOTA.
/// The fields are reached by offset rather than named: the kernel lays the
/// two u32 fields at byte 64 inside 8-byte padding, which a C++ member
/// declaration cannot reproduce.
constexpr std::size_t kIfDqblkBytes = 72;
constexpr std::size_t kIfDqblkHardLimit = 0; // u64, 1 KiB blocks
constexpr std::size_t kIfDqblkSoftLimit = 8; // u64, 1 KiB blocks
constexpr std::size_t kIfDqblkCurSpace = 16; // u64, bytes
constexpr std::size_t kIfDqblkValid = 64;    // u32
using IfDqblk = std::array<unsigned char, kIfDqblkBytes>;

uint64_t dqblk_u64(const IfDqblk &q, std::size_t at) {
    uint64_t value = 0;
    std::memcpy(&value, q.data() + at, sizeof value);
    return value;
}

uint32_t dqblk_u32(const IfDqblk &q, std::size_t at) {
    uint32_t value = 0;
    std::memcpy(&value, q.data() + at, sizeof value);
    return value;
}

constexpr int kQGetQuotaUser = 0x800007 << 8; // QCMD(Q_GETQUOTA, USRQUOTA)
constexpr uint32_t kQifBLimits = 1;
constexpr uint32_t kQifSpace = 2;

/// interpretQuota (space.go): the effective limit is the smaller non-zero of
/// the soft and hard block limits. A reply without both valid bits, or with
/// no limit and no accounted space at all, carries no information and is an
/// error, so a required check fails closed instead of reading "unlimited".
std::expected<std::pair<uint64_t, uint64_t>, std::string> interpret_quota(const IfDqblk &q) {
    const uint32_t valid = dqblk_u32(q, kIfDqblkValid);
    if ((valid & (kQifBLimits | kQifSpace)) != (kQifBLimits | kQifSpace)) {
        char text[32];
        std::snprintf(text, sizeof text, "%#x", valid);
        return std::unexpected(std::string("quotactl_fd: reply lacks block limits or space (valid=") + text + ")");
    }
    const uint64_t hard = dqblk_u64(q, kIfDqblkHardLimit);
    const uint64_t soft = dqblk_u64(q, kIfDqblkSoftLimit);
    const uint64_t used = dqblk_u64(q, kIfDqblkCurSpace);
    if (hard == 0 && soft == 0 && used == 0) {
        return std::unexpected(std::string(
            "quotactl_fd: reply has no limits and no accounted space; quota accounting is not active on this filesystem"));
    }
    uint64_t limit = hard;
    if (soft != 0 && (limit == 0 || soft < limit)) {
        limit = soft;
    }
    return std::make_pair(limit * 1024, used);
}

/// userQuota (space.go): the caller's user quota through quotactl_fd(2),
/// which works for tmpfs (no block device).
std::expected<std::pair<uint64_t, uint64_t>, std::string> user_quota(const std::string &path) {
    auto fd = ovl::sys::stdfs::open(path, O_RDONLY | O_DIRECTORY, 0);
    if (!fd) {
        return std::unexpected(ovl::sys::stdfs::io_error_text(errno));
    }
    IfDqblk q{};
    // quotactl_fd(2) is Linux 5.14's; glibc has no wrapper, so its number
    // comes from UAPI (asm-generic/unistd.h is 443 on every architecture
    // this engine builds for; arm64 and x86_64 both answer 443 too).
#ifndef SYS_quotactl_fd
#define SYS_quotactl_fd 443
#endif
    const long rc = ::syscall(SYS_quotactl_fd, fd->as_raw_fd(), kQGetQuotaUser, static_cast<uid_t>(::getuid()),
                              &q);
    if (rc != 0) {
        const int err = errno;
        if (err == ESRCH) {
            return std::unexpected(std::string("quotactl_fd: quota not enabled (ESRCH)"));
        }
        return std::unexpected("quotactl_fd: " + ovl::sys::stdfs::io_error_text(err));
    }
    return interpret_quota(q);
}

struct Walked {
    int total = 0;
    int managed = 0;
    std::map<std::string, int> kinds;
    std::string error;
};

/// strings.ToLower(Kind.String()): status.go's records_<kind> key.
std::string lower_kind_label(SnapKind kind) {
    std::string label(snap_kind_label(kind));
    for (char &c : label) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return label;
}

bool managed_name(std::string_view name) {
    // managedName in the Go engine: build-, ckpt-, arch-, rest- prefixes.
    return name.starts_with("build-") || name.starts_with("ckpt-") || name.starts_with("arch-") ||
           name.starts_with("rest-");
}

Walked walk_records(const EngineConfig &cfg) {
    Walked out;
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        out.error = store.error().text.empty() ? "open snapshot store" : store.error().text;
        return out;
    }
    auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        ++out.total;
        ++out.kinds[lower_kind_label(info.kind)];
        if (managed_name(info.name)) {
            ++out.managed;
        }
        return {};
    });
    if (!walked) {
        out.error = walked.error().text.empty() ? "walk snapshots" : walked.error().text;
    }
    return out;
}

std::expected<bool, std::string> mount_has_quota(const std::string &path);

// measure (space.go): the backend's space. Any check that is configured but
// cannot be read fails closed with an error naming the check.
struct Measured {
    uint64_t fs_avail = 0;
    bool quota_checked = false;
    uint64_t quota_limit = 0;
    uint64_t quota_used = 0;
    std::string error;
};

Measured measure_space(const EngineConfig &cfg) {
    Measured out;
    auto fs = ovl::sys::statfs(cfg.root);
    if (!fs) {
        out.error = "space check: statfs " + cfg.root + ": " + fs.error().to_string();
        return out;
    }
    out.fs_avail = static_cast<uint64_t>(fs->f_bavail) * static_cast<uint64_t>(fs->f_bsize);
    bool check = cfg.user_quota == "required";
    if (cfg.user_quota == "auto") {
        auto enabled = mount_has_quota(cfg.root);
        if (!enabled) {
            out.error = "space check: inspect mount options of " + cfg.root + ": " + enabled.error();
            return out;
        }
        check = *enabled;
    }
    if (!check) {
        return out;
    }
    // A configured check that cannot be read fails closed: quotient reads a
    // mount without quota support as an error, never as "unlimited".
    auto quota = user_quota(cfg.root);
    if (!quota) {
        out.error = "space check: read user quota of uid " + std::to_string(::getuid()) + " on " + cfg.root +
                    " (user_quota=" + cfg.user_quota + "): " + quota.error();
        return out;
    }
    out.quota_checked = true;
    out.quota_limit = quota->first;
    out.quota_used = quota->second;
    if (out.quota_limit == 0) {
        // quota_bytes is not carried by this reader's config, so the B9
        // refusal (a configured quota that reads no limit) is not reached:
        // Go refuses only when cfg.QuotaBytes > 0.
    }
    return out;
}

std::string admission_space(const EngineConfig &cfg, uint64_t fs_avail) {
    if (fs_avail < cfg.min_free_bytes) {
        return "filesystem of " + cfg.root + " has " + std::to_string(fs_avail) + " bytes available, need " +
               std::to_string(cfg.min_free_bytes);
    }
    if (cfg.max_backend_bytes != 0) {
        return "space check: backend usage is not added by this slice";
    }
    return "ok";
}

bool parse_rfc3339(std::string_view text, int64_t &unix_sec) {
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (text.size() < 20 || text[10] != 'T') {
        return false;
    }
    const std::string copy(text.substr(0, 19));
    if (std::sscanf(copy.c_str(), "%d-%d-%dT%d:%d:%d", &year, &month, &day, &hour, &minute, &second) != 6) {
        return false;
    }
    std::tm tm {};
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_sec = second;
    const time_t parsed = ::timegm(&tm);
    if (parsed == static_cast<time_t>(-1)) {
        return false;
    }
    unix_sec = static_cast<int64_t>(parsed);
    return true;
}

json::Value u64_or_int(uint64_t value) {
    if (value <= static_cast<uint64_t>(INT64_MAX)) {
        return json::Value::integer(static_cast<int64_t>(value));
    }
    return json::Value::number(std::to_string(value));
}

// projectNames lists the stored project records by name, in the order
// project.go's filepath.Glob(projects/*.json) gives them: Glob sorts each
// directory's names (path/filepath readDir, slices.Sort), so both do.
std::vector<std::string> project_names(const EngineConfig &cfg, std::string &error);

/// The project-file and project-record reader is ws::parse_project_file /
/// ws::load_project (core/project.hpp, libyaml, ruling R14): this file keeps
/// no parser of its own. These build what those two take from the config the
/// request child was given.
ws::ProjectConfig project_config_of(const EngineConfig &cfg);
std::string project_repo(const EngineConfig &cfg, std::string_view name);
/// loadProject's error text as ps and status name it: the sentence the
/// IoError carries (project.go loadProject), or the syscall's own error when
/// the failure has none.
std::string project_load_error_text(const IoError &err);


/// fmt's %q of the string V: quoted, Go's escapes, a byte that is not valid
/// UTF-8 written as \xNN. breakdown.go prints reclaim=%q, whose argument is a
/// string held in an interface, so Go quotes its bytes.
std::string go_quote(std::string_view v);


/// oneLine (project.go): a multi-line error folded into one line. A first
/// line that ends in a colon is followed by a space, the others by "; ".
std::string one_line(std::string_view text);

/// The reserve pool's text form (reserve.go reserveState.String).
std::string reserve_text(const ReserveState &st);

/// One filesystem of the space breakdown (breakdown.go spaceFS).
struct BreakdownConsumer {
    std::string consumer;
    uint64_t bytes = 0;
    uint64_t inodes = 0;
    uint64_t unreadable = 0;
    std::vector<std::pair<std::string, std::string>> unreadable_dirs; // owner, path
    std::string reclaim;
    std::vector<std::string> paths;
};

struct BreakdownFs {
    std::string mount;
    uint64_t used_bytes = 0;
    uint64_t used_inodes = 0;
    uint64_t free_bytes = 0;
    uint64_t free_inodes = 0;
    std::vector<BreakdownConsumer> consumers;
    int64_t outside_bytes = 0;
    int64_t outside_inodes = 0;
    std::string outside_hint;
};

/// spaceBreakdown (breakdown.go): every consumer of the engine's filesystems,
/// in the order the walker first met each filesystem.
std::vector<BreakdownFs> space_breakdown(const EngineConfig &cfg);

/// printSpace (breakdown.go): one line per filesystem and consumer.
std::string print_space(const std::vector<BreakdownFs> &fss);

std::string mount_point_of(const std::string &path);
std::expected<std::string, std::string> mount_target(const std::string &path);
std::expected<bool, std::string> mount_has_quota(const std::string &path);
std::expected<std::pair<uint64_t, uint64_t>, std::string> user_quota(const std::string &path);
std::string quota_state(const EngineConfig &cfg);
std::string git_text(const std::string &dir, const std::vector<std::string> &args);
std::string project_generation(const std::string &repo, const std::string &name, int64_t epoch,
                               std::string_view kind, const std::vector<std::pair<std::string, SnapKind>> &records);

/// The mount point of PATH: the topmost directory on PATH's device
/// (breakdown.go mountPointOf).
std::string mount_point_of(const std::string &path) {
    std::string clean = path.empty() ? std::string("/") : path;
    while (clean.size() > 1 && clean.back() == '/') {
        clean.pop_back();
    }
    struct stat top {};
    if (::lstat(clean.c_str(), &top) != 0) {
        return clean;
    }
    std::string dir = clean;
    while (true) {
        const auto slash = dir.rfind('/');
        const std::string parent = slash == std::string::npos ? std::string(".") : (slash == 0 ? std::string("/") : dir.substr(0, slash));
        struct stat got {};
        if (parent == dir || ::lstat(parent.c_str(), &got) != 0 || got.st_dev != top.st_dev) {
            return dir;
        }
        dir = parent;
    }
}

/// mountTarget (durable.go): the mount point holding PATH, by mount id.
std::expected<std::string, std::string> mount_target(const std::string &path) {
    struct statx stx {};
    if (::statx(AT_FDCWD, path.c_str(), 0, STATX_MNT_ID, &stx) != 0) {
        return std::unexpected(strerror(errno));
    }
    bool missing = false;
    const std::string data = read_file("/proc/self/mountinfo", &missing);
    if (missing) {
        return std::unexpected("no such file or directory");
    }
    const std::string id = std::to_string(stx.stx_mnt_id);
    std::size_t begin = 0;
    while (begin <= data.size()) {
        const auto nl = data.find('\n', begin);
        const std::string line = data.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin);
        std::vector<std::string> fields;
        std::size_t at = 0;
        while (at < line.size()) {
            while (at < line.size() && (line[at] == ' ' || line[at] == '\t')) {
                ++at;
            }
            const std::size_t start = at;
            while (at < line.size() && line[at] != ' ' && line[at] != '\t') {
                ++at;
            }
            if (at > start) {
                fields.push_back(line.substr(start, at - start));
            }
        }
        if (fields.size() >= 10 && fields[0] == id) {
            return fields[4];
        }
        if (nl == std::string::npos) {
            break;
        }
        begin = nl + 1;
    }
    return std::unexpected("mount id " + id + " not found in /proc/self/mountinfo");
}

/// mountHasQuota (space.go): the mount holding PATH carries usrquota in its
/// per-mount options (field 6) or its super options (third field after "-").
std::expected<bool, std::string> mount_has_quota(const std::string &path) {
    struct statx stx {};
    if (::statx(AT_FDCWD, path.c_str(), 0, STATX_MNT_ID, &stx) != 0) {
        return std::unexpected(strerror(errno));
    }
    bool missing = false;
    const std::string data = read_file("/proc/self/mountinfo", &missing);
    if (missing) {
        return std::unexpected("no such file or directory");
    }
    const std::string id = std::to_string(stx.stx_mnt_id);
    std::size_t begin = 0;
    auto fields_of = [](const std::string &line) {
        std::vector<std::string> fields;
        std::size_t at = 0;
        while (at < line.size()) {
            while (at < line.size() && (line[at] == ' ' || line[at] == '\t')) {
                ++at;
            }
            const std::size_t start = at;
            while (at < line.size() && line[at] != ' ' && line[at] != '\t') {
                ++at;
            }
            if (at > start) {
                fields.push_back(line.substr(start, at - start));
            }
        }
        return fields;
    };
    auto has_option = [](const std::string &options, std::string_view want) {
        std::size_t at = 0;
        while (at <= options.size()) {
            const auto comma = options.find(',', at);
            const std::string item =
                options.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
            if (item == want) {
                return true;
            }
            if (comma == std::string::npos) {
                return false;
            }
            at = comma + 1;
        }
        return false;
    };
    while (begin <= data.size()) {
        const auto nl = data.find('\n', begin);
        const std::string line = data.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin);
        const std::vector<std::string> fields = fields_of(line);
        if (fields.size() < 10 || fields[0] != id) {
            if (nl == std::string::npos) {
                break;
            }
            begin = nl + 1;
            continue;
        }
        std::ptrdiff_t sep = -1;
        for (std::size_t i = 6; i < fields.size(); ++i) {
            if (fields[i] == "-") {
                sep = static_cast<std::ptrdiff_t>(i);
                break;
            }
        }
        if (sep < 0 || static_cast<std::size_t>(sep) + 3 >= fields.size()) {
            return std::unexpected("malformed mountinfo line for mount id " + id + ": \"" + line + "\"");
        }
        return has_option(fields[5], "usrquota") || has_option(fields[static_cast<std::size_t>(sep) + 3], "usrquota");
    }
    return false;
}

/// formatGiB (Go's strconv.FormatFloat(float64(limit)/(1<<30), 'f', -1, 64)):
/// the shortest decimal that reads back as the same double, '.' always.
std::string format_gib(uint64_t limit) {
    const double gib = static_cast<double>(limit) / static_cast<double>(1ULL << 30);
    char text[64];
    for (int precision = 0; precision <= 17; ++precision) {
        std::snprintf(text, sizeof text, "%.*f", precision, gib);
        if (std::strtod(text, nullptr) == gib) {
            return text;
        }
    }
    return text;
}

/// quotaState (durable.go): status's one-line account of the store's user
/// quota, "96 GiB" when a limit is enforced, otherwise why it is not.
std::string quota_state(const EngineConfig &cfg) {
    auto target = mount_target(cfg.root);
    if (!target) {
        return "unknown, the mount of " + cfg.root + " cannot be read: " + target.error();
    }
    auto enabled = mount_has_quota(cfg.root);
    if (!enabled) {
        return "unknown, the mount options of " + *target + " cannot be read: " + enabled.error();
    }
    if (!*enabled) {
        return "not enforced, " + *target + " has no usrquota";
    }
    auto quota = user_quota(cfg.root);
    if (!quota) {
        return "unknown, the user quota on " + *target + " cannot be read: " + quota.error();
    }
    if (quota->first == 0) {
        return "not enforced, no limit for uid " + std::to_string(::getuid()) + " on " + *target +
               " (the unit applies it with setquota at start)";
    }
    return format_gib(quota->first) + " GiB";
}

/// oneLine (project.go): a multi-line error folded into one line. A first
/// line that ends in a colon is followed by a space, the others by "; ".
std::string one_line(std::string_view text) {
    std::vector<std::string> lines;
    std::size_t begin = 0;
    while (true) {
        const auto nl = text.find('\n', begin);
        lines.push_back(trim_space(text.substr(begin, nl == std::string::npos ? std::string_view::npos : nl - begin)));
        if (nl == std::string::npos) {
            break;
        }
        begin = nl + 1;
        if (begin == text.size()) {
            lines.push_back({});
            break;
        }
    }
    std::string out = lines.empty() ? std::string() : lines[0];
    for (std::size_t i = 1; i < lines.size(); ++i) {
        const bool colon = i == 1 && !out.empty() && out.back() == ':';
        out += colon ? " " : "; ";
        out += lines[i];
    }
    return out;
}

ws::ProjectConfig project_config_of(const EngineConfig &cfg) {
    ws::ProjectConfig out;
    out.layout.root = cfg.root;
    out.layout.state = cfg.state;
    out.layout.projects = cfg.projects;
    out.layout.control = cfg.socket;
    out.project_paths = cfg.project_paths;
    out.view = cfg.view;
    out.socket = cfg.socket;
    out.log_file = cfg.log_file;
    out.config_path = cfg.path;
    return out;
}

std::string project_repo(const EngineConfig &cfg, std::string_view name) {
    return join_path(cfg.projects, std::string(name) + ".git");
}

std::string project_load_error_text(const IoError &err) {
    return err.text.empty() ? err.to_string() : err.text;
}

/// gitText (git_source.go): git -C DIR ARGS, stdout trimmed, the error
/// dropped (ps reads the published line this way).
std::string git_text(const std::string &dir, const std::vector<std::string> &args) {
    auto out = git_in_dir(dir, args);
    if (!out) {
        return {};
    }
    return *out;
}

/// kindOf (base_kind.go) and gitBase.Generation (git_base.go): the snapshot
/// of the nearest first-parent ancestor of the published line, in the
/// project's current epoch. "" when nothing is published.
std::string project_generation(const std::string &repo, const std::string &name, int64_t epoch, std::string_view kind,
                               const std::vector<std::pair<std::string, SnapKind>> &records) {
    if (kind == "overlay") {
        // The overlay kind's Generation is not ported; its line reports "".
        return {};
    }
    auto verify = git_in_dir(repo, {"rev-parse", "--verify", "--quiet", std::string(kPublishedRef)});
    if (!verify) {
        return {};
    }
    auto history = git_in_dir(repo, {"rev-list", "--first-parent", "--max-count=256", std::string(kPublishedRef), "--"});
    if (!history) {
        return {};
    }
    const std::string prefix = name + "." + std::to_string(epoch) + ".git-";
    std::size_t at = 0;
    while (at < history->size()) {
        while (at < history->size() && (history->at(at) == ' ' || history->at(at) == '\t' || history->at(at) == '\n')) {
            ++at;
        }
        const std::size_t start = at;
        while (at < history->size() && history->at(at) != ' ' && history->at(at) != '\t' && history->at(at) != '\n') {
            ++at;
        }
        if (at == start) {
            break;
        }
        const std::string oid = history->substr(start, at - start);
        const std::string name = prefix + oid;
        for (const std::string &candidate : {name, "flat-" + name}) {
            for (const auto &[snap, kind] : records) {
                if (snap == candidate && kind == SnapKind::Committed) {
                    return name;
                }
            }
        }
    }
    return {};
}

/// IsPrint of a rune at or above 0x80: U+00A0 and the Latin-1 punctuation
/// print; the space characters do not; everything above Latin-1 prints
/// except the space characters. The control, format, surrogate, private-use
/// and unassigned code points of higher planes are not decided here: a dirs
/// path names them only through a byte that is not valid UTF-8, and those
/// take the quote's \xNN path. This file's own control characters never
/// reach quote_dir_path.
/// filepath.Base, for a path this program joined itself.
std::string base_name_of(std::string_view path) {
    std::string trimmed(path);
    while (trimmed.size() > 1 && trimmed.back() == '/') {
        trimmed.pop_back();
    }
    if (trimmed == "/" || trimmed.empty()) {
        return trimmed.empty() ? std::string(".") : trimmed;
    }
    const auto slash = trimmed.rfind('/');
    return slash == std::string::npos ? trimmed : trimmed.substr(slash + 1);
}

/// filepath.Dir.
std::string parent_dir_of(std::string_view path) {
    std::string trimmed(path);
    while (trimmed.size() > 1 && trimmed.back() == '/') {
        trimmed.pop_back();
    }
    const auto slash = trimmed.rfind('/');
    if (slash == std::string::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return trimmed.substr(0, slash);
}

bool unicode_print(uint32_t rune) {
    if (rune == 0x00A0) {
        return true;
    }
    if (rune == 0x1680 || (rune >= 0x2000 && rune <= 0x200A) || rune == 0x2028 || rune == 0x2029 ||
        rune == 0x202F || rune == 0x205F || rune == 0x3000) {
        return false;
    }
    return rune >= 0xA0 && rune <= 0x10FFFF && !(rune >= 0xD800 && rune <= 0xDFFF);
}

/// quote_dir_path is Go's `%q` of a path in an unreadable_dirs entry
/// (breakdown.go measures the path with fmt.Sprintf("%q", path)). The
/// visible width of a non-ASCII rune is not modelled: those runes print as
/// themselves.
std::string go_quote(std::string_view v) {
    std::string out = "\"";
    std::size_t i = 0;
    while (i < v.size()) {
        const unsigned char c = static_cast<unsigned char>(v[i]);
        if (c < 0x80) {
            switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\a':
                out += "\\a";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            case '\v':
                out += "\\v";
                break;
            default:
                if (c < 0x20 || c == 0x7f) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\x%02x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
            }
            ++i;
            continue;
        }
        // utf8.DecodeRuneInString: one sequence, or RuneError of width 1 for a
        // byte it cannot use; IsPrint(rune) then keeps or escapes it.
        uint32_t rune = 0;
        int width = 1;
        if (c >= 0xC2 && c <= 0xDF) {
            if (i + 1 < v.size() && (static_cast<unsigned char>(v[i + 1]) & 0xC0) == 0x80) {
                rune = (static_cast<uint32_t>(c) & 0x1F) << 6 | (static_cast<unsigned char>(v[i + 1]) & 0x3F);
                width = 2;
            }
        } else if (c >= 0xE0 && c <= 0xEF) {
            if (i + 2 < v.size() && (static_cast<unsigned char>(v[i + 1]) & 0xC0) == 0x80 &&
                (static_cast<unsigned char>(v[i + 2]) & 0xC0) == 0x80) {
                const uint32_t candidate = (static_cast<uint32_t>(c) & 0x0F) << 12 |
                                           (static_cast<unsigned char>(v[i + 1]) & 0x3F) << 6 |
                                           (static_cast<unsigned char>(v[i + 2]) & 0x3F);
                if (candidate >= 0x800 && !(candidate >= 0xD800 && candidate <= 0xDFFF)) {
                    rune = candidate;
                    width = 3;
                }
            }
        } else if (c >= 0xF0 && c <= 0xF4) {
            if (i + 3 < v.size() && (static_cast<unsigned char>(v[i + 1]) & 0xC0) == 0x80 &&
                (static_cast<unsigned char>(v[i + 2]) & 0xC0) == 0x80 &&
                (static_cast<unsigned char>(v[i + 3]) & 0xC0) == 0x80) {
                const uint32_t candidate = (static_cast<uint32_t>(c) & 0x07) << 18 |
                                           (static_cast<unsigned char>(v[i + 1]) & 0x3F) << 12 |
                                           (static_cast<unsigned char>(v[i + 2]) & 0x3F) << 6 |
                                           (static_cast<unsigned char>(v[i + 3]) & 0x3F);
                if (candidate >= 0x10000 && candidate <= 0x10FFFF) {
                    rune = candidate;
                    width = 4;
                }
            }
        }
        if (width == 1) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\x%02x", c);
            out += buf;
            ++i;
            continue;
        }
        if (unicode_print(rune)) {
            out.append(v.substr(i, static_cast<std::size_t>(width)));
        } else if (rune < 0x10000) {
            char buf[16];
            std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(rune));
            out += buf;
        } else {
            char buf[16];
            std::snprintf(buf, sizeof buf, "\\U%08x", static_cast<unsigned>(rune));
            out += buf;
        }
        i += static_cast<std::size_t>(width);
    }
    out.push_back('"');
    return out;
}

std::string reserve_text(const ReserveState &st) {
    std::string text = "reserve dir=" + st.dir + " spares=" + std::to_string(st.spares) + "/" + std::to_string(st.want) +
                       " free_bytes=" + std::to_string(st.free_bytes) + " ok=" + (st.ok ? "true" : "false");
    auto join = [](const std::vector<std::string> &items) {
        std::string joined;
        for (const std::string &item : items) {
            if (!joined.empty()) {
                joined.push_back(',');
            }
            joined += item;
        }
        return joined;
    };
    if (!st.missing.empty()) {
        text += " missing=" + join(st.missing);
    }
    if (!st.short_files.empty()) {
        text += " short=" + join(st.short_files);
    }
    return text;
}

// The space walker of breakdown.go: filesystems by device, each consumer
// walked once, every file counted for the first consumer that reaches it.
struct SpaceWalker {
    std::vector<BreakdownFs> fss;
    std::map<uint64_t, std::size_t> by_dev;
    std::set<std::pair<uint64_t, uint64_t>> seen;

    std::pair<BreakdownFs *, uint64_t> fs_of(const std::string &path) {
        struct stat st {};
        if (::lstat(path.c_str(), &st) != 0) {
            return {nullptr, 0};
        }
        const auto found = by_dev.find(static_cast<uint64_t>(st.st_dev));
        if (found != by_dev.end()) {
            return {&fss[found->second], static_cast<uint64_t>(st.st_dev)};
        }
        struct statfs sfs {};
        if (::statfs(path.c_str(), &sfs) != 0) {
            return {nullptr, 0};
        }
        BreakdownFs fs;
        fs.mount = mount_point_of(path);
        const uint64_t bsize = static_cast<uint64_t>(sfs.f_bsize);
        fs.used_bytes = (static_cast<uint64_t>(sfs.f_blocks) - static_cast<uint64_t>(sfs.f_bfree)) * bsize;
        fs.free_bytes = static_cast<uint64_t>(sfs.f_bavail) * bsize;
        fs.used_inodes = static_cast<uint64_t>(sfs.f_files) - static_cast<uint64_t>(sfs.f_ffree);
        fs.free_inodes = static_cast<uint64_t>(sfs.f_ffree);
        fss.push_back(std::move(fs));
        by_dev[static_cast<uint64_t>(st.st_dev)] = fss.size() - 1;
        return {&fss.back(), static_cast<uint64_t>(st.st_dev)};
    }

    BreakdownConsumer *consumer(const std::string &path, const std::string &name, const std::string &reclaim) {
        auto [fs, dev] = fs_of(path);
        (void)dev;
        if (fs == nullptr) {
            return nullptr;
        }
        for (BreakdownConsumer &c : fs->consumers) {
            if (c.consumer == name) {
                return &c;
            }
        }
        fs->consumers.push_back(BreakdownConsumer{});
        BreakdownConsumer &c = fs->consumers.back();
        c.consumer = name;
        c.reclaim = reclaim;
        return &c;
    }

    void measure(const std::string &path, const std::string &name, const std::string &reclaim,
                 const std::set<std::string> *skip = nullptr) {
        BreakdownConsumer *c = consumer(path, name, reclaim);
        if (c != nullptr) {
            add(*c, path, skip);
        }
    }

    // add measures PATH (a file or a tree) into C, filepath.WalkDir order
    // (lexical, the root first), skipping another consumer's subtree.
    void add(BreakdownConsumer &c, const std::string &path, const std::set<std::string> *skip) {
        const uint64_t dev = fs_of(path).second;
        struct stat root {};
        const bool present = ::lstat(path.c_str(), &root) == 0;
        if (dev == 0 && !present) {
            return;
        }
        uint64_t bytes = 0;
        uint64_t inodes = 0;
        std::vector<std::pair<std::string, bool>> pending{{path, true}};
        while (!pending.empty()) {
            const std::string p = std::move(pending.back().first);
            pending.pop_back();
            struct stat st {};
            if (::lstat(p.c_str(), &st) != 0) {
                continue;
            }
            if (skip != nullptr && skip->find(p) != skip->end()) {
                continue; // a directory: its subtree is skipped whole
            }
            if (static_cast<uint64_t>(st.st_dev) != dev) {
                continue; // a mount on top: not this filesystem
            }
            const auto key = std::make_pair(static_cast<uint64_t>(st.st_dev), static_cast<uint64_t>(st.st_ino));
            if (seen.find(key) == seen.end()) {
                seen.insert(key);
                bytes += static_cast<uint64_t>(st.st_blocks) * 512;
                ++inodes;
            }
            if (!S_ISDIR(st.st_mode)) {
                continue;
            }
            std::vector<std::string> children;
            bool readable = true;
            if (auto entries = ovl::sys::stdfs::read_dir(p)) {
                for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
                    children.push_back(entry.path);
                }
            } else {
                readable = false;
            }
            if (!readable) {
                // WalkDir reports EACCES for the directory and skips it; any
                // other open failure is silent here (the walker's error is
                // dropped by printSpace's caller).
                struct stat own {};
                const std::string owner = ::lstat(p.c_str(), &own) == 0 ? std::to_string(own.st_uid) : "unknown";
                ++c.unreadable;
                c.unreadable_dirs.emplace_back(owner, p);
            }
            std::sort(children.begin(), children.end());
            for (auto it = children.rbegin(); it != children.rend(); ++it) {
                pending.emplace_back(*it, false);
            }
        }
        c.bytes += bytes;
        c.inodes += inodes;
        c.paths.push_back(path);
    }

    // finish is spaceBreakdown's tail: each filesystem's outside_engine.
    void finish() {
        for (BreakdownFs &fs : fss) {
            uint64_t b = 0;
            uint64_t i = 0;
            for (const BreakdownConsumer &c : fs.consumers) {
                b += c.bytes;
                i += c.inodes;
            }
            fs.outside_bytes = static_cast<int64_t>(fs.used_bytes) - static_cast<int64_t>(b);
            fs.outside_inodes = static_cast<int64_t>(fs.used_inodes) - static_cast<int64_t>(i);
            fs.outside_hint = "not written by the engine, plus engine directories this caller cannot read (listed as "
                              "unreadable_dirs); find the owner with `du -x " + fs.mount +
                              "` run as root (as another user du cannot read private directories either)";
        }
    }
};

std::vector<BreakdownFs> space_breakdown(const EngineConfig &cfg) {
    SpaceWalker w;
    const std::string reserve = join_path(cfg.state, std::string(kReserveDirName));
    const std::string name(kProgramName);
    // E first: preallocated, never reclaimable.
    w.measure(reserve, "engine.reserve",
              "engine reserve E (preallocated for journals and audit at a full filesystem); not reclaimable");
    w.measure(cfg.root, "store.snapshots",
              "snapshots no root or lease holds: `" + name +
                  " sweep -apply` (also run in the background every maintenance_min_interval_seconds)");
    w.measure(cfg.view, "store.temporary",
              "temporary: build views of finished requests are removed every reap_interval_seconds; a held one "
              "belongs to a running request");
    if (!cfg.projects.empty()) {
        w.measure(cfg.projects, "store.repositories",
                  "canonical repositories and project records: `" + name +
                      " down -project P -purge` (operator) for a project no longer needed");
    }
    const std::set<std::string> skip{reserve};
    w.measure(cfg.state, "engine.state",
              "leases, locks, journals and records; not reclaimable while the engine runs", &skip);
    if (!cfg.log_file.empty()) {
        // filepath.Glob(cfg.LogFile + "*"): the rotate names sort lexically.
        const std::string base = base_name_of(cfg.log_file);
        std::vector<std::string> logs;
        if (auto entries = ovl::sys::stdfs::read_dir(parent_dir_of(cfg.log_file))) {
            for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
                if (entry.name.starts_with(base)) {
                    logs.push_back(entry.path);
                }
            }
        }
        std::sort(logs.begin(), logs.end());
        for (const std::string &log : logs) {
            w.measure(log, "engine.logs", "audit log, rotated at log_max_bytes=" + std::to_string(cfg.log_max_bytes) +
                                              " keeping log_keep=" + std::to_string(cfg.log_keep));
        }
    }
    w.finish();
    return std::move(w.fss);
}

std::string print_space(const std::vector<BreakdownFs> &fss) {
    std::string out;
    for (const BreakdownFs &f : fss) {
        out += "space fs=" + f.mount + " used_bytes=" + std::to_string(f.used_bytes) +
               " used_inodes=" + std::to_string(f.used_inodes) + " free_bytes=" + std::to_string(f.free_bytes) +
               " free_inodes=" + std::to_string(f.free_inodes) + "\n";
        for (const BreakdownConsumer &c : f.consumers) {
            std::string unreadable;
            if (c.unreadable > 0) {
                std::string dirs;
                for (const auto &[owner, path] : c.unreadable_dirs) {
                    if (!dirs.empty()) {
                        dirs += "; ";
                    }
                    dirs += "uid " + owner + ": " + path;
                }
                unreadable = " unreadable=" + std::to_string(c.unreadable) + " unreadable_dirs=" + go_quote(dirs);
            }
            std::string reclaim = c.reclaim;
            if (c.unreadable > 0) {
                reclaim += "; " + std::to_string(c.unreadable) +
                           " directories are private to their owners (unreadable_dirs), their bytes are counted in "
                           "outside_engine: run this status as that uid, or as root, to see their breakdown";
            }
            out += "space fs=" + f.mount + " consumer=" + c.consumer + " bytes=" + std::to_string(c.bytes) +
                   " inodes=" + std::to_string(c.inodes) + unreadable + " reclaim=" + go_quote(reclaim) + "\n";
        }
        out += "space fs=" + f.mount + " consumer=outside_engine bytes=" + std::to_string(f.outside_bytes) +
               " inodes=" + std::to_string(f.outside_inodes) + " reclaim=" + go_quote(f.outside_hint) + "\n";
    }
    return out;
}

/// encoding/json of one spaceFS; the field names and order are breakdown.go's
/// struct tags. A number the struct holds as uint64 or int64 is a JSON number.
json::Value breakdown_json(const BreakdownFs &f) {
    std::vector<json::Value> items;
    items.reserve(f.consumers.size());
    for (const BreakdownConsumer &c : f.consumers) {
        std::vector<std::pair<std::string, json::Value>> fields;
        add(fields, "consumer", json::Value::string(c.consumer));
        add(fields, "bytes", u64_or_int(c.bytes));
        add(fields, "inodes", u64_or_int(c.inodes));
        add(fields, "unreadable", u64_or_int(c.unreadable));
        std::vector<std::string> dirs;
        for (const auto &[owner, path] : c.unreadable_dirs) {
            dirs.push_back("uid " + owner + ": " + path);
        }
        add(fields, "unreadable_dirs", json::Value::strings(dirs));
        add(fields, "paths", json::Value::strings(c.paths));
        add(fields, "reclaim", json::Value::string(c.reclaim));
        items.push_back(json::Value::object(std::move(fields)));
    }
    std::vector<std::pair<std::string, json::Value>> fields;
    add(fields, "mount", json::Value::string(f.mount));
    add(fields, "used_bytes", u64_or_int(f.used_bytes));
    add(fields, "used_inodes", u64_or_int(f.used_inodes));
    add(fields, "free_bytes", u64_or_int(f.free_bytes));
    add(fields, "free_inodes", u64_or_int(f.free_inodes));
    add(fields, "consumers", json::Value::array(std::move(items)));
    add(fields, "outside_bytes", json::Value::integer(f.outside_bytes));
    add(fields, "outside_inodes", json::Value::integer(f.outside_inodes));
    add(fields, "outside_reclaim", json::Value::string(f.outside_hint));
    return json::Value::object(std::move(fields));
}

std::string up_activity(const EngineConfig &cfg, const std::string &name) {
    bool missing = false;
    const std::string marker = join_path(join_path(cfg.state, "runtime"), name + ".up.json");
    const std::string data = read_file(marker, &missing);
    if (missing || data.empty()) {
        return {};
    }
    auto parsed = json::parse(data);
    if (!parsed || !parsed->is_object()) {
        return {};
    }
    const std::string lock = join_path(join_path(cfg.state, "locks"), "project-" + name + ".up.lock");
    auto fd = ovl::sys::stdfs::open(lock, O_RDWR, 0);
    if (!fd) {
        return {};
    }
    if (::flock(fd->as_raw_fd(), LOCK_EX | LOCK_NB) == 0) {
        return {};
    }
    const std::string what = json_string(parsed->field("what"));
    const int64_t pid = json_int(parsed->field("pid"), 0);
    const std::string since = json_string(parsed->field("since"));
    return what + ", pid " + std::to_string(pid) + ", since " + since;
}

/// newID()[:12] (ops.go setupLogging invocationID): 12 lowercase hex
/// characters from /dev/urandom, kept once per process.
const std::string &invocation_id() {
    static const std::string id = [] {
        unsigned char bytes[6] = {};
        auto fd = ovl::sys::stdfs::open("/dev/urandom", O_RDONLY, 0);
        if (fd) {
            auto got = ovl::sys::pread(fd->as_raw_fd(), bytes, sizeof bytes, 0);
            if (!got || *got != sizeof bytes) {
                std::memset(bytes, 0, sizeof bytes);
            }
        }
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out(12, '0');
        for (int i = 0; i < 6; ++i) {
            out[static_cast<std::size_t>(i * 2)] = kHex[bytes[i] >> 4];
            out[static_cast<std::size_t>(i * 2 + 1)] = kHex[bytes[i] & 0xf];
        }
        return out;
    }();
    return id;
}

// main.go:134: a command that fails logs its error on stderr as one structured
// text record (slog's TextHandler, keys in the order this program attaches
// them) before it exits. The error is the record's message, rendered as %v
// of the interface holding the string: its bytes, - not Go's quote.
void log_failure(std::string_view command, std::string_view message, int code) {
    const std::string name(kProgramName);
    const std::string clock = utc_rfc3339(sysx::realtime_clock().sec);
    std::string line = "time=" + clock + " level=ERROR msg=\"";
    for (char c : message) {
        if (c == '\\' || c == '"') {
            line.push_back('\\');
            line.push_back(c);
        } else if (c == '\n') {
            line += "\\n";
        } else {
            line.push_back(c);
        }
    }
    // ops.go setupLogging: every record carries the invocation before the
    // pid, so the request's failure line reads
    // "... component= workspaced op= head request= R invocation= I pid= P
    // exit= N". This process is the invocation (it runs one request), and
    // the invocation id is kept once per process, as Go's global is.
    line += "\" component=" + name + " op=" + std::string(command) +
            " request=" + sysx::get_env(control::kRequestEnv) + " invocation=" + invocation_id() +
            " pid=" + std::to_string(sysx::get_pid()) + " exit=" + std::to_string(code) + "\n";
    write_fd(STDERR_FILENO, line);
}

int cmd_head(const EngineConfig &cfg) {
    auto head = read_head(cfg);
    if (!head) {
        log_failure("head", head.error(), kExitFailure);
        return kExitFailure;
    }
    write_fd(STDOUT_FILENO, *head + "\n");
    return 0;
}

int cmd_list(const EngineConfig &cfg, const std::vector<std::string> &args) {
    const bool usage = has_flag(args, "-usage");
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        write_fd(STDERR_FILENO, "walk snapshots: " + store.error().text + "\n");
        return 1;
    }
    std::vector<SnapInfo> infos;
    auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        infos.push_back(info);
        return {};
    });
    if (!walked) {
        write_fd(STDERR_FILENO, "walk snapshots: " + walked.error().text + "\n");
        return 1;
    }
    std::sort(infos.begin(), infos.end(),
              [](const SnapInfo &a, const SnapInfo &b) { return a.name < b.name; });
    for (const SnapInfo &info : infos) {
        std::string line = info.name + "\t" + std::string(snap_kind_label(info.kind)) + "\t" + info.parent;
        if (usage) {
            auto used = store->usage(info.name);
            if (!used) {
                write_fd(STDERR_FILENO, "usage of \"" + info.name + "\": " + used.error().text + "\n");
                return 1;
            }
            line += "\t" + std::to_string(used->size) + "\t" + std::to_string(used->inodes);
        }
        write_fd(STDOUT_FILENO, line + "\n");
    }
    return 0;
}

int cmd_ps(const EngineConfig &cfg) {
    std::string list_error;
    const std::vector<std::string> names = project_names(cfg, list_error);
    if (!list_error.empty()) {
        write_fd(STDERR_FILENO, list_error + "\n");
        return kExitFailure;
    }
    // ps dials the store even when no project is recorded (git_source.go).
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        write_fd(STDERR_FILENO, store.error().text + "\n");
        return kExitFailure;
    }
    std::vector<std::pair<std::string, SnapKind>> records;
    auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        records.emplace_back(info.name, info.kind);
        return {};
    });
    if (!walked) {
        write_fd(STDERR_FILENO, walked.error().text + "\n");
        return kExitFailure;
    }
    write_fd(STDOUT_FILENO, "PROJECT\tSTATE\tEPOCH\tPUBLISHED\tGENERATION\n");
    const ws::ProjectConfig pcfg = project_config_of(cfg);
    for (const std::string &name : names) {
        auto loaded = ws::load_project(pcfg, name);
        if (!loaded) {
            // git_source.go ps: a stored project whose record or file does not
            // load is its own line, named with the error, and ps still exits 0.
            write_fd(STDOUT_FILENO,
                     name + "\tbroken: " + one_line(project_load_error_text(loaded.error())) + "\n");
            continue;
        }
        const ws::ProjectRecord &record = *loaded;
        std::string state = record.down ? "down" : "up";
        const std::string activity = up_activity(cfg, name);
        if (!activity.empty()) {
            state += " (" + activity + ")";
        } else {
            bool missing = false;
            const std::string data = read_file(join_path(join_path(cfg.state, "runtime"), name), &missing);
            if (!missing) {
                auto parsed = json::parse(data);
                if (parsed && parsed->is_object()) {
                    const std::string rt_state = json_string(parsed->field("state"));
                    if (!rt_state.empty() && rt_state != "up") {
                        state += " (" + rt_state + " since " + json_string(parsed->field("time")) + ": " +
                                 json_string(parsed->field("detail")) + ")";
                    }
                }
            }
        }
        const std::string repo = project_repo(cfg, name);
        const std::string published = git_text(repo, {"rev-parse", "--verify", std::string(kPublishedRef)});
        const std::string generation = project_generation(repo, name, record.epoch, record.kind, records);
        write_fd(STDOUT_FILENO, name + "\t" + state + "\t" + std::to_string(record.epoch) + "\t" + published + "\t" +
                                    generation + "\n");
    }
    // A new project being brought up has no record yet: shown by its marker.
    auto markers = ovl::sys::stdfs::read_dir(join_path(cfg.state, "runtime"));
    if (markers) {
        for (const ovl::sys::stdfs::DirEntry &entry : *markers) {
            constexpr std::string_view kSuffix = ".up.json";
            if (!entry.ok() || entry.name.size() <= kSuffix.size() ||
                entry.name.compare(entry.name.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
                continue;
            }
            const std::string name = entry.name.substr(0, entry.name.size() - kSuffix.size());
            if (std::find(names.begin(), names.end(), name) != names.end()) {
                continue;
            }
            const std::string activity = up_activity(cfg, name);
            if (!activity.empty()) {
                write_fd(STDOUT_FILENO, name + "\tnew (" + activity + ")\t-\t-\t-\n");
            }
        }
    }
    return 0;
}

int cmd_status(const EngineConfig &cfg, const std::vector<std::string> &args) {
    const bool as_json = has_flag(args, "-json");
    std::vector<std::pair<std::string, json::Value>> fields;
    std::vector<std::pair<std::string, json::Value>> errs;

    add(fields, "config", json::Value::string(cfg.path));
    add(fields, "audit_log", json::Value::string(cfg.log_file));
    add(fields, "root", json::Value::string(cfg.root));
    add(fields, "socket", json::Value::string(cfg.socket));
    add(fields, "state", json::Value::string(cfg.state));
    add(fields, "view", json::Value::string(cfg.view));
    add(fields, "release", json::Value::string(release_id("")));
    add(fields, "state_format_version", json::Value::integer(kStateFormatVersion));

    // daemonFacts. The request is told the daemon pid; a record whose pid does
    // not match that env and is not alive stays "none".
    add(fields, "daemon_pid", json::Value::string("none"));
    bool daemon_missing = false;
    const std::string daemon_path = join_path(cfg.state, "daemon.json");
    const std::string daemon_body = read_file(daemon_path, &daemon_missing);
    if (!daemon_missing && !daemon_body.empty()) {
        auto parsed = json::parse(daemon_body);
        const int64_t pid = parsed ? json_int(parsed->field("pid"), 0) : 0;
        if (!parsed || pid <= 0) {
            add(fields, "daemon_record_error", json::Value::string("unreadable " + daemon_path));
        } else {
            const std::string told = sysx::get_env(control::kDaemonPidEnv);
            const bool matches = told == std::to_string(pid);
            if (!matches && ::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH) {
                add(fields, "daemon_record_stale",
                    json::Value::string("pid " + std::to_string(pid) + " recorded in " + daemon_path +
                                        " is not running"));
            } else {
                // Replace the "none" placeholder.
                for (auto &field : fields) {
                    if (field.first == "daemon_pid") {
                        field.second = json::Value::integer(pid);
                    }
                }
                add(fields, "daemon_release", json::Value::string(json_string(parsed->field("release"))));
                const std::string started = json_string(parsed->field("started"));
                add(fields, "daemon_started", json::Value::string(started));
                int64_t started_sec = 0;
                if (parse_rfc3339(started, started_sec)) {
                    const int64_t now = sysx::realtime_clock().sec;
                    const int64_t up = now >= started_sec ? now - started_sec : 0;
                    add(fields, "daemon_uptime_seconds", json::Value::integer(up));
                }
            }
        }
    }

    auto head = read_head(cfg);
    if (head) {
        add(fields, "head", json::Value::string(*head));
    } else {
        add(fields, "head", json::Value::string(""));
        add(fields, "head_error", json::Value::string(head.error()));
    }
    add(fields, "paused", json::Value::string(trim_space(read_file(join_path(cfg.state, "paused"), nullptr))));

    // last_sweep (status.go readStatusState): ModTime().UTC().Format(
    // "2006-01-02T15:04:05Z") of the maintenance stamp, or of the deferred
    // marker when that is later. Go compares the full times, so a marker
    // one nanosecond after the stamp wins.
    {
        auto stamp = ovl::sys::stdfs::symlink_metadata(join_path(cfg.state, "maintenance.stamp"));
        std::string last_sweep;
        bool have_stamp = false;
        timespec stamp_time{};
        if (stamp) {
            stamp_time = stamp->st_mtim;
            have_stamp = true;
            last_sweep = utc_rfc3339(stamp_time.tv_sec);
        }
        auto deferred = ovl::sys::stdfs::symlink_metadata(join_path(cfg.state, "maintenance.deferred"));
        // info.ModTime().After(stamp.ModTime()): nanoseconds decide.
        const bool after = deferred &&
                           (!have_stamp || deferred->st_mtim.tv_sec > stamp_time.tv_sec ||
                            (deferred->st_mtim.tv_sec == stamp_time.tv_sec &&
                             deferred->st_mtim.tv_nsec > stamp_time.tv_nsec));
        if (after) {
            last_sweep = "deferred at " + utc_rfc3339(deferred->st_mtim.tv_sec) +
                         " (builds held the maintenance lock; retried with backoff)";
        }
        if (!last_sweep.empty()) {
            add(fields, "last_sweep", json::Value::string(last_sweep));
        }
    }

    int admissions = 0;
    bool admissions_valid = false;
    if (atoi_file(join_path(cfg.state, "admissions"), admissions, admissions_valid)) {
        add(fields, "admissions_counter", json::Value::integer(admissions));
        add(fields, "admissions_counter_valid", json::Value::boolean(admissions_valid));
    }

    bool space_missing = false;
    const std::string space_body = read_file(join_path(cfg.state, "space.json"), &space_missing);
    // readStatusState (status.go:272-278): the daemon's view as its sampler
    // last wrote it, printed whole as "space". A document that is not a JSON
    // object leaves the key out, as Go's failed Unmarshal does; the view's
    // float64 PSI keys need parse_space_view (json::parse holds integers).
    if (!space_missing && !space_body.empty()) {
        auto parsed = parse_space_view(space_body);
        if (parsed) {
            add(fields, "space", *parsed);
            // status.go:111-114: memory_limit_bytes and memory_current_bytes
            // are the view's daemon_memory_max and its current, present only
            // when the view carries the cap.
            if (const json::Value *limit = parsed->field("daemon_memory_max"); limit != nullptr) {
                add(fields, "memory_limit_bytes", *limit);
                const json::Value *current = parsed->field("daemon_memory_current");
                add(fields, "memory_current_bytes", current != nullptr ? *current : json::Value::null());
            }
        }
    }

    auto drops = AuditDrops::fill(cfg.state, std::chrono::milliseconds{5000});
    if (drops) {
        const auto counted = drops->count();
        if (counted.second) {
            add(fields, "audit_records_dropped", json::Value::integer(counted.first));
        } else {
            add(fields, "audit_records_dropped", json::Value::string("unknown (counter missing)"));
        }
    } else {
        add(fields, "audit_records_dropped", json::Value::string("unknown (counter missing)"));
    }

    // Open the store before counting snapshots: a fresh root has no snapshots
    // directory until the store is initialized, and status then reports 0.
    Walked records = walk_records(cfg);
    if (!records.error.empty()) {
        write_fd(STDERR_FILENO, "status: walk snapshots: " + records.error + "\n");
        return 1;
    }
    add(fields, "records", json::Value::integer(records.total));
    // status.go: records_<kind> is the count of one Kind, lowercased.
    for (const auto &[kind, count] : records.kinds) {
        add(fields, "records_" + kind, json::Value::integer(count));
    }
    add(fields, "records_transient", json::Value::integer(records.managed));

    // statusDirFacts (status.go readStatusDirs), each group on its own:
    // backend_dirs when the snapshot store reads, lease_files when the lease
    // directory reads, leases_held below. A fresh store has no <state>/leases
    // at all (the start does not make it), so the lease keys are then
    // absent -- except for the empty leases_held the Go daemon answers
    // (probe6-after.log status-project and status-json-project) -- while
    // backend_dirs stays (probe6-review.log status-project: the Go reply has
    // backend_dirs=1 and no lease_files).
    {
        bool snaps_ok = false;
        const int snaps = count_dir(join_path(cfg.root, "snapshots"), snaps_ok);
        if (snaps_ok) {
            add(fields, "backend_dirs", json::Value::integer(snaps));
        }
    }
    const std::string lease_dir = join_path(cfg.state, "leases");
    // leases_held and lease_files: the probe's Go daemon answers an empty
    // leases_held itself on a fresh store with no lease directory
    // (probe6-after.log status-project and status-json-project), so this tree
    // writes it whether or not the directory reads; lease_files stays the
    // listing's own (count_dir) and is absent when the directory is.
    bool lease_dir_ok = false;
    const int lease_files = count_dir(lease_dir, lease_dir_ok);
    // heldReadOnly runs on the entries of a lease directory that is there; a
    // listing that failed reads no entry (count_dir's flag), and reading it
    // anyway dereferenced the failed result (the release build's status then
    // died with SIGSEGV, exit 139, on a store with no lease directory).
    {
        std::string joined;
        auto listing = ovl::sys::stdfs::read_dir(lease_dir);
        if (listing) {
            for (const ovl::sys::stdfs::DirEntry &entry : *listing) {
                if (!entry.ok() || !held_read_only(entry.path)) {
                    continue;
                }
                std::string name = entry.name;
                if (name.size() >= 6 && name.compare(name.size() - 6, 6, ".lease") == 0) {
                    name.resize(name.size() - 6);
                }
                if (!joined.empty()) {
                    joined.push_back(',');
                }
                joined += name;
            }
        }
        add(fields, "leases_held", json::Value::string(joined));
        if (lease_dir_ok) {
            // status.go readStatusDirs sets LeaseFiles to the NUMBER OF ENTRIES
            // it read (any entries, held or not) whenever the directory
            // listing succeeded, and status writes lease_files only when it is
            // set: an empty lease directory prints 0, a missing or unreadable
            // one omits the key (tests/protocol/status.golden, recorded from
            // the Go daemon on an inited store, carries lease_files=0).
            add(fields, "lease_files", json::Value::integer(lease_files));
        }
    }

    const ReserveState reserve = read_reserve(join_path(cfg.state, ".reserve"));
    add(fields, "reserves", json::Value::array({reserve_json(reserve)}));
    add(fields, "repos_without_fsync", json::Value::string(""));
    std::string projects_error;
    const std::vector<std::string> names = project_names(cfg, projects_error);
    // brokenProjects (project.go): every stored project that does not load,
    // with its error. A record that is gone meanwhile (purged) is not broken.
    std::map<std::string, std::string> broken;
    if (projects_error.empty()) {
        for (const std::string &name : names) {
            auto loaded = ws::load_project(project_config_of(cfg), name);
            if (!loaded) {
                // errors.Is(err, os.ErrNotExist): a project that is gone
                // meanwhile (purged) is not broken (project.go brokenProjects).
                if (loaded.error().errno_value == ENOENT) {
                    continue;
                }
                broken.emplace(name, one_line(project_load_error_text(loaded.error())));
            }
        }
    }
    if (!projects_error.empty()) {
        add(fields, "broken_projects", json::Value::null());
        errs.emplace_back("broken_projects", json::Value::string(projects_error));
    } else if (as_json) {
        std::vector<std::pair<std::string, json::Value>> listed;
        for (const auto &[name, why] : broken) {
            listed.emplace_back(name, json::Value::string(why));
        }
        add(fields, "broken_projects", sorted_object(std::move(listed)));
    } else {
        std::string joined;
        for (const auto &[name, why] : broken) {
            if (!joined.empty()) {
                joined += ", ";
            }
            joined += name + ": " + why;
        }
        add(fields, "broken_projects", json::Value::string(joined));
    }

    // quotaState (durable.go): the mount's usrquota, or the sentence naming
    // the mount target.
    add(fields, "quota", json::Value::string(quota_state(cfg)));
    // spaceBreakdown (breakdown.go): the consumers of the engine's
    // filesystems.
    const std::vector<BreakdownFs> breakdown = space_breakdown(cfg);
    add(fields, "space_breakdown", json::Value::array([&] {
            std::vector<json::Value> items;
            items.reserve(breakdown.size());
            for (const BreakdownFs &fs : breakdown) {
                items.push_back(breakdown_json(fs));
            }
            return items;
        }()));

    Measured measured = measure_space(cfg);
    if (!measured.error.empty()) {
        add(fields, "space_error", json::Value::string(measured.error));
    } else {
        add(fields, "fs_avail_bytes", u64_or_int(measured.fs_avail));
        add(fields, "quota_checked", json::Value::boolean(measured.quota_checked));
        if (measured.quota_checked) {
            add(fields, "quota_limit_bytes", u64_or_int(measured.quota_limit));
            add(fields, "quota_used_bytes", u64_or_int(measured.quota_used));
        }
        add(fields, "admission_space", json::Value::string(admission_space(cfg, measured.fs_avail)));
    }
    add(fields, "errors", sorted_object(std::move(errs)));

    if (!as_json) {
        // status.go's text form: one key=value per line, sorted, then the
        // reserve pool's lines and the breakdown's. status.go adds errors,
        // reserves and space_breakdown to facts only under asJSON, so the text
        // form does not carry them; every other key prints.
        std::vector<std::pair<std::string, json::Value>> text;
        text.reserve(fields.size());
        for (auto &field : fields) {
            if (field.first == "errors" || field.first == "reserves" || field.first == "space_breakdown") {
                continue;
            }
            text.push_back(std::move(field));
        }
        auto object = sorted_object(std::move(text));
        for (const auto &field : object.object()) {
            std::string line = field.first + "=";
            if (field.second.kind() == json::Value::Kind::String) {
                line += field.second.str();
            } else if (field.second.kind() == json::Value::Kind::Bool) {
                line += field.second.boolean() ? "true" : "false";
            } else if (field.second.kind() == json::Value::Kind::Int) {
                line += field.second.number_text();
            } else {
                line += field.second.dump();
            }
            write_fd(STDOUT_FILENO, line + "\n");
        }
        write_fd(STDOUT_FILENO, reserve_text(reserve) + "\n");
        write_fd(STDOUT_FILENO, print_space(breakdown));
        return 0;
    }
    write_fd(STDOUT_FILENO, sorted_object(std::move(fields)).dump() + "\n");
    return 0;
}

// filepath.Dir: everything before the last slash, cleaned to "/" at the root;
// "." for a path with no slash (log_file is absolute in a valid config).
[[maybe_unused]] std::string dir_of(const std::string &path) {
    const auto slash = path.rfind('/');
    if (slash == std::string::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return path.substr(0, slash);
}

void fill_spares(const std::string &dir) {
    for (int i = 0; i < kReserveSpares; ++i) {
        const std::string path = join_path(dir, "spare-" + std::to_string(i));
        auto existing = ovl::sys::stdfs::symlink_metadata(path);
        if (existing && blocks_bytes(*existing) >= kReserveSpareBytes) {
            continue;
        }
        auto fd = ovl::sys::stdfs::open(path, O_WRONLY | O_CREAT, 0600);
        if (!fd) {
            continue;
        }
        (void)ovl::sys::fallocate(fd->as_raw_fd(), 0, 0, kReserveSpareBytes);
    }
}

std::string slog_text(std::string_view message, const std::vector<std::pair<std::string, std::string>> &attrs,
                      std::string_view level = "ERROR") {
    auto value = [](std::string_view v) {
        const auto printable = [](unsigned char c) { return c >= 0x20 && c != 0x7f; };
        bool quote = v.empty();
        for (const char ch : v) {
            const unsigned char c = static_cast<unsigned char>(ch);
            if (c == '"' || c == '=' || c == ' ' || !printable(c)) {
                quote = true;
                break;
            }
        }
        if (!v.empty() && v.front() == '!') {
            quote = true;
        }
        return quote ? go_quote(v) : std::string(v);
    };
    std::string line = "time=" + utc_rfc3339(sysx::realtime_clock().sec) + " level=" + std::string(level) +
                       " msg=" + value(message);
    for (const auto &[key, text] : attrs) {
        line += " " + key + "=" + value(text);
    }
    line.push_back('\n');
    return line;
}

// handler at level=ERROR, the WHOLE loader sentence as the message, the
// program as "component" and exit=1. The loader's error reaches main.go:134's
// final logger.Error(err.Error(), "exit", code) unclipped: clipClient is
// argv.go's redaction of a command line, and a loader path is not one
// (measured: the Go daemon on probe6.py's badquota fixture prints
// msg="config loader: <path>: user_quota must be auto, required or off, got
// \"sometimes\"" in full, probe6-review.log status-json-badquota). Go's loader
// logs through the package logger before dispatch runs, so there is no op,
// request or invocation.
std::string config_loader_record(const EngineConfig &cfg, std::string_view sentence) {
    (void)cfg;
    return slog_text(sentence, {{"component", std::string(kProgramName)}, {"exit", std::to_string(kExitFailure)}});
}

// The Go error's text of a command that failed: the deferred func's record
// message (fail_with).
int fail_with(const std::string &message) {
    g_last_error = message;
    return kExitFailure;
}

// explain.go's Record.str: a string as it is, an integer in decimal, a list or
// object as fmt's %v, an absent or null field as "".
[[maybe_unused]] std::string record_str(const json::Value &record, std::string_view key) {
    const json::Value *field = record.field(key);
    if (field == nullptr || field->kind() == json::Value::Kind::Null) {
        return {};
    }
    switch (field->kind()) {
    case json::Value::Kind::String:
        return field->str();
    case json::Value::Kind::Int:
        return field->number_text();
    default:
        return {};
    }
}

// The line logsOfRequest prints for one record: the record as the audit log
// holds it, re-encoded by Go's json.Marshal of the decoded map (keys sorted,
// Go's escapes). logs now re-encodes through the record reader (redact_record),
// which also redacts; this encoder is kept for the corpus reader's helpers.
[[maybe_unused]] std::string record_text(const json::Value &record) {
    auto quote = [](std::string_view s) { return slog_json_string(s); };
    std::function<std::string(const json::Value &)> value = [&](const json::Value &v) -> std::string {
        switch (v.kind()) {
        case json::Value::Kind::Null:
            return "null";
        case json::Value::Kind::Bool:
            return v.boolean() ? "true" : "false";
        case json::Value::Kind::Int:
            return v.number_text();
        case json::Value::Kind::String:
            return quote(v.str());
        case json::Value::Kind::Array: {
            std::string out = "[";
            for (std::size_t i = 0; i < v.array().size(); ++i) {
                if (i != 0) {
                    out.push_back(',');
                }
                out += value(v.array()[i]);
            }
            return out + "]";
        }
        case json::Value::Kind::Object: {
            auto fields = v.object();
            std::sort(fields.begin(), fields.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
            std::string out = "{";
            for (std::size_t i = 0; i < fields.size(); ++i) {
                if (i != 0) {
                    out.push_back(',');
                }
                out += quote(fields[i].first) + ":" + value(fields[i].second);
            }
            return out + "}";
        }
        }
        return "null";
    };
    return value(record);
}

// usageTemplate (main.go:25-81), copied from Go and filled by usage_text: the
// program's name twice, the comma in "[path:," included.
constexpr std::string_view kUsageTemplate =
    "usage: %s <command> [-config FILE] [flags]\n"
    "\n"
    "  %s -version   print the release commit, build date, state format and whether test hooks are built in\n"
    "\n"
    "Every command reads the config named by -config or $BUILD_SNAPSHOTTER_CONFIG.\n"
    "\n"
    "  init      create a config and its private directories (provision.sh)\n"
    "  journal-points  print the kill points of every destructive action (R4 tests)\n"
    "  check-quota-mount PATH\n"
    "            fail (exit 1, with the fstab line needed) unless the filesystem\n"
    "            holding PATH is mounted with usrquota (provision.sh, the unit)\n"
    "  serve     run the OverlayFS snapshot plugin on the configured socket\n"
    "  status    show configuration, head, pause flag, space and inventory\n"
    "  head      print the published generation\n"
    "  list      list snapshots (-usage adds bytes and inodes)\n"
    "  run       commit a command's result in a mounted snapshot as NAME (up starts it to\n"
    "            materialize a git base's source): run -commit NAME [-generation G] [-protect R]... -- cmd...\n"
    "  sweep     reclaim unprotected snapshots: sweep [-apply] [-everything] [ROOT...]\n"
    "  remove    delete one unprotected committed leaf: remove [-apply] NAME\n"
    "  archive   write a committed snapshot as tar: archive -o FILE NAME\n"
    "  restore   create a snapshot from tar: restore -i FILE [-head [-expect OLD]] NAME\n"
    "  pin       hold a lease on NAME (an existing snapshot) while a command runs: pin NAME -- cmd...\n"
    "  pause     refuse new builds: pause -reason TEXT\n"
    "  resume    admit builds again\n"
    "  daemon    run the plugin and serve clients on the config's control socket\n"
    "  check-state  exit 0 if this release accepts the state format on disk (its own or an older one), non-zero naming both formats if not\n"
    "  handover  PREFIX: hand the serving daemons over to the release PREFIX/current names (install.sh --activate, systemctl reload)\n"
    "  generation  print the generation snapshot of the project's published line: generation -project P\n"
    "\n"
    "Projects (declared by overlayfs-pipeline.yml in the project's repository):\n"
    "  up        converge a project to its file: up [-f FILE] [--source REPO] (--source: HEAD of REPO becomes the source of a new project\n"
    "            or fast-forwards an existing one; its tree is checked out into a snapshot at path:,\n"
    "            no project code runs)\n"
    "  down      mark the project down: down PROJECT (operator: -project P -purge also deletes it)\n"
    "  ps        one line per project\n"
    "  config    print the stored project file: config [PROJECT]\n"
    "  logs      audit records about a project: logs [-project P] (the last 200); logs [-full-argv] REQUEST (every record and the transcript of one request)\n"
    "  explain   what happened to a request: explain [-full-argv] REQUEST|COMMIT (who, when, phase, outcome, cause, snapshot)\n"
    "  project   print the project's canonical repository and published ref: project -project P\n"
    "  folder    agent folders: folder create --project P [--name N] [--base REV] | release ID | ls | status ID |\n"
    "            rechain ID [--base REV] | lease ID | unlease ID  [--json]\n"
    "  agent     inside a folder's sandbox: one request to the folder's agent channel ($BUILD_SNAPSHOTTER_AGENT): agent OP ...\n"
    "\n"
    "Without -config and $BUILD_SNAPSHOTTER_CONFIG, up, down, ps, config, logs,\n"
    "explain, project, status, list, head, sweep (plan only) and folder\n"
    "are sent to the daemon at $BUILD_SNAPSHOTTER_CONTROL (default\n"
    "/run/overlayfs-pipeline/control.sock). Everything else is for operators, run\n"
    "as the service user with -config.\n"
    "\n"
    "Internal (started by the engine itself, not for users): folder-mount,\n"
    "folder-job, mount-worker, mount-worker-wait, fork-mount-helper,\n"
    "build-exec-gate, request-supervisor, fs-read, audit-append, restore-runtime\n"
    "(a project's restore after a store loss).\n"
    "\n"
    "Exit status: 0 success, 1 failure, 2 usage, 75 refused for now (paused, low\n"
    "space, lock timeout); a failing build command keeps its own status.\n";

// usageText (main.go:170-171): the template with the program's name twice.
[[maybe_unused]] std::string usage_text() {
    std::string out;
    const std::string name(kProgramName);
    std::size_t start = 0;
    while (true) {
        const auto at = kUsageTemplate.find("%s", start);
        if (at == std::string_view::npos) {
            out.append(kUsageTemplate.substr(start));
            return out;
        }
        out.append(kUsageTemplate.substr(start, at - start));
        out += name;
        start = at + 2;
    }
}



// ---------------------------------------------------------------------------
// The request's log (main.go's deferred logger.Error and flushClient).
//
// The Go engine's first process of a daemon request prints the request
// banner, then a command that fails is followed by the one record the
// deferred func writes: on the client's stderr and in the audit log. Nothing
// a command prints reaches stdout before it succeeded (clientStdout is
// written by flushClient), so a failing command leaves stdout empty.

// The process's request while a command runs (request_main sets these): the id
// the daemon chose, this process's invocation id and the command's op, the
// three fields every record of it carries.
std::string g_request_id;
std::string g_invocation;
std::string g_op;
EngineConfig *g_log_cfg = nullptr;

std::string now_rfc3339() {
    const auto clock = sysx::realtime_clock();
    return rfc3339_nano(clock.sec, static_cast<int32_t>(clock.nsec));
}

// slog's TextHandler value: bare when every byte is 0x21..0x7E and none is '=',
// otherwise the JSON-quoted form (NEEDS_QUOTE in log/slog/handler.go). An empty
// value is quoted.
std::string text_value(std::string_view text) {
    bool quote = text.empty();
    for (unsigned char c : text) {
        if (c < 0x21 || c > 0x7E || c == '=') {
            quote = true;
            break;
        }
    }
    return quote ? slog_json_string(text) : std::string(text);
}

// logger.Error(err, "exit", code) of the deferred func: the record on the
// client's stderr, then in the audit log (the append is complete before this
// returns, as flushAudit is before Go's process ends).
void log_error(int exit_code) {
    const std::string when = now_rfc3339();
    const int pid = sysx::get_pid();
    const std::vector<std::pair<std::string, std::string>> base = {
        {"component", std::string(kProgramName)},
        {"op", g_op},
        {"request", g_request_id},
        {"invocation", g_invocation},
        {"pid", std::to_string(pid)},
    };
    std::string text = "time=" + text_value(when) + " level=ERROR msg=" + text_value(g_last_error);
    for (const auto &item : base) {
        text += " " + item.first + "=" + text_value(item.second);
    }
    text += " exit=" + std::to_string(exit_code) + "\n";
    write_fd(STDERR_FILENO, text);
    if (g_log_cfg == nullptr || g_log_cfg->log_file.empty()) {
        return;
    }
    std::string line = "{\"time\":" + slog_json_string(when) + ",\"level\":\"ERROR\",\"msg\":" + slog_json_string(g_last_error);
    for (const auto &item : base) {
        line += ",\"" + item.first + "\":" + slog_json_string(item.second);
    }
    line += ",\"exit\":" + std::to_string(exit_code) + "}\n";
    auto fd = open_rotating_path(g_log_cfg->log_file, static_cast<int64_t>(g_log_cfg->log_max_bytes),
                                 static_cast<int>(g_log_cfg->log_keep), kAuditLogMode,
                                 std::chrono::milliseconds{5000});
    if (!fd) {
        return;
    }
    (void)ovl::sys::stdfs::write_all(fd->as_raw_fd(), line);
}



// requestIDPattern (explain.go): ^[0-9a-f]{12}$.
bool request_id_ok(std::string_view id) {
    return id.size() == 12 && std::all_of(id.begin(), id.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// One record as readAudit yields it: the line, and its top-level fields in the
// order encoding/json re-encodes them.
using RecordFields = std::vector<std::pair<std::string, json::Value>>;

/// argvLimit bounds each argument shown by -full-argv.
constexpr std::size_t kArgvLimit = 200;

const json::Value *field_of(const RecordFields &fields, std::string_view key) {
    for (const auto &[k, v] : fields) {
        if (k == key) {
            return &v;
        }
    }
    return nullptr;
}

/// The flags of one command line as main.go's flag package parses them.
struct FlagSet {
    std::map<std::string, std::string> values;
    std::vector<std::string> positional;
    std::string error;
    bool help = false;
};

/// parse_flags parses ARGV as Go's flag package does for a flag set that
/// defines only DEFINED (those in BOOLS take no value): -NAME VALUE,
/// -NAME=VALUE, --NAME, --NAME=VALUE; "--" ends the flags; -h/-help is
/// ErrHelp; a flag the set does not define and a flag given twice are errors
/// (the set is the command's, so both are its usage errors).
FlagSet parse_flags(const std::vector<std::string> &argv, const std::vector<std::string> &defined,
                    const std::vector<std::string> &bools);

/// usageError for one command (main.go:560-561, ops.go:35): the message Go
/// returned, which main.go's deferred func records.
int command_usage_error(std::string_view command, std::string_view message);

/// logger_warn: a WARN record through auditLogger, in the audit log only,
/// after the process's own attributes. logs -full-argv is a read-only command:
/// its disclosure must not enter its client stderr or transcript.
void logger_warn(std::string_view message, const std::vector<std::pair<std::string, std::string>> &attrs);

/// config (daemon.go:105, main.go:475-476): showConfig -project P, the stored
/// project file of P ("project P does not exist on this service" when there is
/// no record), or every stored project's file.
int cmd_config(const EngineConfig &cfg, const std::vector<std::string> &args);

/// logs (daemon.go:106, main.go:477-484): logs ID (logsOfRequest), logs
/// -project P (logs_project), logs (the log's last 200 records).
int cmd_logs(const EngineConfig &cfg, const std::vector<std::string> &args);

// ---------------------------------------------------------------------------
// The read side of the audit log (explain.go readAudit and logsOfRequest, with
// argv.go's helpers), the stored project file (git_source.go showConfig over
// project.go loadProject), and config and logs run as main.go runs them
// (main.go:303-355 flags, 421-424 positional, 475-484 dispatch).

// One record as readAudit yields it: the line, and its top-level fields in the
// order encoding/json re-encodes them.

/// A decoded number's text, or nullptr when it is not a form encoding/json
/// accepts (exponent and fraction of the plain decimal grammar only). A
/// fraction is rounded to the nearest double and written back in the shortest
/// form that reads as the same double, which is encoding/json's text for a
/// float64 map value (map[string]any).
std::optional<std::string> number_text(std::string_view digits) {
    const std::size_t start = digits.empty() ? 0 : (digits[0] == '-' ? 1 : 0);
    std::size_t int_end = start;
    while (int_end < digits.size() && std::isdigit(static_cast<unsigned char>(digits[int_end]))) {
        ++int_end;
    }
    if (int_end == start) {
        return std::nullopt;
    }
    bool fractional = false;
    std::size_t at = int_end;
    if (at < digits.size() && digits[at] == '.') {
        fractional = true;
        ++at;
        const std::size_t begin = at;
        while (at < digits.size() && std::isdigit(static_cast<unsigned char>(digits[at]))) {
            ++at;
        }
        if (at == begin) {
            return std::nullopt;
        }
    }
    if (at < digits.size() && (digits[at] == 'e' || digits[at] == 'E')) {
        fractional = true;
        ++at;
        if (at < digits.size() && (digits[at] == '+' || digits[at] == '-')) {
            ++at;
        }
        const std::size_t begin = at;
        while (at < digits.size() && std::isdigit(static_cast<unsigned char>(digits[at]))) {
            ++at;
        }
        if (at == begin) {
            return std::nullopt;
        }
    }
    if (at != digits.size()) {
        return std::nullopt;
    }
    if (!fractional) {
        return std::string(digits);
    }
    const std::string text(digits);
    const double value = std::strtod(text.c_str(), nullptr);
    return json_float_text(value);
}

/// json.Unmarshal of one JSON value into a map[string]any as this reader
/// needs it: the object's keys unsorted are not kept (encoding/json sorts a
/// map when it writes it back, so the record's own order is not the record's
/// text), every scalar as its Go type. False: encoding/json refuses the text
/// (a duplicate key, a number outside its grammar), so a record line it
/// refuses is dropped.
bool parse_go_value(std::string_view text, json::Value &out);

bool parse_go_object(std::string_view text, RecordFields &fields) {
    std::size_t i = 0;
    const auto skip = [&text, &i] {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) {
            ++i;
        }
    };
    skip();
    if (i >= text.size() || text[i] != '{') {
        return false;
    }
    ++i;
    skip();
    std::set<std::string> seen;
    if (i < text.size() && text[i] == '}') {
        ++i;
    } else {
        while (true) {
            skip();
            if (i >= text.size() || text[i] != '"') {
                return false;
            }
            const std::size_t key_begin = i;
            // The key's decoded text: Go's map key is the decoded string.
            bool escaped = false;
            for (++i; i < text.size() && text[i] != '"'; ++i) {
                if (escaped) {
                    escaped = false;
                } else if (text[i] == '\\') {
                    escaped = true;
                }
            }
            if (i >= text.size()) {
                return false;
            }
            ++i;
            auto key_value = json::parse(std::string(text.substr(key_begin, i - key_begin)));
            if (!key_value || key_value->kind() != json::Value::Kind::String) {
                return false;
            }
            const std::string key = key_value->str();
            if (!seen.insert(key).second) {
                return false; // encoding/json: "duplicate key ..."
            }
            skip();
            if (i >= text.size() || text[i] != ':') {
                return false;
            }
            ++i;
            // The value's span: up to the matching close, one JSON value.
            skip();
            const std::size_t value_begin = i;
            int depth = 0;
            bool in_string = false;
            bool escape = false;
            while (i < text.size()) {
                const char c = text[i];
                if (in_string) {
                    if (escape) {
                        escape = false;
                    } else if (c == '\\') {
                        escape = true;
                    } else if (c == '"') {
                        in_string = false;
                    }
                    ++i;
                    continue;
                }
                if (c == '"') {
                    in_string = true;
                } else if (c == '{' || c == '[') {
                    ++depth;
                } else if (c == '}' || c == ']') {
                    if (depth == 0) {
                        break;
                    }
                    --depth;
                } else if (c == ',' && depth == 0) {
                    break;
                }
                ++i;
            }
            json::Value value;
            if (!parse_go_value(text.substr(value_begin, i - value_begin), value)) {
                return false;
            }
            fields.emplace_back(key, std::move(value));
            skip();
            if (i < text.size() && text[i] == ',') {
                ++i;
                continue;
            }
            if (i < text.size() && text[i] == '}') {
                ++i;
                break;
            }
            return false;
        }
    }
    skip();
    return i == text.size();
}

bool parse_go_value(std::string_view text, json::Value &out) {
    std::size_t i = 0;
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) {
        ++i;
    }
    text.remove_prefix(i);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' || text.back() == '\r')) {
        text.remove_suffix(1);
    }
    if (text.empty()) {
        return false;
    }
    if (text[0] == '{') {
        RecordFields fields;
        if (!parse_go_object(text, fields)) {
            return false;
        }
        std::sort(fields.begin(), fields.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        out = json::Value::object(std::move(fields));
        return true;
    }
    if (text[0] == '-' || std::isdigit(static_cast<unsigned char>(text[0]))) {
        auto number = number_text(text);
        if (!number) {
            return false;
        }
        if (number->find_first_of(".eE") != std::string::npos || !std::all_of(number->begin(), number->end(), [](char c) {
                return (c >= '0' && c <= '9') || c == '-';
            })) {
            out = json::Value::number(*number);
            return true;
        }
        const bool negative = number->front() == '-';
        uint64_t magnitude = 0;
        bool fits = true;
        for (std::size_t k = negative ? 1 : 0; k < number->size() && fits; ++k) {
            if (magnitude > (UINT64_MAX - static_cast<uint64_t>(number->at(k) - '0')) / 10) {
                fits = false;
                break;
            }
            magnitude = magnitude * 10 + static_cast<uint64_t>(number->at(k) - '0');
        }
        if (!fits) {
            return false; // encoding/json: "number ... out of range"
        }
        if (!negative) {
            out = magnitude <= static_cast<uint64_t>(INT64_MAX) ? json::Value::integer(static_cast<int64_t>(magnitude))
                                                                : json::Value::number(*number);
            return true;
        }
        out = magnitude <= static_cast<uint64_t>(INT64_MAX) + 1 ? json::Value::integer(static_cast<int64_t>(0 - magnitude))
                                                                : json::Value::number(*number);
        return true;
    }
    // A value of another form (a list, a string, true/false/null/inf/nan): the
    // compact parser reads it. A float inside it is a number of its text; a
    // list is rebuilt element by element so every element takes this reader's
    // float text.
    if (text[0] == '[') {
        std::size_t at = 1;
        std::vector<json::Value> items;
        const auto skip_ws = [&text, &at] {
            while (at < text.size() && (text[at] == ' ' || text[at] == '\t' || text[at] == '\n' || text[at] == '\r')) {
                ++at;
            }
        };
        skip_ws();
        if (at < text.size() && text[at] == ']') {
            ++at;
        } else {
            while (at < text.size()) {
                skip_ws();
                const std::size_t begin = at;
                int depth = 0;
                bool in_string = false;
                bool escape = false;
                while (at < text.size()) {
                    const char c = text[at];
                    if (in_string) {
                        if (escape) {
                            escape = false;
                        } else if (c == '\\') {
                            escape = true;
                        } else if (c == '"') {
                            in_string = false;
                        }
                        ++at;
                        continue;
                    }
                    if (c == '"') {
                        in_string = true;
                    } else if (c == '{' || c == '[') {
                        ++depth;
                    } else if (c == '}' || c == ']') {
                        if (depth == 0) {
                            break;
                        }
                        --depth;
                    } else if (c == ',' && depth == 0) {
                        break;
                    }
                    ++at;
                }
                json::Value item;
                if (!parse_go_value(text.substr(begin, at - begin), item)) {
                    return false;
                }
                items.push_back(std::move(item));
                skip_ws();
                if (at < text.size() && text[at] == ',') {
                    ++at;
                    continue;
                }
                if (at < text.size() && text[at] == ']') {
                    ++at;
                    break;
                }
                return false;
            }
        }
        out = json::Value::array(std::move(items));
        return true;
    }
    auto parsed = json::parse(std::string(text));
    if (!parsed) {
        return false;
    }
    out = std::move(*parsed);
    return true;
}

/// fmt.Sprint of the Go value a decoded JSON value is: a string as it is, a
/// number by its text, true/false, null as "<nil>", a list "[a b c]", an
/// object "map[k:v ...]" in key order.
std::string go_sprint(const json::Value &value) {
    switch (value.kind()) {
    case json::Value::Kind::Null:
        return "<nil>";
    case json::Value::Kind::Bool:
        return value.boolean() ? "true" : "false";
    case json::Value::Kind::Int:
        return value.number_text();
    case json::Value::Kind::String:
        return value.str();
    case json::Value::Kind::Array: {
        std::string out = "[";
        for (std::size_t i = 0; i < value.array().size(); ++i) {
            if (i != 0) {
                out.push_back(' ');
            }
            out += go_sprint(value.array()[i]);
        }
        return out + "]";
    }
    case json::Value::Kind::Object: {
        std::string out = "map[";
        std::vector<std::pair<std::string, json::Value>> fields = value.object();
        std::sort(fields.begin(), fields.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (i != 0) {
                out.push_back(' ');
            }
            out += fields[i].first + ":" + go_sprint(fields[i].second);
        }
        return out + "]";
    }
    }
    return {};
}

/// mentions (explain.go): any string of the record (argv elements included)
/// contains NEEDLE; a list or object is searched in turn.
bool value_mentions(const json::Value &value, std::string_view needle) {
    switch (value.kind()) {
    case json::Value::Kind::String:
        return value.str().find(needle) != std::string::npos;
    case json::Value::Kind::Array:
        for (const json::Value &item : value.array()) {
            if (value_mentions(item, needle)) {
                return true;
            }
        }
        return false;
    case json::Value::Kind::Object:
        for (const auto &[key, child] : value.object()) {
            if (value_mentions(child, needle)) {
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

/// Record.str (explain.go): a string as it is, an integer in decimal, a list
/// or object as fmt's %v, an absent or null field as "".
std::string field_str(const RecordFields &fields, std::string_view key) {
    const json::Value *field = field_of(fields, key);
    if (field == nullptr || field->kind() == json::Value::Kind::Null) {
        return {};
    }
    if (field->kind() == json::Value::Kind::String || field->kind() == json::Value::Kind::Int) {
        return go_sprint(*field);
    }
    return {};
}

/// json.Unmarshal of one line into map[string]any, re-marshalled the way Go
/// writes that map (keys sorted, encoding/json's escaping). A line
/// encoding/json refuses is dropped by the caller, as readAudit drops one
/// json.Unmarshal refuses.
[[maybe_unused]] std::optional<std::string> unmarshal_record_line(std::string_view line) {
    RecordFields fields;
    if (!parse_go_object(line, fields)) {
        return std::nullopt;
    }
    std::sort(fields.begin(), fields.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    return json::Value::object(std::move(fields)).dump();
}

/// The top-level fields of a record line, or nothing when encoding/json
/// would refuse it (a duplicate key, a number it cannot hold).
std::optional<RecordFields> record_fields(std::string_view line) {
    RecordFields fields;
    if (!parse_go_object(line, fields)) {
        return std::nullopt;
    }
    std::sort(fields.begin(), fields.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    return fields;
}

/// readAudit (explain.go): FN for every record, the rotations of the previous
/// log first, then log_file's, each oldest rotation first. A file of the
/// previous log that cannot be opened (other than missing) is named in NOTES
/// and skipped: the current log alone still answers.
std::expected<std::vector<std::string>, std::string> read_audit(
    const EngineConfig &cfg, const std::function<void(const RecordFields &)> &fn) {
    std::vector<std::string> notes;
    if (cfg.log_file.empty()) {
        return std::unexpected("the config has no log_file");
    }
    std::map<std::string, bool> legacy;
    std::vector<std::string> bases{cfg.log_file};
    if (!cfg.previous_log_file.empty() && cfg.previous_log_file != cfg.log_file) {
        bases = {cfg.previous_log_file, cfg.log_file};
    }
    std::vector<std::string> paths;
    for (const std::string &base : bases) {
        for (int64_t i = static_cast<int64_t>(cfg.log_keep); i >= 1; --i) {
            paths.push_back(base + "." + std::to_string(i));
            legacy[paths.back()] = base != cfg.log_file;
        }
        paths.push_back(base);
        legacy[base] = base != cfg.log_file;
    }
    for (const std::string &path : paths) {
        auto bytes = ovl::sys::stdfs::read(path);
        if (!bytes) {
            if (bytes.error() == ENOENT) {
                continue;
            }
            if (legacy[path]) {
                std::string why = std::strerror(bytes.error());
                if (!why.empty()) {
                    why[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(why[0])));
                }
                notes.push_back("previous audit log " + path + " skipped: open " + path + ": " + why);
                continue;
            }
            return std::unexpected("open " + path + ": " + ovl::sys::stdfs::io_error_text(bytes.error()));
        }
        const std::string data(reinterpret_cast<const char *>(bytes->data()), bytes->size());
        std::size_t begin = 0;
        while (begin < data.size()) {
            const auto nl = data.find('\n', begin);
            const std::string line = data.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin);
            begin = nl == std::string::npos ? data.size() : nl + 1;
            auto fields = record_fields(line);
            if (!fields) {
                continue;
            }
            fn(*fields);
        }
    }
    return notes;
}

/// The names some request schema declares boolean (argv.go schemaBool).
bool schema_bool(std::string_view name) {
    for (std::string_view flag : {"purge", "json", "usage", "full-argv"}) {
        if (flag == name) {
            return true;
        }
    }
    return false;
}

/// The names some request schema takes a value for (argv.go schemaValue).
bool schema_value(std::string_view name) {
    for (std::string_view flag : {"project", "file-fd", "objects-fd", "modules-fd", "tip", "kind", "tar-fd",
                                  "tar-bytes", "tar-sha256", "op", "id", "base", "pid", "label"}) {
        if (flag == name) {
            return true;
        }
    }
    return false;
}

/// parseFlags (argv.go): the leading flags of a request's arguments into
/// name -> value; a boolean flag's entry is empty.
std::map<std::string, std::string> parse_request_flags(const std::vector<std::string> &args) {
    std::map<std::string, std::string> out;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "--" || arg.empty() || arg[0] != '-' || arg == "-") {
            break;
        }
        std::string name = arg;
        while (!name.empty() && name[0] == '-') {
            name.erase(0, 1);
        }
        const auto eq = name.find('=');
        if (eq != std::string::npos) {
            out[name.substr(0, eq)] = name.substr(eq + 1);
            continue;
        }
        if (!schema_bool(name) && i + 1 < args.size() &&
            (schema_value(name) || args[i + 1].empty() || args[i + 1][0] != '-')) {
            out[name] = args[i + 1];
            ++i;
            continue;
        }
        out[name] = "";
    }
    return out;
}

/// flagValue (argv.go): the value of -NAME in a command's arguments.
std::string flag_value(const std::vector<std::string> &args, std::string_view name) {
    const auto flags = parse_request_flags(args);
    const auto it = flags.find(std::string(name));
    return it == flags.end() ? std::string() : it->second;
}

/// fullArgv (argv.go): ref -> the full command line, from the live argv file
/// and its log_keep rotations, oldest first.
std::expected<std::map<std::string, std::vector<std::string>>, std::string> full_argv(const EngineConfig &cfg) {
    std::map<std::string, std::vector<std::string>> out;
    const std::string base = argv_file_path(cfg.log_file);
    // log_keep rotations and the live file - or only the live file when the
    // config leaves log_keep at 0 (Go's loop there starts at 0).
    const int64_t last = std::max<int64_t>(static_cast<int64_t>(cfg.log_keep), 0);
    for (int64_t i = last; i >= 0; --i) {
        const std::string path = i > 0 ? base + "." + std::to_string(i) : base;
        auto bytes = ovl::sys::stdfs::read(path);
        if (!bytes) {
            if (bytes.error() == ENOENT) {
                continue;
            }
            std::string why = std::strerror(bytes.error());
            if (!why.empty()) {
                why[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(why[0])));
            }
            return std::unexpected("full command lines are in " + path + ", readable by the service only: open " + path + ": " + why);
        }
        const std::string data(reinterpret_cast<const char *>(bytes->data()), bytes->size());
        std::size_t begin = 0;
        while (begin <= data.size()) {
            const auto nl = data.find('\n', begin);
            const std::string line = data.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin);
            begin = nl == std::string::npos ? data.size() + 1 : nl + 1;
            auto parsed = json::parse(line);
            if (!parsed || !parsed->is_object()) {
                continue;
            }
            const json::Value *ref = parsed->field("ref");
            const json::Value *argv = parsed->field("argv");
            if (ref == nullptr || ref->kind() != json::Value::Kind::String || ref->str().empty()) {
                continue;
            }
            std::vector<std::string> words;
            if (argv != nullptr && argv->kind() == json::Value::Kind::Array) {
                for (const json::Value &word : argv->array()) {
                    words.push_back(go_sprint(word));
                }
            }
            out[ref->str()] = std::move(words);
        }
    }
    return out;
}

/// recordArgv's words (argv.go): the full list when it is known (an old record
/// holds it inline, a new one by ref in FULL), else nothing.
std::optional<std::vector<std::string>> record_argv(const RecordFields &fields, std::string_view key,
                                                    const std::map<std::string, std::vector<std::string>> *full) {
    const json::Value *field = field_of(fields, key);
    if (field == nullptr) {
        return std::nullopt;
    }
    if (field->kind() == json::Value::Kind::Array) {
        std::vector<std::string> words;
        for (const json::Value &word : field->array()) {
            words.push_back(go_sprint(word));
        }
        return words;
    }
    if (field->kind() == json::Value::Kind::Object) {
        const json::Value *ref = field->field("ref");
        if (full == nullptr || ref == nullptr || ref->kind() != json::Value::Kind::String) {
            return std::nullopt;
        }
        const auto it = full->find(ref->str());
        if (it == full->end()) {
            return std::nullopt;
        }
        return it->second;
    }
    return std::nullopt;
}

/// utf8.DecodeRuneInString's acceptance: WIDTH and RUNE of the sequence at
/// TEXT[0] when it is well formed (RUNE_ERROR with width 1 otherwise).
std::pair<uint32_t, std::size_t> decode_rune(std::string_view text) {
    const unsigned char c = static_cast<unsigned char>(text[0]);
    if (c < 0x80) {
        return {c, 1};
    }
    std::size_t width = 0;
    uint32_t rune = 0;
    if (c >= 0xC2 && c <= 0xDF) {
        width = 2;
        rune = c & 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
        width = 3;
        rune = c & 0x0F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        width = 4;
        rune = c & 0x07;
    } else {
        return {0xFFFD, 1};
    }
    if (text.size() < width) {
        return {0xFFFD, 1};
    }
    for (std::size_t k = 1; k < width; ++k) {
        const unsigned char next = static_cast<unsigned char>(text[k]);
        if ((next & 0xC0) != 0x80) {
            return {0xFFFD, 1};
        }
        rune = rune << 6 | (next & 0x3F);
    }
    if ((width == 3 && rune < 0x800) || (width == 4 && (rune < 0x10000 || rune > 0x10FFFF)) ||
        (rune >= 0xD800 && rune <= 0xDFFF)) {
        return {0xFFFD, 1};
    }
    return {rune, width};
}

/// strings.ToValidUTF8(S, "\uFFFD"): every maximal run of invalid bytes
/// becomes one replacement character.
std::string to_valid_utf8(std::string_view text) {
    std::string out;
    std::size_t i = 0;
    while (i < text.size()) {
        auto [rune, width] = decode_rune(text.substr(i));
        if (width == 1 && rune == 0xFFFD && static_cast<unsigned char>(text[i]) >= 0x80) {
            out += "\xEF\xBF\xBD";
            // The rest of the maximal run that is invalid from here.
            std::size_t keep = i;
            while (i < text.size()) {
                auto [next_rune, next_width] = decode_rune(text.substr(i));
                if (!(next_width == 1 && next_rune == 0xFFFD)) {
                    break;
                }
                (void)keep;
                ++i;
            }
            continue;
        }
        out.append(text.substr(i, width));
        i += width;
    }
    return out;
}

/// cutUTF8 (argv.go): the longest prefix of S of at most N bytes that ends on
/// a rune boundary; invalid sequences become U+FFFD first.
std::string cut_utf8(std::string text, std::size_t n) {
    text = to_valid_utf8(text);
    if (text.size() <= n) {
        return text;
    }
    std::size_t at = n;
    while (at > 0 && (static_cast<unsigned char>(text[at]) & 0xC0) == 0x80) {
        --at;
    }
    return text.substr(0, at);
}

/// truncateArg (explain.go): an argument over argvLimit bytes cut on a rune
/// boundary, naming the bytes left; otherwise valid UTF-8 with every invalid
/// run replaced.
std::string truncate_arg(std::string_view arg) {
    if (arg.size() > kArgvLimit) {
        const std::string kept = cut_utf8(std::string(arg), kArgvLimit);
        return kept + "...(" + std::to_string(arg.size() - kept.size()) + " more bytes)";
    }
    return to_valid_utf8(arg);
}

/// command (explain.go): the command, its project and the count of further
/// arguments; full shows every argument, each cut at argvLimit.
std::string command_line(const std::vector<std::string> &argv, bool full) {
    if (argv.empty()) {
        return {};
    }
    if (full) {
        std::string out;
        for (const std::string &a : argv) {
            if (!out.empty()) {
                out.push_back(' ');
            }
            out += truncate_arg(a);
        }
        return out;
    }
    std::string out = argv[0];
    const std::vector<std::string> rest(argv.begin() + 1, argv.end());
    const std::string project = flag_value(rest, "project");
    if (!project.empty()) {
        out += " -project " + project;
    }
    return out + " (" + std::to_string(argv.size() - 1) + " arguments; -full-argv shows them)";
}

/// Whether a daemon request may carry COMMAND at all (daemon.go's
/// requestSchemas): dedentArgv hides nothing of a command the daemon admits.
bool request_known(std::string_view command) {
    for (std::string_view name : {"project", "up", "down", "ps", "config", "logs", "explain", "status", "list", "head",
                                  "sweep", "folder"}) {
        if (name == command) {
            return true;
        }
    }
    return false;
}

/// mentionsProject (git_source.go): the record names the project, directly or
/// by one of its snapshot names.
bool mentions_project(const RecordFields &fields, const std::string &name) {
    for (std::string_view key : {"project", "train"}) {
        if (const json::Value *value = field_of(fields, key); value != nullptr && value->kind() == json::Value::Kind::String && value->str() == name) {
            return true;
        }
    }
    // The audit log holds a command line as {command, project, args, ref}; an
    // old record holds the list.
    if (const json::Value *argv = field_of(fields, "argv"); argv != nullptr) {
        if (argv->kind() == json::Value::Kind::Object) {
            const json::Value *project = argv->field("project");
            if (project != nullptr && project->kind() == json::Value::Kind::String && project->str() == name) {
                return true;
            }
        }
        if (argv->kind() == json::Value::Kind::Array) {
            const std::vector<json::Value> &words = argv->array();
            for (std::size_t i = 0; i + 1 < words.size(); ++i) {
                if (words[i].kind() == json::Value::Kind::String && words[i].str() == "-project" &&
                    words[i + 1].kind() == json::Value::Kind::String && words[i + 1].str() == name) {
                    return true;
                }
            }
        }
    }
    for (std::string_view key : {"snapshot", "build", "parent", "layer"}) {
        if (const json::Value *value = field_of(fields, key); value != nullptr && value->kind() == json::Value::Kind::String) {
            const std::string &text = value->str();
            if (text.starts_with(name + ".") || text.starts_with("flat-" + name + ".")) {
                return true;
            }
        }
    }
    return false;
}

/// oidPattern: a full commit id.
bool oid_pattern(std::string_view text) {
    if (text.size() != 40 && text.size() != 64) {
        return false;
    }
    return std::all_of(text.begin(), text.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

/// dedentArgv (argv.go): the arguments an argv of a command today's daemon
/// does not admit carried after its flags, longest first.
std::vector<std::pair<std::string, std::string>> dedent_argv(const std::vector<std::string> &words) {
    std::vector<std::pair<std::string, std::string>> pairs;
    if (words.empty()) {
        return pairs;
    }
    if (request_known(words[0])) {
        return pairs;
    }
    std::size_t i = 1;
    while (i < words.size() && !words[i].empty() && words[i][0] == '-') {
        std::string trimmed = words[i];
        while (!trimmed.empty() && trimmed[0] == '-') {
            trimmed.erase(0, 1);
        }
        if (words[i].find('=') == std::string::npos && schema_value(trimmed)) {
            ++i;
        }
        ++i;
    }
    const std::vector<std::string> rest(words.begin() + 1, words.end());
    const std::string project = flag_value(rest, "project");
    for (std::size_t k = i; k < words.size(); ++k) {
        const std::string &a = words[k];
        if (a.size() >= 4 && (a.empty() || a[0] != '-') && !oid_pattern(a) && a != project) {
            pairs.emplace_back(a, "<arg>");
        }
    }
    // Go sorts its flat alternating []string, not logical pairs. Preserve that
    // order before passing adjacent entries to strings.NewReplacer.
    std::vector<std::string> flat;
    for (const auto &[from, to] : pairs) {
        flat.push_back(from);
        flat.push_back(to);
    }
    std::stable_sort(flat.begin(), flat.end(),
                     [](const std::string &x, const std::string &y) { return x.size() > y.size(); });
    pairs.clear();
    for (std::size_t at = 0; at + 1 < flat.size(); at += 2) {
        pairs.emplace_back(std::move(flat[at]), std::move(flat[at + 1]));
    }
    return pairs;
}

/// The free-text fields of a record redactFreeText rewrites (argv.go).
bool free_text_field(std::string_view key) {
    for (std::string_view name : {"msg", "error", "line", "verify_last_line", "after", "reason", "cause"}) {
        if (key == name) {
            return true;
        }
    }
    return false;
}

/// A text with every secret replaced (strings.NewReplacer: one pass, in the
/// replacer's order).
std::string replace_secrets(std::string text, const std::vector<std::pair<std::string, std::string>> &secrets) {
    if (secrets.empty()) {
        return text;
    }
    // strings.Replacer scans once: at each position the first pair (longest
    // first) that matches is replaced and the scan continues after it.
    std::string out;
    std::size_t at = 0;
    while (at < text.size()) {
        bool replaced = false;
        for (const auto &[from, to] : secrets) {
            if (!from.empty() && text.compare(at, from.size(), from) == 0) {
                out += to;
                at += from.size();
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            out.push_back(text[at]);
            ++at;
        }
    }
    return out;
}

/// redactValue (argv.go): every secret in the free-text fields of VALUE.
void redact_value(json::Value &value, const std::vector<std::pair<std::string, std::string>> &secrets) {
    if (secrets.empty()) {
        return;
    }
    if (value.kind() == json::Value::Kind::String) {
        value = json::Value::string(replace_secrets(value.str(), secrets));
        return;
    }
    if (value.kind() == json::Value::Kind::Array) {
        std::vector<json::Value> items = value.array();
        for (json::Value &item : items) {
            redact_value(item, secrets);
        }
        value = json::Value::array(std::move(items));
        return;
    }
    if (value.kind() == json::Value::Kind::Object) {
        std::vector<std::pair<std::string, json::Value>> fields = value.object();
        for (auto &[key, child] : fields) {
            if (free_text_field(key)) {
                redact_value(child, secrets);
            }
        }
        value = json::Value::object(std::move(fields));
    }
}

/// redactRecord (explain.go): the line logs shows of a record. Without full an
/// old release's inline list is summarized (argv as the command line, args as
/// its count) and the redacted object stays as it is; with full a list known
/// through FULL is shown whole, each argument cut at argvLimit.
std::string redact_record(const RecordFields &fields, bool full,
                          const std::map<std::string, std::vector<std::string>> *full_args) {
    RecordFields out = fields;
    for (auto &[key, value] : out) {
        // An old release's inline list: a current record's is the redacted
        // object, which is shown as the log holds it.
        if ((key != "argv" && key != "args") || value.kind() != json::Value::Kind::Array) {
            continue;
        }
        auto words = record_argv(fields, key, full_args);
        if (!words) {
            continue;
        }
        if (full) {
            std::vector<std::string> cut;
            for (const std::string &w : *words) {
                cut.push_back(truncate_arg(w));
            }
            value = json::Value::strings(cut);
        } else if (key == "argv") {
            value = json::Value::string(command_line(*words, false));
        } else {
            value = json::Value::string("(" + std::to_string(words->size()) + " arguments; -full-argv shows them)");
        }
    }
    return json::Value::object(std::move(out)).dump();
}

/// engineLogLine (argv.go): a line of the engine's own text log (slog text).
bool engine_log_line(std::string_view line) {
    if (!line.starts_with("time=")) {
        return false;
    }
    return line.find(" component=workspaced ") != std::string_view::npos ||
           line.find(" component=workspace ") != std::string_view::npos;
}

struct RequestSummary {
    std::string id, who, start, end, phase, outcome, cause, snapshot, exit;
    std::vector<std::string> words, invocations;
    const json::Value *argv_object = nullptr;
    std::size_t records = 0;
};

/// summarize (explain.go): derive the request's state from its ordered audit records.
RequestSummary summarize_request(const std::string &id, const std::vector<RecordFields> &records,
                                 const std::map<std::string, std::vector<std::string>> &full_args) {
    RequestSummary out;
    out.id = id;
    out.records = records.size();
    std::string last_error, refused_why, client_gone;
    bool finished = false;
    for (const RecordFields &fields : records) {
        const std::string message = field_str(fields, "msg");
        if (out.start.empty()) {
            out.start = field_str(fields, "time");
        }
        out.end = field_str(fields, "time");
        const std::string invocation = field_str(fields, "invocation");
        const std::string op = field_str(fields, "op");
        const std::string invocation_op = invocation + "/" + op;
        if (!invocation.empty() && op != "daemon" &&
            std::find(out.invocations.begin(), out.invocations.end(), invocation_op) == out.invocations.end()) {
            out.invocations.push_back(invocation_op);
        }
        const std::string peer_uid = field_str(fields, "peer_uid");
        if (!peer_uid.empty() && out.who.empty()) {
            out.who = "uid " + peer_uid + " pid " + field_str(fields, "peer_pid");
        }
        if (out.words.empty() && out.argv_object == nullptr) {
            if (auto words = record_argv(fields, "argv", &full_args)) {
                out.words = std::move(*words);
            }
            const json::Value *argv = field_of(fields, "argv");
            if (argv != nullptr && argv->kind() == json::Value::Kind::Object) {
                out.argv_object = argv;
            }
        }
        if (message.starts_with("build cancelled")) {
            out.phase = "build";
        } else if (message == "snapshot committed") {
            out.phase = "publish";
            out.snapshot = field_str(fields, "snapshot");
        } else if (message == "published") {
            out.phase = "published";
            const std::string snapshot = field_str(fields, "snapshot");
            if (!snapshot.empty()) {
                out.snapshot = snapshot;
            }
        } else if (message.starts_with("client request refused")) {
            out.phase = "admission";
            refused_why = field_str(fields, "error");
            if (refused_why.empty()) {
                refused_why = message;
            }
        } else if (field_str(fields, "event") == "client_gone") {
            client_gone = "the client went away (its connection to the daemon closed) at " + field_str(fields, "time") +
                          "; the daemon terminated the command";
        } else if (message == "client request finished") {
            finished = true;
            out.exit = field_str(fields, "exit");
        }
        if (field_str(fields, "level") == "ERROR" && op != "daemon" &&
            !std::regex_match(message, std::regex("^(build command: )?exit status [0-9]+$"))) {
            last_error = message;
        }
    }
    if (!refused_why.empty()) {
        out.outcome = "refused";
        out.cause = refused_why;
    } else if (!client_gone.empty()) {
        out.outcome = "cancelled: client gone";
        out.cause = client_gone;
        if (!out.phase.empty()) {
            out.outcome += " during " + out.phase;
        }
    } else if (!finished) {
        out.outcome = "unfinished (no terminal record: running, or its daemon stopped)";
        out.cause = last_error;
    } else if (out.exit == "0") {
        out.outcome = "succeeded";
    } else if (out.exit == std::to_string(kExitTemporary)) {
        out.outcome = "refused for now";
        out.cause = last_error;
    } else {
        out.outcome = "failed";
        out.cause = last_error;
    }
    if (!out.exit.empty()) {
        out.outcome += " (exit " + out.exit + ")";
    }
    return out;
}

/// shownCommand (argv.go): either full arguments, their redacted summary, or
/// the audit object's command/project/count fields.
std::string shown_command(const RequestSummary &summary, bool full) {
    if (!summary.words.empty()) {
        return command_line(summary.words, full);
    }
    if (summary.argv_object == nullptr) {
        return {};
    }
    const json::Value *command = summary.argv_object->field("command");
    const json::Value *count = summary.argv_object->field("args");
    const json::Value null = json::Value::null();
    std::string out = go_sprint(command == nullptr ? null : *command);
    if (const json::Value *project = summary.argv_object->field("project");
        project != nullptr && project->kind() == json::Value::Kind::String) {
        out += " -project " + project->str();
    }
    return out + " (" + go_sprint(count == nullptr ? null : *count) + " arguments; -full-argv shows them)";
}

/// logsOfRequest (explain.go): every audit record of request ID (command
/// lines redacted unless FULL), then its transcript.
int logs_of_request(const EngineConfig &cfg, const std::string &id, bool full) {
    std::map<std::string, std::vector<std::string>> full_args;
    if (full) {
        auto filled = full_argv(cfg);
        if (!filled) {
            return fail_with("logs -full-argv: " + filled.error());
        }
        full_args = std::move(*filled);
        // Who saw which command lines is itself on record (explain.go
        // logsOfRequest). auditLogger, unlike the request's client logger,
        // writes this disclosure to JSONL only.
        logger_warn("full argv disclosed", {{"event", "full_argv"}, {"subject", id}});
    }
    std::vector<RecordFields> records;
    auto read = read_audit(cfg, [&](const RecordFields &fields) {
        if (field_str(fields, "request") == id) {
            records.push_back(fields);
        }
    });
    if (!read) {
        return fail_with("logs: " + read.error());
    }
    for (const std::string &note : *read) {
        write_fd(STDOUT_FILENO, "# note: " + note + "\n");
    }
    // Go resolves argv from audit-argv.jsonl for redaction even without
    // -full-argv; that file changes display only when FULL is true.
    std::map<std::string, std::vector<std::string>> redact_args = full_args;
    if (!full) {
        auto resolved = full_argv(cfg);
        if (resolved) {
            redact_args = std::move(*resolved);
        }
    }
    std::vector<std::string> argv;
    for (const RecordFields &fields : records) {
        if (auto words = record_argv(fields, "argv", &redact_args)) {
            argv = *words;
            break;
        }
    }
    // hideSecrets: one redactor for the request, built from its argv; an
    // exec request from an earlier release keeps its secrets hidden in the
    // records' free text and in the transcript.
    std::vector<std::pair<std::string, std::string>> secrets;
    if (!full) {
        secrets = dedent_argv(argv);
        for (RecordFields &fields : records) {
            for (auto &[key, value] : fields) {
                if (free_text_field(key)) {
                    redact_value(value, secrets);
                }
            }
        }
    }
    std::string first;
    for (const RecordFields &fields : records) {
        if (const json::Value *obj = field_of(fields, "argv"); obj != nullptr && obj->kind() == json::Value::Kind::Object) {
            if (const json::Value *command = obj->field("command"); command != nullptr && first.empty()) {
                first = go_sprint(*command);
            }
        }
        write_fd(STDOUT_FILENO, redact_record(fields, full, &full_args) + "\n");
    }
    if (first.empty() && !argv.empty()) {
        first = argv[0];
    }
    const std::size_t found = records.size();
    if (first == "exec") {
        write_fd(STDOUT_FILENO, "# the command's output went to the client and is not retained\n");
    }
    const std::string path = join_path(join_path(parent_dir_of(cfg.log_file), "requests"), id + ".log");
    int transcript_failed = 0;
    auto file = ovl::sys::stdfs::read(path);
    if (file) {
        write_fd(STDOUT_FILENO, "# transcript " + path + "\n");
        const std::string data(reinterpret_cast<const char *>(file->data()), file->size());
        std::size_t begin = 0;
        while (begin < data.size()) {
            const auto nl = data.find('\n', begin);
            std::string line = data.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin);
            begin = nl == std::string::npos ? data.size() : nl + 1;
            // The engine's own log lines keep their fields; other lines (a
            // tool's output) are free text.
            if (!engine_log_line(line)) {
                line = replace_secrets(std::move(line), secrets);
            }
            write_fd(STDOUT_FILENO, line + "\n");
        }
    } else {
        transcript_failed = file.error();
    }
    if (found == 0 && transcript_failed != 0) {
        // Go's PathError: "open <path>: <strerror>", the syscall's own text
        // (glibc's leading capital folded to Go's lower case).
        std::string why = std::strerror(transcript_failed);
        if (!why.empty()) {
            why[0] = static_cast<char>(std::tolower(static_cast<unsigned char>(why[0])));
        }
        return fail_with("logs: no audit record of request " + id + " in " + cfg.log_file + " and no transcript (open " +
                         path + ": " + why + ")");
    }
    return 0;
}

/// logs (git_source.go): the audit log's records about one project (all of
/// them without one), the last 200, read from log_file alone.
int logs_project(const EngineConfig &cfg, const std::string &name) {
    if (cfg.log_file.empty()) {
        return fail_with("logs: the config has no log_file");
    }
    auto bytes = ovl::sys::stdfs::read(cfg.log_file);
    if (!bytes) {
        return fail_with("open " + cfg.log_file + ": " + ovl::sys::stdfs::io_error_text(bytes.error()));
    }
    const std::string data(reinterpret_cast<const char *>(bytes->data()), bytes->size());
    std::vector<std::string> lines;
    std::size_t begin = 0;
    while (begin < data.size()) {
        const auto nl = data.find('\n', begin);
        const std::string line = data.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin);
        begin = nl == std::string::npos ? data.size() : nl + 1;
        auto fields = record_fields(line);
        if (!fields) {
            continue; // an incomplete record (a writer killed mid-line): never shown, never fatal
        }
        if (!name.empty() && !mentions_project(*fields, name)) {
            continue;
        }
        lines.push_back(line);
    }
    if (lines.size() > 200) {
        lines.erase(lines.begin(), lines.end() - 200);
    }
    for (const std::string &line : lines) {
        write_fd(STDOUT_FILENO, line + "\n");
    }
    return 0;
}

/// showConfig (git_source.go): the stored project file(s). For one project a
/// file that does not load is its error; for all of them it is named on
/// stderr and the others are printed.
int show_config(const EngineConfig &cfg, const std::string &name) {
    std::vector<std::string> names{name};
    if (name.empty()) {
        std::string list_error;
        names = project_names(cfg, list_error);
        if (!list_error.empty()) {
            return fail_with(list_error);
        }
    }
    const ws::ProjectConfig pcfg = project_config_of(cfg);
    for (const std::string &n : names) {
        auto loaded = ws::load_project(pcfg, n);
        if (!loaded) {
            if (name.empty() && loaded.error().errno_value != ENOENT) {
                write_fd(STDERR_FILENO, "# " + n + ": broken: " + one_line(project_load_error_text(loaded.error())) + "\n");
                continue;
            }
            g_last_error = project_load_error_text(loaded.error());
            return kExitFailure;
        }
        if (names.size() > 1) {
            write_fd(STDOUT_FILENO, "# " + n + "\n");
        }
        write_fd(STDOUT_FILENO, loaded->file_text);
    }
    return 0;
}

/// usageError for one command (main.go:560-561, ops.go:35): the message alone,
/// which main.go's deferred func records. Measured on the daemon: a bad
/// positional answers with the message only, no usage text.
int command_usage_error(std::string_view command, std::string_view message) {
    (void)command;
    g_last_error = std::string(message);
    return kExitUsage;
}

/// parse_flags parses ARGV as Go's flag package does for a flag set DEFINING
/// only DEFINED (those in BOOLS take no value): -NAME VALUE, -NAME=VALUE,
/// --NAME, --NAME=VALUE; "--" ends the flags; -h/-help is ErrHelp; a flag the
/// set does not define and a flag given twice are errors, as the set is the
/// command's and has no other.
FlagSet parse_flags(const std::vector<std::string> &argv, const std::vector<std::string> &defined,
                    const std::vector<std::string> &bools) {
    FlagSet out;
    const auto is_defined = [&defined](const std::string &n) {
        return std::find(defined.begin(), defined.end(), n) != defined.end();
    };
    std::set<std::string> seen;
    std::size_t i = 0;
    for (; i < argv.size(); ++i) {
        const std::string &arg = argv[i];
        if (arg == "--") {
            ++i;
            break;
        }
        if (arg.size() < 2 || arg[0] != '-') {
            break;
        }
        std::string name = arg.substr(1);
        bool dashed = false;
        if (!name.empty() && name[0] == '-') {
            dashed = true;
            name.erase(0, 1);
            if (name.empty()) {
                break; // "--" alone was handled above; a lone "--x" is a flag
            }
            if (!is_defined(name) && name.find('=') == std::string::npos) {
                break;
            }
        }
        std::string value;
        bool has_value = false;
        const auto eq = name.find('=');
        if (eq != std::string::npos) {
            value = name.substr(eq + 1);
            name = name.substr(0, eq);
            has_value = true;
        }
        if (!is_defined(name)) {
            if (!dashed && !has_value && (name == "h" || name == "help")) {
                out.help = true;
                return out;
            }
            out.error = "flag provided but not defined: -" + name;
            return out;
        }
        if (seen.count(name) != 0) {
            out.error = "flag redefined: " + name;
            return out;
        }
        seen.insert(name);
        const bool is_bool = std::find(bools.begin(), bools.end(), name) != bools.end();
        if (!has_value) {
            if (is_bool) {
                value = "true";
            } else {
                if (i + 1 >= argv.size()) {
                    out.error = "flag needs an argument: -" + name;
                    return out;
                }
                value = argv[++i];
            }
        }
        out.values[name] = value;
    }
    for (; i < argv.size(); ++i) {
        out.positional.push_back(argv[i]);
    }
    return out;
}

/// logger_warn: a WARN record through auditLogger after the request's own
/// attributes (component, op, request, invocation, pid). auditLogger is not
/// the client logger, so this writes JSONL only.
void logger_warn(std::string_view message, const std::vector<std::pair<std::string, std::string>> &attrs) {
    const std::string when = now_rfc3339();
    const std::vector<std::pair<std::string, std::string>> base = {
        {"component", std::string(kProgramName)},
        {"op", g_op},
        {"request", g_request_id},
        {"invocation", g_invocation},
        {"pid", std::to_string(sysx::get_pid())},
    };
    if (g_log_cfg == nullptr || g_log_cfg->log_file.empty()) {
        return;
    }
    std::string line = "{\"time\":" + slog_json_string(when) + ",\"level\":\"WARN\",\"msg\":" + slog_json_string(message);
    for (const auto &item : base) {
        line += ",\"" + item.first + "\":" + slog_json_string(item.second);
    }
    for (const auto &item : attrs) {
        line += ",\"" + item.first + "\":" + slog_json_string(item.second);
    }
    line += "}\n";
    auto fd = open_rotating_path(g_log_cfg->log_file, static_cast<int64_t>(g_log_cfg->log_max_bytes),
                                 static_cast<int>(g_log_cfg->log_keep), kAuditLogMode,
                                 std::chrono::milliseconds{5000});
    if (!fd) {
        return;
    }
    (void)ovl::sys::stdfs::write_all(fd->as_raw_fd(), line);
}


// config (daemon.go:105, main.go:475-476): showConfig -project P, the stored
// project file of P (project.go loadProject: "does not exist on this service"
// when there is no record), or every stored project's file in name order,
// each named on stderr when it does not load.
int cmd_config(const EngineConfig &cfg, const std::vector<std::string> &args) {
    const FlagSet flags = parse_flags(args, {"config", "project"}, {});
    if (flags.help) {
        return 0;
    }
    if (!flags.error.empty()) {
        return command_usage_error("config", flags.error);
    }
    if (!flags.positional.empty()) {
        return command_usage_error("config", "config takes no positional arguments");
    }
    return show_config(cfg, flags.values.count("project") != 0 ? flags.values.at("project") : std::string());
}

// logs (daemon.go:106, main.go:477-484): logs ID, the audit records of one
// request and its transcript (logsOfRequest); logs -project P, the log's last
// 200 records about P (git_source.go logs); logs, all of the last 200.
int cmd_logs(const EngineConfig &cfg, const std::vector<std::string> &args) {
    const FlagSet flags = parse_flags(args, {"config", "full-argv", "project"}, {"full-argv"});
    if (flags.help) {
        return 0;
    }
    const bool full = flags.values.count("full-argv") != 0 && flags.values.at("full-argv") == "true";
    // main.go gives a read-only logs request no audit logger, except that
    // -full-argv must audit both its disclosure and a possible failure.
    if (full) {
        g_log_cfg = const_cast<EngineConfig *>(&cfg);
    }
    const std::string project = flags.values.count("project") != 0 ? flags.values.at("project") : std::string();
    // main.go:477-479: the request's id route takes the one positional id
    // with or without -full-argv; everything else is the project form.
    if (flags.error.empty() && project.empty() && flags.positional.size() == 1 &&
        request_id_ok(flags.positional[0])) {
        return logs_of_request(cfg, flags.positional[0], full);
    }
    if (!flags.error.empty()) {
        return command_usage_error("logs", flags.error);
    }
    if (!flags.positional.empty()) {
        return command_usage_error(
            "logs", "logs takes -project P (its last 200 records) or one request id (all its records and its transcript)");
    }
    return logs_project(cfg, project);
}


// explain (main.go:485-486, explain.go): summarize one request, or all requests
// whose records mention one full commit id. It is read-only unless -full-argv
// deliberately discloses service-only argv data.
int cmd_explain(const EngineConfig &cfg, const std::vector<std::string> &args) {
    const FlagSet flags = parse_flags(args, {"config", "full-argv"}, {"full-argv"});
    if (flags.help) {
        return 0;
    }
    if (!flags.error.empty()) {
        return command_usage_error("explain", flags.error);
    }
    if (flags.positional.size() != 1 || !(request_id_ok(flags.positional[0]) || oid_pattern(flags.positional[0]))) {
        return command_usage_error("explain", "explain takes one request id (12 hex digits), or one full commit id");
    }
    const std::string key = flags.positional[0];
    const bool full = flags.values.count("full-argv") != 0 && flags.values.at("full-argv") == "true";
    std::map<std::string, std::vector<std::string>> full_args;
    if (full) {
        // explain.go records disclosure before attempting to read the protected
        // argv file; the request-level sink is already enabled by request_main.
        logger_warn("full argv disclosed", {{"event", "full_argv"}, {"subject", key}});
        auto filled = full_argv(cfg);
        if (!filled) {
            return fail_with("explain -full-argv: " + filled.error());
        }
        full_args = std::move(*filled);
    } else if (auto filled = full_argv(cfg)) {
        full_args = std::move(*filled);
    }
    std::map<std::string, std::vector<RecordFields>> by_id;
    std::vector<std::string> carried;
    auto read = read_audit(cfg, [&](const RecordFields &fields) {
        const std::string id = field_str(fields, "request");
        if (id.empty()) {
            return;
        }
        by_id[id].push_back(fields);
        if (key.size() > 12 && value_mentions(json::Value::object(fields), key) &&
            std::find(carried.begin(), carried.end(), id) == carried.end()) {
            carried.push_back(id);
        }
    });
    if (!read) {
        return fail_with("explain: " + read.error());
    }
    for (const std::string &note : *read) {
        write_fd(STDOUT_FILENO, "note: " + note + "\n");
    }
    auto redact = [&](std::vector<RecordFields> &records) {
        if (full) {
            return;
        }
        std::vector<std::string> argv;
        for (const RecordFields &fields : records) {
            if (auto words = record_argv(fields, "argv", &full_args); words && !words->empty()) {
                argv = std::move(*words);
                break;
            }
        }
        const auto secrets = dedent_argv(argv);
        for (RecordFields &fields : records) {
            for (auto &[name, value] : fields) {
                if (free_text_field(name)) {
                    redact_value(value, secrets);
                }
            }
        }
    };
    if (key.size() == 12) {
        auto it = by_id.find(key);
        if (it == by_id.end()) {
            return fail_with("explain: no audit record of request " + key + " in " + cfg.log_file + " (rotated files included)");
        }
        redact(it->second);
        const RequestSummary summary = summarize_request(key, it->second, full_args);
        const auto line = [](std::string_view name, const std::string &value) {
            if (!value.empty()) {
                write_fd(STDOUT_FILENO, std::string(name) + std::string(12 - name.size(), ' ') + value + "\n");
            }
        };
        line("request", summary.id);
        line("who", summary.who);
        line("when", summary.start + " .. " + summary.end);
        line("command", shown_command(summary, full));
        line("phase", summary.phase);
        line("outcome", summary.outcome);
        line("cause", summary.cause);
        line("snapshot", summary.snapshot);
        std::string invocations;
        for (const std::string &item : summary.invocations) {
            if (!invocations.empty()) invocations += " ";
            invocations += item;
        }
        line("processes", invocations);
        line("log", std::string(kProgramName) + " logs " + summary.id + " (" + std::to_string(summary.records) + " audit records)");
        return 0;
    }
    if (carried.empty()) {
        return fail_with("explain: no request in " + cfg.log_file + " (rotated files included) carried " + key);
    }
    if (carried.size() > 20) {
        write_fd(STDOUT_FILENO, "commit " + key + ": " + std::to_string(carried.size()) + " requests, the last 20 shown\n");
        carried.erase(carried.begin(), carried.end() - 20);
    } else {
        write_fd(STDOUT_FILENO, "commit " + key + ": " + std::to_string(carried.size()) + " requests\n");
    }
    for (const std::string &id : carried) {
        auto &records = by_id[id];
        redact(records);
        const RequestSummary summary = summarize_request(id, records, full_args);
        std::string line = id + " " + summary.start + " " + summary.who + " | " + shown_command(summary, full) + " | " + summary.outcome;
        if (!summary.cause.empty()) line += " | cause: " + summary.cause;
        if (!summary.snapshot.empty()) line += " | snapshot " + summary.snapshot;
        write_fd(STDOUT_FILENO, line + "\n");
    }
    return 0;
}

// The operator's `sweep` as a request child runs it (control_sweep.hpp): the
// command line with the daemon's `-config FILE` already in it, its names and
// result line on stdout, its refusal record on stderr, and its exit code.
//
// The id line is this file's, written once above (Go's setupLogging as the
// child opens its logger), so the one control_sweep_run would write first is
// dropped here: the same child, one line. It is Go's line for the request,
// `workspaced: request <id> (explain: workspaced explain <id>)`, which run's
// stderr_text starts with when the request names an id and is not quiet.
int cmd_sweep(const std::vector<std::string> &argv) {
    const std::string id = sysx::get_env(control::kRequestEnv);
    const std::string peer_uid = sysx::get_env("BUILD_SNAPSHOTTER_PEER_UID");
    ws::ControlSweepRun run = ws::control_sweep_run(argv, peer_uid.empty() ? 0 : std::strtol(peer_uid.c_str(), nullptr, 10));
    std::string err = run.stderr_text;
    const std::string id_line = std::string(kProgramName) + ": request " + id + " (explain: " + std::string(kProgramName) +
                                " explain " + id + ")\n";
    if (!id.empty() && err.starts_with(id_line)) {
        err.erase(0, id_line.size());
    }
    write_fd(STDOUT_FILENO, run.stdout_text);
    write_fd(STDERR_FILENO, err);
    return run.code;
}

std::string remove_usage() {
    return "Usage of remove:\n  -apply\n    \tperform removals; without it only the plan is printed\n"
           "  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n";
}

int remove_usage_error(std::string_view message) {
    write_fd(STDERR_FILENO, std::string(message) + "\n" + remove_usage());
    const std::string when = now_rfc3339();
    write_fd(STDERR_FILENO, "time=" + text_value(when) + " level=ERROR msg=" + text_value(message) +
                             " component=" + std::string(kProgramName) + " exit=2\n");
    return kExitUsage;
}

int cmd_remove(const EngineConfig &cfg, const FlagSet &flags) {
    if (flags.positional.size() != 1) {
        return command_usage_error("remove", "remove requires exactly one snapshot name");
    }
    const bool apply = flags.values.count("apply") != 0 && flags.values.at("apply") == "true";
    const std::string &snapshot = flags.positional[0];
    GcSweepConfig remove_cfg;
    remove_cfg.root = cfg.root;
    remove_cfg.state = cfg.state;
    remove_cfg.projects = cfg.projects;
    auto removed = gc_safe_remove(remove_cfg, snapshot, apply,
                                  std::chrono::milliseconds(static_cast<long long>(cfg.lock_timeout_seconds) * 1000));
    if (!removed) {
        return fail_with(removed.error().to_string());
    }
    if (!apply) {
        write_fd(STDOUT_FILENO, "would remove " + snapshot + " (committed leaf, unprotected); rerun with -apply\n");
        return 0;
    }
    const std::string when = now_rfc3339();
    const std::string invocation = g_invocation;
    const std::string pid = std::to_string(sysx::get_pid());
    const std::string text = "time=" + text_value(when) + " level=INFO msg=\"snapshot removed\" component=" +
                             std::string(kProgramName) + " op=remove request=" + g_request_id +
                             " invocation=" + invocation + " pid=" + pid + " snapshot=" + text_value(removed->name) +
                             " parent=" + text_value(removed->parent) + "\n";
    write_fd(STDERR_FILENO, text);
    if (g_log_cfg != nullptr && !g_log_cfg->log_file.empty()) {
        const std::string line = "{\"time\":" + slog_json_string(when) +
                                 ",\"level\":\"INFO\",\"msg\":\"snapshot removed\",\"component\":\"" +
                                 std::string(kProgramName) + "\",\"op\":\"remove\",\"request\":" +
                                 slog_json_string(g_request_id) + ",\"invocation\":" + slog_json_string(invocation) +
                                 ",\"pid\":" + slog_json_string(pid) + ",\"snapshot\":" +
                                 slog_json_string(removed->name) + ",\"parent\":" + slog_json_string(removed->parent) + "}\n";
        auto fd = open_rotating_path(g_log_cfg->log_file, static_cast<int64_t>(g_log_cfg->log_max_bytes),
                                     static_cast<int>(g_log_cfg->log_keep), kAuditLogMode,
                                     std::chrono::milliseconds{5000});
        if (fd) {
            (void)ovl::sys::stdfs::write_all(fd->as_raw_fd(), line);
        }
    }
    write_fd(STDOUT_FILENO, "removed " + snapshot + "\n");
    if (auto cleaned = gc_cleanup_backend(remove_cfg); !cleaned) {
        return fail_with(cleaned.error().to_string());
    }
    return 0;
}

} // namespace

// `--request <command> [flags...]`: the request child of the control server,
// the engine's first process of a daemon request (setupLogging). Its stderr is
// the client's; it prints the request banner and leaves stdout empty.
int request_main(int argc, char **argv) {
    if (argc < 3 || std::string_view(argv[1]) != "--request") {
        write_fd(STDERR_FILENO, "commands: --request COMMAND is required\n");
        return 2;
    }
    const std::string command = argv[2];
    std::vector<std::string> args;
    for (int i = 3; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    // main.go parses remove's flags before loadConfig and setupLogging. Flag
    // refusals therefore have neither a request banner nor a request-id record;
    // -h/-help prints only Go flag's usage and exits successfully.
    FlagSet remove_flags;
    if (command == "remove") {
        remove_flags = parse_flags(args, {"apply", "config"}, {"apply"});
        if (remove_flags.help) {
            write_fd(STDERR_FILENO, remove_usage());
            return 0;
        }
        if (!remove_flags.error.empty()) {
            return remove_usage_error(remove_flags.error);
        }
    }
    // A file or document that does not load at all is the loader's failure; a
    // document validate refuses is the loader's record too, and the request
    // stops there (Go's runtime gate refuses it with the same sentence). No
    // banner and no second record: the loader wrote its own.
    const std::string config_path = command == "remove" && remove_flags.values.count("config") != 0
                                        ? remove_flags.values.at("config")
                                        : sysx::get_env(kConfigEnv);
    auto cfg = load_config_or_refusal(config_path);
    if (!cfg) {
        // Go's config loader returns its original os.PathError through main's
        // deferred logger. The older request-child wording is retained for the
        // other commands; remove now follows its Go flag/config sequence.
        if (command == "remove" && cfg.error().starts_with("commands: read config ") &&
            cfg.error().ends_with(": no such file")) {
            const std::string message = "config loader: read " + config_path + ": open " + config_path +
                                        ": no such file or directory";
            write_fd(STDERR_FILENO, slog_text(message, {{"component", std::string(kProgramName)},
                                                        {"exit", std::to_string(kExitFailure)}}));
        } else {
            write_fd(STDERR_FILENO, cfg.error().starts_with("time=") ? cfg.error() + "\n" : config_refusal_text(cfg.error()));
        }
        return kExitFailure;
    }
    if (!cfg->error.empty()) {
        write_fd(STDERR_FILENO, cfg->error_record.empty() ? cfg->error + "\n" : cfg->error_record);
        return kExitFailure;
    }
    // main.go keeps setupLogging on its discard logger for every read-only
    // command. logs -full-argv enables its audit sink in cmd_logs because
    // revealing argv is itself an audited disclosure.
    g_log_cfg = nullptr;
    const bool read_only = command == "status" || command == "ps" || command == "list" ||
                           command == "head" || command == "config" || command == "logs" || command == "explain";
    if (!read_only) {
        g_log_cfg = &*cfg;
    }
    // main.go enables the audit sink before dispatch for any -full-argv
    // request, so even an argument or service-only-file refusal is recorded.
    if (command == "logs" || command == "explain") {
        const FlagSet disclosure = parse_flags(args, {"config", "full-argv", "project"}, {"full-argv"});
        if (disclosure.values.count("full-argv") != 0 && disclosure.values.at("full-argv") == "true") {
            g_log_cfg = &*cfg;
        }
    }
    g_request_id = sysx::get_env(control::kRequestEnv);
    g_invocation = control::new_request_id();
    g_op = command;
    // setupLogging's topOfRequest branch (ops.go): only daemon requests have
    // a request id and therefore an id line; operator invocations do not.
    if (!g_request_id.empty() && sysx::get_env(control::kRequestQuietEnv) != "1") {
        write_fd(STDERR_FILENO, std::string(kProgramName) + ": request " + g_request_id + " (explain: " +
                                    std::string(kProgramName) + " explain " + g_request_id + ")\n");
    }
    g_last_error.clear();
    g_recorded = false;
    int code = kExitFailure;
    if (command == "status") {
        code = cmd_status(*cfg, args);
    } else if (command == "ps") {
        code = cmd_ps(*cfg);
    } else if (command == "list") {
        code = cmd_list(*cfg, args);
    } else if (command == "head") {
        code = cmd_head(*cfg);
    } else if (command == "config") {
        code = cmd_config(*cfg, args);
    } else if (command == "logs") {
        code = cmd_logs(*cfg, args);
    } else if (command == "explain") {
        code = cmd_explain(*cfg, args);
    } else if (command == "sweep") {
        // The operator's sweep (W8A, control_sweep.hpp): its run writes the
        // request's records itself, so main.go's deferred func logs nothing
        // more (the record of a failed request is already the sweep's).
        std::vector<std::string> request;
        request.push_back(command);
        request.insert(request.end(), args.begin(), args.end());
        code = cmd_sweep(request);
        g_recorded = true;
    } else if (command == "remove") {
        code = cmd_remove(*cfg, remove_flags);
    }
    // explain's usageError is returned to main.go's deferred logger and must
    // reach the client and audit sink; remove keeps its own usage record.
    if (code == kExitUsage && command != "remove" && command != "explain") {
        g_recorded = true;
    }
    if (code != 0 && !g_recorded) {
        // A command that failed without naming its error leaves main.go's
        // dispatch no error of its own, so the deferred func's record carries
        // the exit status (logger.Error(err, "exit", code)). A command that
        // set its own message through fail_with keeps it: that text is the
        // error Go's command returned, which the record's msg holds.
        if (g_last_error.empty()) {
            g_last_error = "exit status " + std::to_string(code);
        }
        log_error(code);
    }
    return code;
}

bool domain_command(std::string_view name) {
    // sweep is W8A's domain (control_sweep.hpp) and runs here, through
    // request_main's sweep branch: the server spawns the child as --request
    // once this says yes, and the stub's own sweep branch is then unreachable.
    return name == "status" || name == "ps" || name == "list" || name == "head" || name == "config" ||
           name == "logs" || name == "explain" || name == "sweep" || name == "remove";
}

// fill_config reads the fields of PARSED into a config at PATH and says whether
// the document is complete enough to run a command. The flow below is one
// sequence: load_config raises the whole floor on top of it, and
// load_config_or_refusal returns it with the loader's own refusal inside.
struct Filled {
    EngineConfig cfg;
    /// Every field a request needs (the paths, the thresholds) was present and
    /// of its type, so a command can run even though validate refuses the
    /// document for a value it does not accept (user_quota=sometimes).
    bool complete = false;
};

Filled fill_config(const json::Value &parsed, std::string path) {
    EngineConfig cfg;
    cfg.path = std::move(path);
    cfg.root = json_string(parsed.field("root"));
    cfg.socket = json_string(parsed.field("socket"));
    cfg.state = json_string(parsed.field("state"));
    cfg.view = json_string(parsed.field("view"));
    cfg.projects = json_string(parsed.field("projects"));
    cfg.log_file = json_string(parsed.field("log_file"));
    cfg.previous_log_file = json_string(parsed.field("previous_log_file"));
    cfg.user_quota = json_string(parsed.field("user_quota"));
    const int64_t min_free = json_int(parsed.field("min_free_bytes"), 0);
    const int64_t max_backend = json_int(parsed.field("max_backend_bytes"), 0);
    cfg.min_free_bytes = min_free < 0 ? 0 : static_cast<uint64_t>(min_free);
    cfg.max_backend_bytes = max_backend < 0 ? 0 : static_cast<uint64_t>(max_backend);
    if (const json::Value *paths = parsed.field("project_paths");
        paths != nullptr && paths->kind() == json::Value::Kind::Array) {
        for (const json::Value &item : paths->array()) {
            if (item.kind() == json::Value::Kind::String) {
                cfg.project_paths.push_back(item.str());
            }
        }
    }
    cfg.log_max_bytes = static_cast<uint64_t>(json_int(parsed.field("log_max_bytes"), 0));
    cfg.log_keep = static_cast<uint64_t>(json_int(parsed.field("log_keep"), 0));
    // The recovery pass's two timers (journal.go). A key the file does not
    // name is Go's struct zero, which validate refuses (< 1) exactly as it
    // refuses any other zero, so no default is invented here.
    const int64_t reap = json_int(parsed.field("reap_interval_seconds"), 0);
    cfg.reap_interval_seconds = reap < 0 ? 0 : static_cast<int>(reap);
    const int64_t lock_timeout = json_int(parsed.field("lock_timeout_seconds"), 0);
    cfg.lock_timeout_seconds = lock_timeout < 0 ? 0 : static_cast<int>(lock_timeout);
    const auto string_field = [&parsed](const char *name) {
        const json::Value *field = parsed.field(name);
        return field == nullptr || field->kind() == json::Value::Kind::String;
    };
    const auto int_field = [&parsed](const char *name) {
        const json::Value *field = parsed.field(name);
        return field == nullptr || field->kind() == json::Value::Kind::Int;
    };
    bool complete = true;
    for (const char *name : {"root", "socket", "state", "view", "projects", "log_file", "previous_log_file", "user_quota"}) {
        complete = complete && string_field(name);
    }
    for (const char *name : {"min_free_bytes", "max_backend_bytes", "log_max_bytes", "log_keep"}) {
        complete = complete && int_field(name);
    }
    if (const json::Value *paths = parsed.field("project_paths");
        paths != nullptr && paths->kind() == json::Value::Kind::Array) {
        for (const json::Value &item : paths->array()) {
            complete = complete && item.kind() == json::Value::Kind::String;
        }
    }
    return Filled{std::move(cfg), complete};
}


std::expected<EngineConfig, std::string> load_config(std::string path) {
    bool missing = false;
    const std::string body = read_file(path, &missing);
    if (missing || body.empty()) {
        return std::unexpected("commands: read config " + path + ": " +
                               (missing ? std::string("no such file") : std::string("empty")));
    }
    auto parsed = json::parse(body);
    if (!parsed || !parsed->is_object()) {
        return std::unexpected("commands: parse config " + path + ": " +
                               (parsed ? std::string("not an object") : parsed.error()));
    }
    EngineConfig cfg = fill_config(*parsed, std::move(path)).cfg;
    if (json_int(parsed->field("min_free_bytes"), 0) < 0 || json_int(parsed->field("max_backend_bytes"), 0) < 0) {
        return std::unexpected("commands: config " + cfg.path + ": min_free_bytes and max_backend_bytes must be >= 0");
    }
    // Config.validate (config.go): user_quota is one of the three values.
    // Refused here, as Go's config loader refuses it.
    if (cfg.user_quota != "auto" && cfg.user_quota != "required" && cfg.user_quota != "off") {
        // The sentence is not clipped here nor in config_loader_record: the
        // record carries the whole loader error.
        EngineConfig refused = cfg;
        refused.error = "config loader: " + cfg.path +
                        ": user_quota must be auto, required or off, got " + go_quote(cfg.user_quota);
        refused.error_record = config_loader_record(cfg, refused.error);
        return refused;
    }
    if (cfg.root.empty() || cfg.state.empty() || cfg.socket.empty() || cfg.view.empty()) {
        return std::unexpected("commands: config " + cfg.path + " is missing root, socket, state or view");
    }
    return cfg;
}

std::expected<EngineConfig, std::string> load_config_or_refusal(std::string path) {
    // load_config without the raised floor: a document validate refuses still
    // carries every path the request needs, so the loader's error goes into
    // EngineConfig::error instead of replacing the document. The document is
    // read ONCE here (field by field), so a file that changes underneath a run
    // cannot make the document and its refusal disagree.
    bool missing = false;
    const std::string body = read_file(path, &missing);
    if (missing || body.empty()) {
        return std::unexpected("commands: read config " + path + ": " +
                               (missing ? std::string("no such file") : std::string("empty")));
    }
    auto parsed = json::parse(body);
    if (!parsed || !parsed->is_object()) {
        return std::unexpected("commands: parse config " + path + ": " +
                               (parsed ? std::string("not an object") : parsed.error()));
    }
    Filled filled = fill_config(*parsed, std::move(path));
    if (!filled.complete) {
        // A field a command reads has the wrong type: Go's encoding/json fails
        // the load, and there is no document to run that command with.
        return std::unexpected("config loader: " + filled.cfg.path + ": a field has the wrong type");
    }
    // The two numeric fields validate refuses at their floor (config.go
    // validate): Go's loader returns validate's sentence, and Go's daemon
    // start (loadConfig) exits with it before it serves. The refusal goes into
    // the document like the quota's, so a server started over this document
    // has the reason for its stderr and runs no pass (serve()).
    std::vector<std::string> numeric;
    if (filled.cfg.lock_timeout_seconds < 1) {
        numeric.push_back("lock_timeout_seconds must be at least 1");
    }
    if (filled.cfg.reap_interval_seconds < 1) {
        numeric.push_back("reap_interval_seconds must be at least 1");
    }
    if (!numeric.empty()) {
        std::string sentence;
        for (const std::string &problem : numeric) {
            sentence += sentence.empty() ? problem : "; " + problem;
        }
        filled.cfg.error = "config loader: " + filled.cfg.path + ": " + sentence;
        filled.cfg.error_record = config_loader_record(filled.cfg, filled.cfg.error);
        return filled.cfg;
    }
    // The refusal in the order validate checks it (config.go validate).
    if (json_int(parsed->field("min_free_bytes"), 0) < 0 || json_int(parsed->field("max_backend_bytes"), 0) < 0) {
        return std::unexpected("commands: config " + filled.cfg.path +
                               ": min_free_bytes and max_backend_bytes must be >= 0");
    }
    const std::string &quota = filled.cfg.user_quota;
    if (quota != "auto" && quota != "required" && quota != "off") {
        filled.cfg.error = "config loader: " + filled.cfg.path +
                           ": user_quota must be auto, required or off, got " + go_quote(quota);
        filled.cfg.error_record = config_loader_record(filled.cfg, filled.cfg.error);
    } else if (filled.cfg.root.empty() || filled.cfg.state.empty() || filled.cfg.socket.empty() ||
               filled.cfg.view.empty()) {
        return std::unexpected("commands: config " + filled.cfg.path + " is missing root, socket, state or view");
    }
    return filled.cfg;
}

std::expected<EngineConfig, std::string> load_serving_config(const std::string &path) {
    // Go's dispatch runs loadConfig (validate included) before daemon(), so any
    // refusal stops the start; serve() exits 1 on this error (ruling R19). A
    // document rewritten under a running server is re-read by each request
    // child and refused per request, as Go's request child does.
    return load_config_or_refusal(path);
}

namespace {

/// loadProjectsForPass(cfg, "engine paths") (project.go:496): every stored
/// project that loads, in name order, for its file's path. Only a projects
/// directory that cannot be listed fails the pass, and enginePaths ignores
/// that failure (Go's `loaded, _, _ :=`), so an unreadable one has no files.
std::vector<std::string> engine_project_paths(const EngineConfig &cfg) {
    if (cfg.projects.empty()) {
        return {};
    }
    std::vector<std::string> names;
    if (auto listing = ovl::sys::stdfs::read_dir(cfg.projects)) {
        for (const ovl::sys::stdfs::DirEntry &entry : *listing) {
            if (entry.name.size() >= 5 && entry.name.ends_with(".json")) {
                names.push_back(entry.name.substr(0, entry.name.size() - 5));
            }
        }
    }
    std::sort(names.begin(), names.end());
    ProjectConfig projects_cfg;
    projects_cfg.layout.projects = cfg.projects;
    projects_cfg.project_paths = cfg.project_paths;
    projects_cfg.config_path = cfg.path;
    std::vector<std::string> paths;
    for (const std::string &name : names) {
        auto project = load_project(projects_cfg, name);
        if (project && !project->file.path.empty()) {
            paths.push_back(project->file.path);
        }
    }
    return paths;
}

/// serviceCgroup (spaceloop.go:758): the daemon's delegated cgroup, "" when
/// none (the sampler then reads selfCgroup, as Go's sampleSpace does). This
/// daemon joins no cgroup of its own (setupJobCgroups is jobcgroup.go), so
/// Go's package variable stays empty and the sample reads the cgroup the
/// daemon was started in.
std::string service_cgroup() { return {}; }

/// Under what service Cgroups.service would be after setupJobCgroups
/// (jobcgroup.go): OWN, or its parent when OWN is already the leaf.
std::string service_cgroup_of(const std::string &own) {
    // Go's filepath.Base(own) == "daemon". Test the complete suffix rather
    // than retaining a view into a temporary substring.
    if (!own.ends_with("/daemon")) {
        return own;
    }
    return own.substr(0, own.size() - std::string_view("/daemon").size());
}

/// strings.Fields: the runs of Go's White_Space (space, tab, newline, the
/// other Unicode spaces); the config documents in these tests use ASCII, and
/// a cgroup.procs or cgroup.controllers line holds digits and spaces.
std::vector<std::string> strings_fields(const std::string &text) {
    std::vector<std::string> out;
    std::size_t at = 0;
    const auto is_space = [](char c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
    };
    while (at < text.size()) {
        while (at < text.size() && is_space(text[at])) {
            ++at;
        }
        const std::size_t start = at;
        while (at < text.size() && !is_space(text[at])) {
            ++at;
        }
        if (at > start) {
            out.push_back(text.substr(start, at - start));
        }
    }
    return out;
}

/// slices.Contains(strings.Fields(TEXT), WANT).
bool has_fields_word(const std::string &text, std::string_view want) {
    for (const std::string &word : strings_fields(text)) {
        if (word == want) {
            return true;
        }
    }
    return false;
}


} // namespace

/// cgroup_delegation_check_of, defined below its own description with the rest
/// of setupJobCgroups' check.
std::string cgroup_delegation_check_of(const EnginePaths &paths);

/// startSpaceLoop's inputs (spaceloop.go:1039-1092): what it reads from the
/// Config and the package variables before the ledger exists.
SpaceLoopInputs space_loop_inputs(const EngineConfig &cfg) {
    SpaceLoopInputs inputs;
    inputs.engine_paths = engine_paths(cfg.root, cfg.state, cfg.projects, engine_project_paths(cfg));
    inputs.root = cfg.root;
    inputs.quota.user_quota = cfg.user_quota;
    inputs.folder_state_dir = join_path(cfg.state, "folders");
    inputs.service_cgroup = service_cgroup();
    // setupJobCgroups' refusal, read under inputs.cgroup_paths (/sys/fs/cgroup
    // unless the caller stands the host in a fixture), which is also the root
    // a sampler measuring these inputs reads.
    inputs.delegation_error = ws::commands::cgroup_delegation_check(inputs);
    return inputs;
}

/// setupJobCgroups' check and cgroup.subtree_control write
/// (jobcgroup.go:35-80). This process does not move itself to the daemon leaf,
/// but otherwise preserves Go's branch order and failure frames.
std::string cgroup_delegation_check_of(const EnginePaths &paths) {
    const std::string own = self_cgroup(paths);
    if (own.empty()) {
        return "the daemon's cgroup v2 is unknown (/proc/self/cgroup)";
    }
    const std::string service = service_cgroup_of(own);
    const auto failing = [&](const std::string &why) {
        return "per-job cgroups unavailable under " + service + ": " + why +
               "; run the daemon in a delegated cgroup of its own (systemd Delegate=yes)";
    };
    const auto path_error = [](std::string_view operation, const std::string &path, int error) {
        std::string text = std::strerror(error);
        if (!text.empty() && text.front() >= 'A' && text.front() <= 'Z') {
            text.front() = static_cast<char>(text.front() - 'A' + 'a');
        }
        return std::string(operation) + " " + path + ": " + text;
    };
    const auto read = [&](const std::string &path) -> std::expected<std::string, std::string> {
        auto bytes = ovl::sys::stdfs::read(path);
        if (!bytes) {
            const char *operation = bytes.error() == EISDIR ? "read" : "open";
            return std::unexpected(path_error(operation, path, bytes.error()));
        }
        return std::string(bytes->begin(), bytes->end());
    };
    const auto write = [&](const std::string &path, std::string_view bytes) -> std::expected<void, std::string> {
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) {
            return std::unexpected(path_error("open", path, errno));
        }
        const ssize_t wrote = ::write(fd, bytes.data(), bytes.size());
        const int error = errno;
        ::close(fd);
        if (wrote < 0) {
            return std::unexpected(path_error("write", path, error));
        }
        return {};
    };
    const std::string controllers_path = join_path(service, "cgroup.controllers");
    auto controllers = read(controllers_path);
    if (!controllers) {
        return failing(controllers.error());
    }
    if (!has_fields_word(*controllers, "memory")) {
        return failing("the memory controller is not delegated (cgroup.controllers: " + go_quote(trim_space(*controllers)) + ")");
    }
    if (service == own) {
        const std::string procs_path = join_path(own, "cgroup.procs");
        auto procs = read(procs_path);
        if (!procs) {
            return failing(procs.error());
        }
        const std::string self = std::to_string(::getpid());
        std::string others;
        for (const std::string &pid : strings_fields(*procs)) {
            if (pid != self) {
                if (!others.empty()) {
                    others.push_back(',');
                }
                others += pid;
            }
        }
        if (!others.empty()) {
            return failing("the cgroup also holds pids " + others);
        }
    }
    const std::string subtree_path = join_path(service, "cgroup.subtree_control");
    auto wrote = write(subtree_path, "+memory");
    if (!wrote) {
        return failing("enable +memory in cgroup.subtree_control: " + wrote.error());
    }
    return {};
}

std::string cgroup_delegation_check(const SpaceLoopInputs &inputs) {
    return cgroup_delegation_check_of(inputs.cgroup_paths);
}

std::expected<void, std::string> publish_space_loop(const EngineConfig &cfg) {
    // startSpaceLoop: the ledger's folders, one sample of the engine's
    // filesystems and the host, and the view written to <state>/space.json,
    // which status reads back. The daemon then starts the loop goroutine, which
    // waits one interval before its first iteration: this call is
    // startSpaceLoop's own sample and publish, not the first tick.
    SpaceLoopInputs inputs = space_loop_inputs(cfg);
    SpaceLoopState state = space_loop_start(inputs, Sampler::on_this_host());
    auto once = space_loop_once(state, inputs, Sampler::on_this_host(), join_path(cfg.state, "space.json"));
    if (!once) {
        // publish logs its write failure and the daemon goes on (Go).
        std::fprintf(stderr, "space ledger: write status view: %s\n", once.error().to_string().c_str());
    }
    return {};
}

std::unique_ptr<SpaceLoopRunner> start_space_loop(const EngineConfig &cfg) {
    SpaceLoopInputs inputs = space_loop_inputs(cfg);
    const Sampler sampler = Sampler::on_this_host();
    SpaceLoopState state = space_loop_start(inputs, sampler);
    auto once = space_loop_once(state, inputs, sampler, join_path(cfg.state, "space.json"));
    if (!once) {
        std::fprintf(stderr, "space ledger: write status view: %s\n", once.error().to_string().c_str());
    }
    auto runner = std::make_unique<SpaceLoopRunner>(std::move(state), std::move(inputs), sampler,
                                                     join_path(cfg.state, "space.json"));
    runner->start();
    return runner;
}

std::expected<void, std::string> prepare_serving(const EngineConfig &cfg) {
    if (auto made = mkdir_all_0700(cfg.state); !made) {
        return std::unexpected("commands: create state: " + made.error().to_string());
    }
    // No mkdir of <state>/leases: Go's start does not make it. Measured on
    // this tree's Go daemon (workspaced -tags testhooks, fresh store at
    // ~/scratch/wst/w7a7/leaseprobe/probe.py): after the start and a status,
    // <state> holds .reserve boot-id daemon.json format_version space.json
    // store-id and no leases, and the status omits lease_files. A lease
    // directory that is there when the C++ daemon starts is counted as
    // before (tests/protocol/status.golden records lease_files=0 from the Go
    // daemon on an inited store); Go makes the directory in acquireLease
    // (ops.go:301) and in init, never in the daemon's start.
    Layout layout;
    layout.root = cfg.root;
    layout.state = cfg.state;
    layout.projects = cfg.projects;
    layout.control = cfg.socket;
    DaemonRecord record;
    record.pid = sysx::get_pid();
    record.started = utc_rfc3339(sysx::realtime_clock().sec);
    record.release = release_id("");
    if (auto wrote = write_daemon_record(layout, record); !wrote) {
        return std::unexpected("commands: write daemon.json: " + wrote.error().to_string());
    }
    auto drops = AuditDrops::fill(cfg.state, std::chrono::milliseconds{5000});
    if (!drops) {
        return std::unexpected("commands: fill reserve counter: " + drops.error().to_string());
    }
    if (cfg.error.empty()) {
        // Go's start does not build the reserve for a document its loader
        // refuses: the refusal is validate's, found before the pool is filled.
        // Filling it here put four 64 KiB spares into a state directory whose
        // document names no root, and every later daemon on that directory
        // walked them again (13.8 s in one measured start, hang/trace4.txt).
        fill_spares(join_path(cfg.state, std::string(kReserveDirName)));
    }
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        return std::unexpected("commands: open snapshot store: " + store.error().text);
    }
    store->close();
    return publish_space_loop(cfg);
}

std::string config_refusal_text(const std::string &error) {
    // The configuration is read before main.go's dispatch, in its config
    // loader, so no request id is set and the package logger carries no
    // op/request/invocation/pid: slog's TextHandler prints the message (the
    // WHOLE loader sentence, as in config_loader_record) and the program as
    // "component", and the loader's error wraps validate's sentence, which
    // is not a usageError, so exitCode answers exitFailure.
    if (error.starts_with("commands:")) {
        return error + "\n";
    }
    return slog_text(error, {{"component", std::string(kProgramName)}, {"exit", std::to_string(kExitFailure)}});
}

// --- maintenance ticker (daemon.go checkRuntimes / journal.go recoveryPass) --

bool git_fsync_covers(std::string_view value) {
    bool reference = false;
    bool loose_object = false;
    bool pack = false;
    std::size_t start = 0;
    while (start <= value.size()) {
        const std::size_t end = value.find(',', start);
        std::string part(value.substr(start, (end == std::string_view::npos ? value.size() : end) - start));
        const auto first = part.find_first_not_of(" \t\r\n");
        const auto last = part.find_last_not_of(" \t\r\n");
        part = first == std::string::npos ? "" : part.substr(first, last - first + 1);
        if (part == "all" || part == "committed") {
            reference = loose_object = pack = true;
        } else if (part == "objects" || part == "added") {
            loose_object = pack = true;
        } else if (part == "reference") {
            reference = true;
        } else if (part == "loose-object") {
            loose_object = true;
        } else if (part == "pack") {
            pack = true;
        }
        if (end == std::string_view::npos) {
            break;
        }
        start = end + 1;
    }
    return reference && loose_object && pack;
}

void enforce_git_fsync(const EngineConfig &cfg) {
    if (cfg.projects.empty() || !std::filesystem::exists(cfg.projects)) {
        return;
    }
    std::vector<std::string> repos;
    auto keep_repo = [&](const std::filesystem::path &repo) {
        std::error_code error;
        if (std::filesystem::is_regular_file(repo / "config", error)) {
            repos.push_back(repo.string());
        }
    };
    for (const auto &entry : std::filesystem::directory_iterator(cfg.projects)) {
        if (entry.is_directory() && entry.path().filename().string().ends_with(".git")) {
            keep_repo(entry.path());
        }
        if (entry.is_directory() && entry.path().filename().string().ends_with(".modules")) {
            for (std::filesystem::recursive_directory_iterator nested(entry.path()), end; nested != end; ++nested) {
                if (nested->is_directory() && nested->path().filename().string().ends_with(".git")) {
                    keep_repo(nested->path());
                    nested.disable_recursion_pending();
                }
            }
        }
    }
    std::sort(repos.begin(), repos.end());
    for (const std::string &repo : repos) {
        const GitCaptured got = git_capture({"config", "--file", repo + "/config", "--get", "core.fsync"});
        if (got.code == 0 && git_fsync_covers(got.out)) {
            continue;
        }
        const GitCaptured set = git_capture({"config", "--file", repo + "/config", "core.fsync", std::string(kGitFsync)});
        if (set.code != 0) {
            const std::string error = "set core.fsync=" + std::string(kGitFsync) + " in " + repo + ": " + set.err;
            std::fprintf(stderr, "component=workspaced level=ERROR msg=\"durability: repository without core.fsync not repaired; retried next period\" repo=%s error=%s\n",
                         repo.c_str(), error.c_str());
            continue;
        }
        std::fprintf(stderr, "component=workspaced level=WARN msg=\"durability: core.fsync was missing and is now set\" repo=%s core.fsync=%s\n",
                     repo.c_str(), std::string(kGitFsync).c_str());
    }
}

namespace {

// project.go skipBrokenProject: a missing record is a normal concurrent purge;
// other unchanged load errors are announced only once per project.
std::mutex broken_project_errors_mutex;
std::map<std::string, std::string> broken_project_errors;

bool skip_broken_project(std::string_view pass, std::string_view name, const IoError &error) {
    if (error.errno_value == ENOENT) {
        return true;
    }
    std::lock_guard lock(broken_project_errors_mutex);
    auto [at, inserted] = broken_project_errors.emplace(std::string(name), error.to_string());
    if (!inserted && at->second == error.to_string()) {
        return true;
    }
    at->second = error.to_string();
    std::fprintf(stderr, "component=workspaced level=ERROR msg=\"stored project skipped: it does not load, every pass over the projects leaves it out until up stores a file that loads; the other projects are served\" project=%.*s pass=%.*s error=%s\n",
                 static_cast<int>(name.size()), name.data(), static_cast<int>(pass.size()), pass.data(), error.to_string().c_str());
    return true;
}

} // namespace

void check_adoption(const EngineConfig &cfg) {
    Layout layout{cfg.root, cfg.state, cfg.projects, cfg.socket};
    const std::string mark = read_trim(adopt_pending_path(layout));
    const std::size_t split = mark.find(' ');
    const std::string when = mark.substr(0, split);
    const std::string adoption = split == std::string::npos ? "" : mark.substr(split + 1);
    if (when.empty()) {
        return;
    }

    ProjectConfig project_cfg = project_config_of(cfg);
    std::vector<std::string> lacking;
    for (const std::string &name : projects_up(layout)) {
        auto project = load_project(project_cfg, name);
        if (!project) {
            skip_broken_project("adoption check", name, project.error());
            continue;
        }
        if (project->file.path.empty()) {
            continue;
        }
        auto missing = missing_runtime(project_cfg, *project);
        if (!missing) {
            std::fprintf(stderr, "component=workspaced level=ERROR msg=\"adoption check failed; retried next period\" error=\"adoption check of %s: %s\"\n",
                         name.c_str(), missing.error().to_string().c_str());
            return;
        }
        if (missing->generation_missing) {
            lacking.push_back(name);
        }
    }
    if (!lacking.empty()) {
        auto losses = read_losses(layout);
        if (!losses) {
            std::fprintf(stderr, "component=workspaced level=ERROR msg=\"adoption check failed; retried next period\" error=%s\n",
                         losses.error().to_string().c_str());
            return;
        }
        if (losses->empty() || losses->back().cause != kLossAdopted || losses->back().adoption != adoption) {
            LossRecord loss;
            loss.time = when;
            loss.cause = std::string(kLossAdopted);
            loss.store_id = read_trim(store_id_path(layout));
            loss.projects = std::move(lacking);
            loss.adoption = adoption;
            if (auto appended = append_loss(layout, loss); !appended) {
                std::fprintf(stderr, "component=workspaced level=ERROR msg=\"adoption check failed; retried next period\" error=%s\n",
                             appended.error().to_string().c_str());
                return;
            }
            std::fprintf(stderr, "component=workspaced level=ERROR msg=\"store lost: the store had no id and projects recorded up lack their generation\" time=%s projects=%s\n",
                         when.c_str(), loss.projects.front().c_str());
        }
    }
    testhook::die_store("adopt-recorded");
    if (::unlink(adopt_pending_path(layout).c_str()) != 0 && errno != ENOENT) {
        std::fprintf(stderr, "component=workspaced level=ERROR msg=\"adoption check failed; retried next period\" error=%s\n",
                     ovl::sys::stdfs::io_error_text(errno).c_str());
    }
}

namespace {

// Go's restorer.state: persisted series are adopted once per daemon state
// directory, then running/backoff decisions survive later maintenance ticks.
struct RestoreSeries {
    RestoreState state;
    bool running = false;
};
std::mutex restore_series_mutex;
std::map<std::string, std::map<std::string, RestoreSeries>> restore_series;
std::set<std::string> restore_series_loaded;

void adopt_restore_series(const Layout &layout) {
    std::lock_guard lock(restore_series_mutex);
    if (!restore_series_loaded.insert(layout.state).second) {
        return;
    }
    for (const auto &[name, state] : load_restores(layout).series) {
        restore_series[layout.state].emplace(name, RestoreSeries{state});
    }
}

bool restore_busy(const Layout &layout, std::string_view name, int64_t now) {
    std::lock_guard lock(restore_series_mutex);
    const auto state_dir = restore_series.find(layout.state);
    if (state_dir == restore_series.end()) {
        return false;
    }
    const auto series = state_dir->second.find(std::string(name));
    return series != state_dir->second.end() &&
           (series->second.running || (!series->second.state.failed.empty() && now < series->second.state.next));
}

void forget_restore_series(const Layout &layout, std::string_view name) {
    bool had = false;
    {
        std::lock_guard lock(restore_series_mutex);
        auto state_dir = restore_series.find(layout.state);
        if (state_dir != restore_series.end()) {
            had = state_dir->second.erase(std::string(name)) != 0;
        }
    }
    if (had) {
        (void)persist_restore(layout, name, nullptr);
    }
}

RestoreState start_restore_series(const Layout &layout, std::string_view name, int64_t now, int32_t now_nanos) {
    std::lock_guard lock(restore_series_mutex);
    RestoreSeries &series = restore_series[layout.state][std::string(name)];
    if (series.state.attempts == 0) {
        series.state.since = now;
        series.state.since_nanos = now_nanos;
    }
    series.running = true;
    ++series.state.attempts;
    (void)persist_restore(layout, name, &series.state);
    return series.state;
}

} // namespace

void run_check_runtimes(const EngineConfig &cfg, AuditRecordSink *audit) {
    // dropStaleLeases is deliberately before every later checkRuntimes step.
    // Unlike Go's helper return, the maintenance pass continues when no lease
    // directory is present.
    const std::string leases = join_path(cfg.state, "leases");
    auto entries = ovl::sys::stdfs::read_dir(leases);
    if (entries && !entries->empty()) {
        auto store = SnapshotStore::open_shared(cfg.root);
        if (!store) {
            std::fprintf(stderr, "component=workspaced level=ERROR msg=\"stale lease check: dial\" error=%s\n",
                         store.error().text.c_str());
        } else {
            std::set<std::string> keys;
            auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
                keys.insert(gc_lease_key(info.name));
                return {};
            });
            if (!walked) {
                std::fprintf(stderr, "component=workspaced level=ERROR msg=\"stale lease check: records\" error=%s\n",
                             walked.error().text.c_str());
            } else {
                const time_t now = ::time(nullptr);
                for (const auto &entry : *entries) {
                    constexpr std::string_view suffix = ".lease";
                    if (!entry.name.ends_with(suffix)) {
                        continue;
                    }
                    const std::string key = entry.name.substr(0, entry.name.size() - suffix.size());
                    if (keys.contains(key)) {
                        continue;
                    }
                    const std::string path = join_path(leases, entry.name);
                    struct stat st {};
                    // A lease younger than a minute may have been created but not flocked.
                    if (::stat(path.c_str(), &st) != 0 || now - st.st_mtime < 60) {
                        continue;
                    }
                    const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
                    if (fd < 0) {
                        continue;
                    }
                    if (::flock(fd, LOCK_EX | LOCK_NB) == 0 && ::unlink(path.c_str()) == 0) {
                        constexpr std::string_view message = "stale lease dropped: its snapshot no longer exists";
                        if (audit != nullptr) {
                            audit->record(Level::Info, message, std::vector<Attr>{Attr::str("lease", key)});
                        }
                        std::fprintf(stderr, "component=workspaced level=INFO msg=\"%.*s\" lease=%.*s\n",
                                     static_cast<int>(message.size()), message.data(), static_cast<int>(key.size()), key.data());
                    }
                    ::close(fd);
                }
            }
        }
    }
    check_adoption(cfg);
    enforce_git_fsync(cfg);

    // Go's checkRuntimes project loop (storeloss.go:655-685), after its first
    // three maintenance operations. The C++ tree has no superviseRestore yet;
    // start_restore records Go's state and log up to that runner boundary.
    std::string list_error;
    const std::vector<std::string> names = project_names(cfg, list_error);
    if (!list_error.empty()) {
        std::fprintf(stderr, "component=workspaced level=ERROR msg=\"runtime check: list projects\" error=%s\n",
                     list_error.c_str());
        return;
    }
    const Layout layout{cfg.root, cfg.state, cfg.projects, cfg.socket};
    adopt_restore_series(layout);
    const ProjectConfig project_cfg = project_config_of(cfg);
    for (const std::string &name : names) {
        auto project = load_project(project_cfg, name);
        if (!project) {
            skip_broken_project("runtime check", name, project.error());
            if (auto shown = show_runtime(layout, name, "state unknown", project.error().to_string(),
                                          std::chrono::system_clock::now());
                !shown) {
                std::fprintf(stderr, "component=workspaced level=ERROR msg=\"runtime state not shown: status and worktree ls read a stale one\" project=%s state=\"state unknown\" path=%s error=%s\n",
                             name.c_str(), runtime_state_path(layout, name).c_str(), shown.error().to_string().c_str());
            }
            continue;
        }
        if (project->down || project->file.path.empty()) {
            continue;
        }
        const auto check_now = std::chrono::system_clock::now();
        const auto check_seconds = std::chrono::duration_cast<std::chrono::seconds>(check_now.time_since_epoch()).count();
        if (restore_busy(layout, name, check_seconds)) {
            continue;
        }
        auto missing = missing_runtime(project_cfg, *project);
        if (!missing) {
            std::fprintf(stderr, "component=workspaced level=ERROR msg=\"runtime check failed; retried next period\" project=%s error=%s\n",
                         name.c_str(), missing.error().to_string().c_str());
            if (auto shown = show_runtime(layout, name, "state unknown", missing.error().to_string(),
                                          std::chrono::system_clock::now());
                !shown) {
                std::fprintf(stderr, "component=workspaced level=ERROR msg=\"runtime state not shown: status and worktree ls read a stale one\" project=%s state=\"state unknown\" path=%s error=%s\n",
                             name.c_str(), runtime_state_path(layout, name).c_str(), shown.error().to_string().c_str());
            }
            continue;
        }
        if (missing->missing.empty()) {
            forget_restore_series(layout, name);
            if (auto shown = show_runtime(layout, name, "up", "", std::chrono::system_clock::now()); !shown) {
                std::fprintf(stderr, "component=workspaced level=ERROR msg=\"runtime state not shown: status and worktree ls read a stale one\" project=%s state=up path=%s error=%s\n",
                             name.c_str(), runtime_state_path(layout, name).c_str(), shown.error().to_string().c_str());
            }
            continue;
        }
        if (project->file.restart == "unless-stopped") {
            const auto now = std::chrono::system_clock::now();
            const auto since = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
            const RestoreState restoring = start_restore_series(layout, name, since / 1000000000LL,
                                                                 static_cast<int32_t>(since % 1000000000LL));
            // Go's startRestore persists its adopted series before this point;
            // superviseRestore remains intentionally unported after it.
            testhook::die_store("restore-started");
            if (auto shown = show_runtime(layout, name, "restoring", missing->missing, now);
                !shown) {
                std::fprintf(stderr, "component=workspaced level=ERROR msg=\"runtime state not shown: status and worktree ls read a stale one\" project=%s state=restoring path=%s error=%s\n",
                             name.c_str(), runtime_state_path(layout, name).c_str(), shown.error().to_string().c_str());
            }
            std::fprintf(stderr, "component=workspaced level=WARN msg=\"restoring the project's runtime (restart policy)\" project=%s missing=%s attempt=%d\n",
                         name.c_str(), missing->missing.c_str(), restoring.attempts);
            // Boundary: Go's startRestore now invokes superviseRestore. That
            // function has no C++ port, so this loop deliberately starts none.
            continue;
        }
        const std::string detail = missing->missing + "; restart policy is no";
        if (auto shown = show_runtime(layout, name, "down (runtime missing)", detail, std::chrono::system_clock::now());
            !shown) {
            std::fprintf(stderr, "component=workspaced level=ERROR msg=\"runtime state not shown: status and worktree ls read a stale one\" project=%s state=\"down (runtime missing)\" path=%s error=%s\n",
                         name.c_str(), runtime_state_path(layout, name).c_str(), shown.error().to_string().c_str());
        }
    }
}

void run_recovery_pass(const EngineConfig &cfg, AuditRecordSink *audit, bool needs_audit) {
    Layout layout;
    layout.root = cfg.root;
    layout.state = cfg.state;
    layout.projects = cfg.projects;
    layout.control = cfg.socket;
    ProjectConfig recovery = project_config_of(cfg);
    recovery.lock_timeout = std::chrono::seconds{cfg.lock_timeout_seconds};
    // Go always has the document: finish_ups' roll-forward loads each
    // project's file with project_paths enforced, and finishReleases
    // releases the snapshots of a project recorded down. A server started
    // without a config that still runs the pass (a test terminal) gets no
    // register at all, which leaves finish_ups' journals alone.
    if (needs_audit) {
        set_project_recovery_config(recovery);
    }
    // The constructor already registers finishPurges, finishReleases,
    // sweepAtomicTemps, sweepIncoming and -- with AUDIT as its sink --
    // finish_ups, on the layout it is given and in Go's order (journal.cpp).
    RecoveryPass pass(layout, audit);
    pass.set_hook("finishArchives", [](const Layout &l) { finish_archives(l); });
    pass.set_hook("sweepQuarantines", [](const Layout &l) { sweep_quarantines(l.projects); });
    if (!needs_audit) {
        // No document: leave finish_ups' journals, as the constructor's
        // finish_ups(null sink) would leave them after the unregistered
        // restoreProject refused (commands.hpp).
        pass.set_hook("finishUps", [](const Layout &) {});
    }
    // sweepMountPoints, sweepGitLocks and recoverFolders have no C++
    // counterpart; they stay the constructor's no-ops (commands.hpp).
    pass.run();
}

RecoveryRunner::RecoveryRunner(EngineConfig cfg, AuditRecordSink *audit, bool needs_audit)
    : cfg_(std::move(cfg)), audit_(audit), needs_audit_(needs_audit) {}

RecoveryRunner::~RecoveryRunner() { stop(); }

void RecoveryRunner::start(std::function<bool()> panic, std::chrono::seconds interval) {
    panic_ = std::move(panic);
    interval_ = interval;
    // Go's successful start attempt checks runtimes before serving; its
    // recovery pass starts later in startMaintenance.
    run_check_runtimes(cfg_, audit_);
    // startMaintenance: recoveryPass(ctx, cfg) before the ticker, then one
    // per tick. The first pass is here, on the caller's thread, so nothing
    // that started after it (a request) can run before it.
    run_recovery_pass(cfg_, audit_, needs_audit_);
    thread_ = std::thread([this] {
        std::unique_lock<std::mutex> lock(mu_);
        while (!stop_) {
            wake_.wait_for(lock, interval_, [this] { return stop_; });
            if (stop_) {
                break;
            }
            lock.unlock();
            const bool done = panic_ && panic_();
            // Go's maintenance ticker calls checkRuntimes first, then the
            // separately-started recoveryPass ticker. Both use reap_interval.
            run_check_runtimes(cfg_, audit_);
            run_recovery_pass(cfg_, audit_, needs_audit_);
            lock.lock();
            if (done) {
                break;
            }
        }
    });
}

void RecoveryRunner::stop() {
    {
        std::lock_guard lock(mu_);
        stop_ = true;
    }
    wake_.notify_all();
    if (thread_.joinable()) {
        thread_.join();
    }
}

} // namespace ws::commands



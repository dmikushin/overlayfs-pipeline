// SPDX-License-Identifier: GPL-2.0-or-later
//
// See commands.hpp. The request child is this process: stdout and stderr are
// the descriptors the client sent, and the exit code is the reply's exit.

#include "core/overlay_snapshot.hpp"
#include "core/commands.hpp"
#include "core/goflag.hpp"
#include "core/folder_overlay.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <poll.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <array>
#include <dirent.h>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/audit.hpp"
#include "core/cancel_context.hpp"
#include "core/archive_snapshot.hpp"
#include "core/archive_transient.hpp"
#include "core/control_client.hpp"
#include "core/control_config.hpp"
#include "core/child_env.hpp"
#include "core/control_protocol.hpp"
#include "core/control_sweep.hpp"
#include "core/fsread.hpp"
#include "core/folder_restore_state.hpp"
#include "core/gc_sweep.hpp"
#include "core/git_source.hpp"
#include "core/folder_lifecycle.hpp"
#include "core/folder_rechain.hpp"
#include "core/folder_repo.hpp"
#include "core/folder_restore.hpp"
#include "core/folder_shadow.hpp"
#include "core/folder_tick.hpp"
#include "core/reaper.hpp"
#include "core/gc_plan.hpp"
#include "core/identity.hpp"
#include "core/journal.hpp"
#include "core/lock.hpp"
#include "core/mount_worker.hpp"
#include "core/json_go.hpp"
#include "core/killpoint.hpp"
#include "core/overlay_base.hpp"
#include "core/overlay_seed.hpp"
#include "core/path_util.hpp"
#include "core/project.hpp"
#include "core/project_claim.hpp"
#include "core/publication.hpp"
#include "core/request_updown.hpp"
#include "core/restore_snapshot.hpp"
#include "core/runtime_state.hpp"
#include "core/store_loss.hpp"
#include "core/snapstore.hpp"
#include "core/snapshot_chain.hpp"
#include "core/snapclient.hpp"
#include "core/space_ledger.hpp"
#include "core/space_loop.hpp"
#include "core/sysx.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/stdfs.hpp"

extern char **environ;

namespace ws::commands {
namespace {

/// Config.readonlyPluginTimeout: 0 means 10 s.
template <typename Config> std::int64_t readonly_plugin_timeout(const Config &cfg) {
    return cfg.readonly_plugin_timeout_seconds == 0 ? 10 : cfg.readonly_plugin_timeout_seconds;
}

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
constexpr int kExitRefused = 75;
constexpr int kExitTemporary = 75;

// g_recorded: the record of this process's failure has been written already
// (usage_error, or main.go's audit.recorded state for a usage error: Go's
// flushClient then only exits), so request_main writes none for it.
bool g_recorded = false;
volatile sig_atomic_t g_pin_child = -1;
volatile sig_atomic_t g_folder_job_cancel_signal = 0;
volatile sig_atomic_t g_pin_cancelled = 0;
volatile sig_atomic_t g_run_child = -1;
volatile sig_atomic_t g_run_cancelled = 0;
volatile sig_atomic_t g_restore_child = -1;
volatile sig_atomic_t g_restore_cancelled = 0;

void restore_cancel(int) {
    g_restore_cancelled = 1;
    const sig_atomic_t child = g_restore_child;
    if (child > 0) {
        // Go's context cancels the seed: restoreProject kills cmd.Process.
        (void)::kill(static_cast<pid_t>(child), SIGKILL);
    }
}

void run_cancel(int) {
    g_run_cancelled = 1;
    const sig_atomic_t child = g_run_child;
    if (child > 0) {
        // exec.CommandContext kills the namespace init after Go receives the
        // request's SIGTERM; the PID namespace then reaps every build process.
        (void)::kill(static_cast<pid_t>(child), SIGKILL);
    }
}

void pin_cancel(int) {
    g_pin_cancelled = 1;
    const sig_atomic_t child = g_pin_child;
    if (child > 0) {
        (void)::kill(static_cast<pid_t>(child), SIGTERM);
    }
}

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
bool atoi_file(std::string_view path, int64_t &count, bool &valid) {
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
    int64_t value = 0;
    const char *begin = text.data();
    if (begin != text.data() + text.size() && *begin == '+' &&
        begin + 1 != text.data() + text.size() && begin[1] != '-') {
        ++begin; // strconv.Atoi accepts one explicit positive sign, never +-N.
    }
    const auto parsed = std::from_chars(begin, text.data() + text.size(), value);
    valid = parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() && value >= 0;
    if (parsed.ec == std::errc::result_out_of_range) {
        // strconv.Atoi returns the saturated ParseInt result with ErrRange;
        // status reports that value although valid remains false.
        count = !text.empty() && text.front() == '-' ? INT64_MIN : INT64_MAX;
    } else {
        count = parsed.ec == std::errc{} && parsed.ptr == text.data() + text.size() ? value : 0;
    }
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
    auto plugin = dial_snapshot_plugin(cfg.socket,
                                       readonly_plugin_timeout(cfg));
    if (!plugin) {
        out.error = plugin.error();
        return out;
    }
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
    out.shadow_root = cfg.shadow_root;
    out.lock_timeout = std::chrono::seconds{cfg.lock_timeout_seconds};
    out.readonly_plugin_timeout_seconds = cfg.readonly_plugin_timeout_seconds;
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
    // ops.go setupLogging: every record carries the invocation before the
    // pid, so the request's failure line reads
    // "... component=workspaced op=head request=R invocation=I pid=P exit=N".
    const std::string invocation = invocation_id();
    write_fd(STDERR_FILENO, slog_text_line(message,
                                           {{"component", std::string(kProgramName)}, {"op", std::string(command)},
                                            {"request", sysx::get_env(control::kRequestEnv)},
                                            {"invocation", invocation},
                                            {"pid", std::to_string(sysx::get_pid())},
                                            {"exit", std::to_string(code)}}));
}

std::string flag_usage(std::string_view command);
int command_usage_error(std::string_view command, std::string_view message);
int fail_with(const std::string &message);

int cmd_head(const EngineConfig &cfg, const std::vector<std::string> &args) {
    const RequestFlagSet flags = parse_flags(args, {"config"}, {});
    if (!flags.error.empty() || !flags.positional.empty()) {
        return command_usage_error("head", flags.error.empty() ? "head takes no positional arguments" : flags.error);
    }
    auto head = read_head(cfg);
    if (!head) {
        log_failure("head", head.error(), kExitFailure);
        return kExitFailure;
    }
    write_fd(STDOUT_FILENO, *head + "\n");
    return 0;
}

int fail_with(const std::string &message);

int cmd_list(const EngineConfig &cfg, const std::vector<std::string> &args) {
    const RequestFlagSet flags = parse_flags(args, {"config", "usage"}, {"usage"});
    if (flags.help) {
        write_fd(STDERR_FILENO, flag_usage("list"));
        return 0;
    }
    if (!flags.error.empty() || !flags.positional.empty()) {
        return command_usage_error("list", flags.error.empty() ? "list takes no positional arguments" : flags.error);
    }
    const bool usage = flags.bools.count("usage") != 0 && flags.bools.at("usage");
    const int64_t timeout = readonly_plugin_timeout(cfg);
    auto plugin = dial_snapshot_plugin(cfg.socket, timeout);
    if (!plugin) {
        return fail_with(plugin.error());
    }
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        return fail_with("walk snapshots: " + store.error().text);
    }
    std::vector<SnapInfo> infos;
    auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        infos.push_back(info);
        return {};
    });
    if (!walked) {
        return fail_with("walk snapshots: " + walked.error().text);
    }
    std::sort(infos.begin(), infos.end(),
              [](const SnapInfo &a, const SnapInfo &b) { return a.name < b.name; });
    for (const SnapInfo &info : infos) {
        std::string line = info.name + "\t" + std::string(snap_kind_label(info.kind)) + "\t" + info.parent;
        if (usage) {
            // Go's list calls readOnly.Usage (gc.go:434, main.go:536): each
            // snapshot's usage runs within readonly_plugin_timeout_seconds.
            auto used = read_only_usage(*store, info.name, timeout);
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

int cmd_ps(const EngineConfig &cfg, const std::vector<std::string> &args) {
    const RequestFlagSet flags = parse_flags(args, {"config"}, {});
    if (!flags.error.empty() || !flags.positional.empty()) {
        return command_usage_error("ps", flags.error.empty() ? "ps takes no positional arguments" : flags.error);
    }
    std::string list_error;
    const std::vector<std::string> names = project_names(cfg, list_error);
    if (!list_error.empty()) {
        write_fd(STDERR_FILENO, list_error + "\n");
        return kExitFailure;
    }
    // ps dials the store even when no project is recorded (git_source.go).
    auto plugin = dial_snapshot_plugin(cfg.socket,
                                       readonly_plugin_timeout(cfg));
    if (!plugin) {
        return fail_with(plugin.error());
    }
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        return fail_with(store.error().text);
    }
    std::vector<std::pair<std::string, SnapKind>> records;
    auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        records.emplace_back(info.name, info.kind);
        return {};
    });
    if (!walked) {
        return fail_with(walked.error().text);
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
    const RequestFlagSet flags = parse_flags(args, {"config", "json"}, {"json"});
    if (flags.help) {
        write_fd(STDERR_FILENO, flag_usage("status"));
        return 0;
    }
    if (!flags.error.empty() || !flags.positional.empty()) {
        return command_usage_error("status", flags.error.empty() ? "status takes no positional arguments" : flags.error);
    }
    const bool as_json = flags.bools.count("json") != 0 && flags.bools.at("json");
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

    int64_t admissions = 0;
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
        return fail_with("status: walk snapshots: " + records.error);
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
    std::vector<std::pair<std::string, std::string>> all;
    all.reserve(attrs.size() + 1);
    all.emplace_back("component", kProgramName);
    all.insert(all.end(), attrs.begin(), attrs.end());
    return slog_text_line(message, all, level);
}

// The Go error's text of a command that failed: the deferred func's record
// message (fail_with).
int fail_with(const std::string &message) {
    g_last_error = message;
    return kExitFailure;
}

// A failed IoError whose chain carries a child's positive exit status: the
// process exits with it (main.go exitCode:197-198), and the final stderr and
// audit records name that exit.
int fail_with_error(const IoError &error) {
    g_last_error = error.text.empty() ? error.to_string() : error.text;
    return error.exit_code > 0 ? error.exit_code : kExitFailure;
}

int folder_lock_failure(const IoError &error) {
    g_last_error = error.to_string();
    return error.errno_value == ETIMEDOUT ? kExitTemporary : kExitFailure;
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
std::unique_ptr<AuditSession> g_audit_session;

// logger.Info's stderr record: setupLogging's identity fields, then ATTRS.
// logger.Error(err, "exit", code) of the deferred func: the record on the
// client's stderr, then in the audit log (the append is complete before this
// returns, as flushAudit is before Go's process ends).
void log_info(std::string_view message, const std::vector<std::pair<std::string, std::string>> &attrs,
              std::string_view level = "INFO") {
    const int pid = sysx::get_pid();
    std::vector<std::pair<std::string, std::string>> fields = {
        {"component", std::string(kProgramName)}, {"op", g_op}, {"request", g_request_id},
        {"invocation", g_invocation}, {"pid", std::to_string(pid)},
    };
    fields.insert(fields.end(), attrs.begin(), attrs.end());
    write_fd(STDERR_FILENO, slog_text_line(message, fields, level));
    if (g_log_cfg == nullptr || g_log_cfg->log_file.empty() || !g_audit_session) return;
    // As Go's logger: the record goes through the request's audit session, the
    // only writer of the audit log (auditbound.go).
    const Level audit_level = level == "WARN" ? Level::Warn : level == "ERROR" ? Level::Error : Level::Info;
    std::vector<Attr> audit_attrs;
    audit_attrs.reserve(attrs.size());
    for (const auto &[key, value] : attrs) {
        if (key == "holder_pid" || key == "holder_uid" || key == "by_pid" || key == "conflicts" ||
            key == "written" || key == "deleted_build_outputs" || key == "dropped_same") {
            int64_t number = 0;
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), number);
            if (parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size()) {
                audit_attrs.push_back(Attr::integer(key, number));
                continue;
            }
        }
        audit_attrs.push_back(Attr::str(key, value));
    }
    g_audit_session->record(audit_level, message, audit_attrs);
    // Flushed before returning, so no session thread is mid-append when the
    // caller forks (the mount worker); the order stays the queue's order.
    g_audit_session->flush();
}

void log_info(std::string_view message, std::string_view snapshot) {
    log_info(message, {{"snapshot", std::string(snapshot)}});
}

// Go's logger record with typed attributes: the stderr line has TextHandler's
// text for each attribute (a float64 is strconv.FormatFloat(v, 'g', -1, 64),
// which keeps the exponent's two digits where encoding/json strips one), and
// the audit session records the typed Attr values as Go's slog JSONHandler does.
void log_record_attrs(Level level, std::string_view message, const std::vector<Attr> &attrs) {
    const int pid = sysx::get_pid();
    std::vector<std::pair<std::string, std::string>> fields = {
        {"component", std::string(kProgramName)}, {"op", g_op}, {"request", g_request_id},
        {"invocation", g_invocation}, {"pid", std::to_string(pid)},
    };
    fields.reserve(fields.size() + attrs.size());
    for (const Attr &attr : attrs) {
        switch (attr.kind) {
        case Attr::Kind::String:
            fields.emplace_back(attr.key, attr.text);
            break;
        case Attr::Kind::Int:
        case Attr::Kind::Duration:
            fields.emplace_back(attr.key, std::to_string(attr.i));
            break;
        case Attr::Kind::Uint:
            fields.emplace_back(attr.key, std::to_string(attr.u));
            break;
        case Attr::Kind::Float: {
            char buf[128];
            const auto converted = std::to_chars(buf, buf + sizeof buf, attr.f, std::chars_format::general);
            if (converted.ec == std::errc{}) {
                fields.emplace_back(attr.key, std::string(buf, converted.ptr));
            } else {
                fields.emplace_back(attr.key, json_float_text(attr.f));
            }
            break;
        }
        case Attr::Kind::Bool:
            fields.emplace_back(attr.key, attr.b ? "true" : "false");
            break;
        case Attr::Kind::Time:
            fields.emplace_back(attr.key, rfc3339_millis_at(attr.i, attr.nanos, attr.offset));
            break;
        case Attr::Kind::List:
        case Attr::Kind::Json:
            fields.emplace_back(attr.key, attr.text);
            break;
        }
    }
    const std::string_view level_text = level == Level::Warn ? "WARN" : level == Level::Error ? "ERROR"
                                     : level == Level::Debug ? "DEBUG" : "INFO";
    write_fd(STDERR_FILENO, slog_text_line(message, fields, level_text));
    if (g_log_cfg == nullptr || g_log_cfg->log_file.empty() || !g_audit_session) return;
    g_audit_session->record(level, message, attrs);
    g_audit_session->flush();
}

void log_info_number(std::string_view message, std::string_view key, int64_t value) {
    const int pid = sysx::get_pid();
    write_fd(STDERR_FILENO, slog_text_line(message,
                                           {{"component", std::string(kProgramName)}, {"op", g_op},
                                            {"request", g_request_id}, {"invocation", g_invocation},
                                            {"pid", std::to_string(pid)}, {std::string(key), std::to_string(value)}},
                                           "INFO"));
    if (g_log_cfg == nullptr || g_log_cfg->log_file.empty()) return;
    if (g_audit_session) {
        g_audit_session->record(Level::Info, message, {Attr::integer(std::string(key), value)});
        g_audit_session->flush();
    }
}

void log_info_compacted(std::string_view parent, int layers, std::string_view checkpoint, uint64_t bytes_bound) {
    const int pid = sysx::get_pid();
    const std::vector<std::pair<std::string, std::string>> attrs = {
        {"parent", std::string(parent)}, {"layers", std::to_string(layers)},
        {"checkpoint", std::string(checkpoint)}, {"bytes_bound", std::to_string(bytes_bound)},
    };
    write_fd(STDERR_FILENO, slog_text_line("compacted",
                                           {{"component", std::string(kProgramName)}, {"op", g_op},
                                            {"request", g_request_id}, {"invocation", g_invocation},
                                            {"pid", std::to_string(pid)}, attrs[0], attrs[1], attrs[2], attrs[3]}, "INFO"));
    if (g_log_cfg == nullptr || g_log_cfg->log_file.empty()) return;
    if (g_audit_session) {
        g_audit_session->record(Level::Info, "compacted",
                                {Attr::str("parent", attrs[0].second), Attr::integer("layers", layers),
                                 Attr::str("checkpoint", attrs[2].second), Attr::uinteger("bytes_bound", bytes_bound)});
        g_audit_session->flush();
    }
}

void log_folder_undelete_report(const std::string &id, const json::Value &report) {
    const auto text_of = [&report](const char *key) {
        const json::Value *value = report.field(key);
        if (value == nullptr || value->is_null()) {
            return std::string("<nil>");
        }
        if (value->is_array()) {
            std::string out = "[";
            for (std::size_t i = 0; i < value->array().size(); ++i) {
                if (i != 0) out.push_back(' ');
                const json::Value &item = value->array()[i];
                out += item.kind() == json::Value::Kind::String ? item.str() : item.dump();
            }
            out.push_back(']');
            return out;
        }
        if (value->kind() == json::Value::Kind::String) {
            return value->str();
        }
        return value->dump();
    };
    const std::string restored = text_of("restored");
    const std::string not_in_trash = text_of("not_in_trash");
    const std::string exists = text_of("exists");
    const int pid = sysx::get_pid();
    write_fd(STDERR_FILENO,
             slog_text_line("folder undelete",
                            {{"component", std::string(kProgramName)}, {"op", g_op}, {"request", g_request_id},
                             {"invocation", g_invocation}, {"pid", std::to_string(pid)}, {"folder", id},
                             {"restored", restored}, {"not_in_trash", not_in_trash}, {"exists", exists}},
                            "INFO"));
    if (g_log_cfg == nullptr || g_log_cfg->log_file.empty() || !g_audit_session) return;
    std::vector<Attr> attrs;
    attrs.push_back(Attr::str("folder", id));
    for (const auto &[key, text] : std::vector<std::pair<const char *, const std::string *>>{
             {"restored", &restored}, {"not_in_trash", &not_in_trash}, {"exists", &exists}}) {
        const json::Value *value = report.field(key);
        if (value != nullptr && value->is_array()) {
            std::vector<std::string> words;
            for (const json::Value &item : value->array()) {
                words.push_back(item.kind() == json::Value::Kind::String ? item.str() : item.dump());
            }
            attrs.push_back(Attr::argv(key, words));
        } else {
            attrs.push_back(Attr::str(key, *text));
        }
    }
    g_audit_session->record(Level::Info, "folder undelete", attrs);
    g_audit_session->flush();
}

void log_cancelled(int exit_code) {
    const int pid = sysx::get_pid();
    write_fd(STDERR_FILENO, slog_text_line("cancelled",
                                           {{"component", std::string(kProgramName)}, {"op", g_op},
                                            {"request", g_request_id}, {"invocation", g_invocation},
                                            {"pid", std::to_string(pid)}, {"after", g_last_error},
                                            {"exit", std::to_string(exit_code)}},
                                           "INFO"));
    if (g_log_cfg == nullptr || g_log_cfg->log_file.empty()) return;
    if (g_audit_session) {
        g_audit_session->record(Level::Info, "cancelled",
                                {Attr::str("after", g_last_error), Attr::integer("exit", exit_code)});
        g_audit_session->flush();
    }
}

void log_error(int exit_code) {
    const int pid = sysx::get_pid();
    const std::vector<std::pair<std::string, std::string>> base = {
        {"component", std::string(kProgramName)}, {"op", g_op},       {"request", g_request_id},
        {"invocation", g_invocation},            {"pid", std::to_string(pid)}, {"exit", std::to_string(exit_code)},
    };
    const std::string record = slog_text_line(g_last_error, base);
    write_fd(STDERR_FILENO, record);
    if (g_log_cfg == nullptr || g_log_cfg->log_file.empty()) {
        return;
    }
    if (g_audit_session) {
        g_audit_session->record(Level::Error, g_last_error, {Attr::integer("exit", exit_code)});
        g_audit_session->flush();
    }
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

/// parse_flags is declared in commands.hpp so control_sweep uses the same Go
/// flag semantics as every request-child command.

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
std::map<std::string, std::string> parse_request_flags_impl(const std::vector<std::string> &args) {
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

// Go queues full-argv's disclosure to its asynchronous audit sink before
// readAudit. That read cannot observe the just-queued item; this C++ writer
// appends synchronously, so both readers must explicitly exclude this process's
// disclosure record.
bool own_full_argv_disclosure(const RecordFields &fields, bool full, std::string_view subject) {
    return full && field_str(fields, "msg") == "full argv disclosed" && field_str(fields, "event") == "full_argv" &&
           field_str(fields, "subject") == subject && field_str(fields, "invocation") == g_invocation;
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
        if (field_str(fields, "request") == id && !own_full_argv_disclosure(fields, full, id)) {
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
std::string flag_usage(std::string_view command) {
    if (command == "config") {
        return "Usage of config:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
               "  -project string\n    \tproject name\n";
    }
    if (command == "logs") {
        return "Usage of logs:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
               "  -full-argv\n    \tlogs REQUEST: keep the full command lines in the records (audited)\n"
               "  -project string\n    \tproject name\n";
    }
    if (command == "status") {
        return "Usage of status:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
               "  -json\n    \tprint one JSON object\n";
    }
    if (command == "list") {
        return "Usage of list:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
               "  -usage\n    \tadd size and inode columns (scans active uppers)\n";
    }
    if (command == "explain") {
        return "Usage of explain:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
               "  -full-argv\n    \tprint the requests' full command lines (audited); default: command, project and argument count\n";
    }
    if (command == "head") {
        return "Usage of head:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n";
    }
    if (command == "ps") {
        return "Usage of ps:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n";
    }
    if (command == "pause") {
        return "Usage of pause:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
               "  -reason string\n    \twhy builds are paused (required)\n";
    }
    if (command == "generation" || command == "project") {
        return "Usage of " + std::string(command) + ":\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
               "  -project string\n    \tproject name\n";
    }
    if (command == "resume" || command == "check-state") {
        return "Usage of " + std::string(command) + ":\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n";
    }
    if (command == "archive") {
        return "Usage of archive:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
               "  -o string\n    \tabsolute path of the tar file to create\n";
    }
    if (command == "restore") {
        return "Usage of restore:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
               "  -expect string\n    \tcurrent head required by -head (empty: no head)\n"
               "  -head\n    \tpublish the restored snapshot as head (compare-and-swap)\n"
               "  -i string\n    \tabsolute path of a tar file written by archive\n";
    }
    if (command == "run") {
        return "Usage of run:\n  -commit string\n    \tcommit a named snapshot without updating head\n"
               "  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
               "  -generation string\n    \tcommitted parent; defaults to current head\n"
               "  -protect value\n    \troot kept by automatic maintenance (repeatable)\n";
    }
    if (command == "restore-runtime") {
        return "Usage of restore-runtime:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
               "  -project string\n    \tproject name\n";
    }
    if (command == "folder") {
        return "Usage of folder:\n  -base string\n    \tfull commit id\n"
               "  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
               "  -id string\n    \tfolder id\n"
               "  -json\n    \tprint one JSON object\n"
               "  -label string\n    \tholder label (lease)\n"
               "  -objects-fd int\n    \tdescriptor carrying a pack with the base's objects (create) (default -1)\n"
               "  -op string\n    \tcreate, release, ls or rechain\n"
               "  -pid int\n    \tholder process (lease, unlease)\n"
               "  -project string\n    \tproject (create)\n";
    }
    return {};
}

int command_usage_error(std::string_view command, std::string_view message) {
    (void)command;
    g_last_error = std::string(message);
    return kExitUsage;
}

std::optional<std::pair<std::uint64_t, uid_t>> folder_proc_identity(pid_t pid) {
    // folderHostProcs gives a request child the host namespace's observed
    // identity. A direct operator invocation has no table and reads /proc.
    // os.LookupEnv: an explicitly empty table means no pid exists; only an
    // absent variable permits the request namespace's /proc fallback.
    const char *host_procs_env = ::getenv("BUILD_SNAPSHOTTER_HOST_PROCS");
    const std::string host_procs = host_procs_env == nullptr ? "" : host_procs_env;
    if (host_procs_env != nullptr) {
        std::size_t begin = 0;
        while (begin <= host_procs.size()) {
            const std::size_t end = host_procs.find(',', begin);
            const std::string entry = host_procs.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
            std::istringstream fields(entry);
            std::string pid_text;
            std::string start_text;
            std::string uid_text;
            if (std::getline(fields, pid_text, ':') && std::getline(fields, start_text, ':') && std::getline(fields, uid_text, ':')) {
                try {
                    if (std::stoll(pid_text) == pid) return std::pair{std::stoull(start_text), static_cast<uid_t>(std::stoul(uid_text))};
                } catch (const std::exception &) {
                }
            }
            if (end == std::string::npos) break;
            begin = end + 1;
        }
        return std::nullopt;
    }
    std::ifstream stat("/proc/" + std::to_string(pid) + "/stat");
    std::ifstream status("/proc/" + std::to_string(pid) + "/status");
    if (!stat || !status) return std::nullopt;
    const std::string data((std::istreambuf_iterator<char>(stat)), std::istreambuf_iterator<char>());
    const auto paren = data.rfind(')');
    if (paren == std::string::npos) return std::nullopt;
    std::istringstream fields(data.substr(paren + 1));
    std::string field;
    for (int index = 0; index < 20; ++index) if (!(fields >> field)) return std::nullopt;
    std::uint64_t start = 0;
    try { start = std::stoull(field); } catch (const std::exception &) { return std::nullopt; }
    std::string line;
    while (std::getline(status, line)) {
        if (line.rfind("Uid:", 0) == 0) {
            std::istringstream uid_fields(line.substr(4));
            uid_t uid = 0;
            if (uid_fields >> uid) return std::pair{start, uid};
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<pid_t> folder_pid(const RequestFlagSet &flags) {
    const auto it = flags.values.find("pid");
    if (it == flags.values.end() || it->second.empty()) return std::nullopt;
    pid_t value = 0;
    const auto parsed = std::from_chars(it->second.data(), it->second.data() + it->second.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != it->second.data() + it->second.size() || value <= 0) return std::nullopt;
    return value;
}

int folder_caller() {
    // daemon.go caller(): PEER_UID has meaning only together with PEER_PID.
    const std::string peer_pid = sysx::get_env("BUILD_SNAPSHOTTER_PEER_PID");
    if (peer_pid.empty()) return static_cast<int>(::geteuid());
    const std::string peer_uid = sysx::get_env("BUILD_SNAPSHOTTER_PEER_UID");
    int uid = 0;
    const auto parsed = std::from_chars(peer_uid.data(), peer_uid.data() + peer_uid.size(), uid);
    return parsed.ec == std::errc{} && parsed.ptr == peer_uid.data() + peer_uid.size() ? uid : 0;
}

std::string folder_lease_holder(const FolderLease &lease) {
    return "pid " + std::to_string(lease.pid) + " (uid " + std::to_string(lease.uid) + ", label \"" + lease.label +
           "\", leased " + lease.at + ")";
}

std::string folder_rfc3339(std::chrono::system_clock::time_point value, bool nanos) {
    const auto seconds = std::chrono::floor<std::chrono::seconds>(value);
    std::time_t epoch = std::chrono::system_clock::to_time_t(seconds);
    std::tm utc {};
    gmtime_r(&epoch, &utc);
    char text[32];
    std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%S", &utc);
    if (!nanos) return std::string(text) + "Z";
    auto fraction = std::chrono::duration_cast<std::chrono::nanoseconds>(value - seconds).count();
    if (fraction == 0) return std::string(text) + "Z";
    char decimal[16];
    std::snprintf(decimal, sizeof(decimal), ".%09lld", static_cast<long long>(fraction));
    std::string suffix(decimal);
    while (suffix.back() == '0') suffix.pop_back();
    return std::string(text) + suffix + "Z";
}

std::string folder_now_rfc3339() { return folder_rfc3339(std::chrono::system_clock::now(), false); }

// folder.go serviceName / folderUnit / folderCtlUnit: the control socket's
// parent directory names the service instance.
std::string folder_service_name(const Layout &layout) {
    const std::filesystem::path path(layout.control);
    const std::string base = path.parent_path().filename().string();
    return base.empty() ? "." : base;
}

std::string folder_unit_name(const Layout &layout, std::string_view id) {
    return folder_service_name(layout) + "-folder@" + std::string(id) + ".service";
}

std::string folder_ctl_unit_name(const Layout &layout, std::string_view id) {
    return folder_service_name(layout) + "-folder-ctl@" + std::string(id) + "-" +
           new_short_id().substr(0, 6) + ".service";
}

std::string trim_go_space(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return std::string(text.substr(begin, end - begin));
}

// folderUnitStateOf: hostCtl(cfg.folderCtlUnit(id), systemctl --user
// is-active UNIT).Output(), trimmed; a failed query reads as empty.
std::string folder_unit_state(const Layout &layout, std::string_view id) {
    const std::string run = "/run/user/" + std::to_string(::geteuid());
    std::vector<std::string> env;
    if (environ != nullptr) {
        for (char **entry = environ; *entry != nullptr; ++entry) {
            env.emplace_back(*entry);
        }
    }
    env = scrub_env(env);
    const auto set_env = [&env](std::string_view key, const std::string &value) {
        const std::string prefix = std::string(key) + "=";
        for (std::string &kv : env) {
            if (kv.rfind(prefix, 0) == 0) {
                kv = prefix + value;
                return;
            }
        }
        env.push_back(prefix + value);
    };
    set_env("XDG_RUNTIME_DIR", run);
    set_env("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + run + "/bus");
    const std::vector<std::string> args = {
        "--user", "--wait", "--pipe", "--quiet", "--collect",
        "--unit=" + folder_ctl_unit_name(layout, id),
        "-E", "XDG_RUNTIME_DIR=" + run,
        "-E", "DBUS_SESSION_BUS_ADDRESS=unix:path=" + run + "/bus",
        "/usr/bin/systemctl", "--user", "is-active", folder_unit_name(layout, id),
    };
    auto spawned = sysx::spawn_replaced_env_session("systemd-run", args, env, "/", false, false);
    if (!spawned) {
        return {};
    }
    spawned->stdin_write.reset();
    const int out_fd = spawned->stdout_read.as_raw_fd();
    const int err_fd = spawned->stderr_read.as_raw_fd();
    std::string out;
    bool out_open = true;
    bool err_open = true;
    while (out_open || err_open) {
        pollfd pfds[2] = {};
        nfds_t count = 0;
        int which[2] = {-1, -1};
        if (out_open) {
            which[count] = 0;
            pfds[count++] = pollfd{.fd = out_fd, .events = POLLIN, .revents = 0};
        }
        if (err_open) {
            which[count] = 1;
            pfds[count++] = pollfd{.fd = err_fd, .events = POLLIN, .revents = 0};
        }
        const int ready = ::poll(pfds, count, -1);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (nfds_t i = 0; i < count; ++i) {
            if ((pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) continue;
            char buf[4096];
            const ssize_t got = ::read(pfds[i].fd, buf, sizeof buf);
            if (got > 0) {
                if (which[i] == 0) out.append(buf, static_cast<std::size_t>(got));
            } else if (got == 0 || errno != EINTR) {
                if (which[i] == 0) out_open = false;
                else err_open = false;
            }
        }
    }
    spawned->stdout_read.reset();
    spawned->stderr_read.reset();
    int status = 0;
    while (::waitpid(static_cast<pid_t>(spawned->pid), &status, 0) < 0 && errno == EINTR) {
    }
    return trim_go_space(out);
}

double folder_lease_idle_of(const EngineConfig &cfg, const FolderRecord &record) {
    auto project = ws::load_project(project_config_of(cfg), record.project);
    if (project && project->file.folder.lease_idle_seconds) {
        return *project->file.folder.lease_idle_seconds;
    }
    return 300.0;
}

std::string folder_duration_string(int64_t seconds) {
    if (seconds < 0) seconds = 0;
    return ws::go_duration_text(seconds * 1000000000LL);
}

std::string folder_seconds_text(double seconds) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%.0f", seconds);
    return buf;
}

// folder_lease.go leaseLive: why the lease no longer holds ("" when live).
std::string folder_lease_live_reason(const FolderLease &lease, double idle) {
    auto identity = folder_proc_identity(static_cast<pid_t>(lease.pid));
    if (!identity) {
        return "holder pid " + std::to_string(lease.pid) + " no longer exists";
    }
    if (static_cast<int64_t>(identity->first) != lease.start) {
        return "holder pid " + std::to_string(lease.pid) + " was reused by another process (start " +
               std::to_string(identity->first) + ", leased by start " + std::to_string(lease.start) + ")";
    }
    if (idle > 0) {
        const int64_t now_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch())
                .count();
        const int64_t since_ns = now_ns - lease.renewed;
        if (static_cast<double>(since_ns) > idle * 1e9) {
            const int64_t rounded = (since_ns + 500'000'000LL) / 1'000'000'000LL;
            return "not renewed for " + folder_duration_string(rounded) + " (lease_idle_seconds " +
                   folder_seconds_text(idle) + ")";
        }
    }
    return {};
}

json::Value folder_string_list_or_null(const std::vector<std::string> &list) {
    return list.empty() ? json::Value::null() : json::Value::strings(list);
}

json::Value folder_cleaned_json(const FolderCleaned &cleaned) {
    return json::Value::object({{"base", json::Value::string(cleaned.base)},
                                {"files", json::Value::integer(cleaned.files)},
                                {"bytes", u64_or_int(cleaned.bytes)}});
}

json::Value folder_shadow_json(const FolderShadow &shadow) {
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("commit", json::Value::string(shadow.commit));
    fields.emplace_back("taken", json::Value::string(shadow.taken));
    fields.emplace_back("checked", json::Value::string(shadow.checked));
    fields.emplace_back("stamp", json::Value::integer(shadow.stamp));
    fields.emplace_back("clean", json::Value::boolean(shadow.clean));
    if (!shadow.ignored_work.empty()) fields.emplace_back("ignored_work", json::Value::strings(shadow.ignored_work));
    if (!shadow.git_work.empty()) fields.emplace_back("git_work", json::Value::strings(shadow.git_work));
    if (!shadow.gitstate.empty()) fields.emplace_back("gitstate", json::Value::string(shadow.gitstate));
    if (shadow.bytes != 0) fields.emplace_back("bytes", json::Value::integer(shadow.bytes));
    return json::Value::object(std::move(fields));
}

json::Value folder_lost_json(const FolderLost &lost) {
    return json::Value::object({{"at", json::Value::string(lost.at)},
                                {"reason", json::Value::string(lost.reason)},
                                {"store", json::Value::string(lost.store)}});
}

json::Value folder_restored_json(const FolderRestored &restored) {
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("at", json::Value::string(restored.at));
    fields.emplace_back("shadow", json::Value::string(restored.shadow));
    fields.emplace_back("shadow_taken", json::Value::string(restored.shadow_taken));
    fields.emplace_back("old_base", json::Value::string(restored.old_base));
    fields.emplace_back("base", json::Value::string(restored.base));
    fields.emplace_back("head", json::Value::string(restored.head));
    fields.emplace_back("written", json::Value::integer(restored.written));
    if (!restored.conflicts.empty()) fields.emplace_back("conflicts", json::Value::strings(restored.conflicts));
    fields.emplace_back("kept", json::Value::strings(restored.kept));
    fields.emplace_back("lost", json::Value::strings(restored.lost));
    return json::Value::object(std::move(fields));
}

json::Value folder_waiting_json(const FolderWaiting &waiting) {
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("at", json::Value::string(waiting.at));
    fields.emplace_back("reason", json::Value::string(waiting.reason));
    if (waiting.stamp != 0) fields.emplace_back("stamp", json::Value::integer(waiting.stamp));
    if (!waiting.base.empty()) fields.emplace_back("base", json::Value::string(waiting.base));
    return json::Value::object(std::move(fields));
}

json::Value folder_lease_view(const EngineConfig &cfg, const FolderRecord &record) {
    if (!record.lease) {
        return json::Value::null();
    }
    const double idle = folder_lease_idle_of(cfg, record);
    const std::string why = folder_lease_live_reason(*record.lease, idle);
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("at", json::Value::string(record.lease->at));
    if (!why.empty()) fields.emplace_back("expired", json::Value::string(why));
    fields.emplace_back("idle_seconds", json::Value::number(json_float_text(idle)));
    fields.emplace_back("label", json::Value::string(record.lease->label));
    fields.emplace_back("live", json::Value::boolean(why.empty()));
    fields.emplace_back("pid", json::Value::integer(record.lease->pid));
    fields.emplace_back(
        "renewed",
        json::Value::string(folder_rfc3339(
            std::chrono::system_clock::time_point{std::chrono::nanoseconds{record.lease->renewed}}, true)));
    fields.emplace_back("start", json::Value::integer(record.lease->start));
    fields.emplace_back("uid", json::Value::integer(record.lease->uid));
    return sorted_object(std::move(fields));
}

std::uint64_t folder_upper_bytes(const FolderRecord &record) {
    const std::string root = ws::join_path(record.store, "upper");
    std::set<unsigned long long> seen;
    std::uint64_t total = 0;
    const auto account = [&](const struct stat &st) {
        if (seen.insert(static_cast<unsigned long long>(st.st_ino)).second) {
            total += static_cast<std::uint64_t>(st.st_blocks) * 512;
        }
    };
    std::function<void(const std::string &)> walk = [&](const std::string &dir) {
        auto entries = ovl::sys::stdfs::read_dir(dir);
        if (!entries) return;
        for (const auto &entry : *entries) {
            const std::string path = ws::join_path(dir, entry.name);
            struct stat st {};
            if (::lstat(path.c_str(), &st) != 0) continue;
            account(st);
            if (S_ISDIR(st.st_mode)) walk(path);
        }
    };
    struct stat root_st {};
    if (::lstat(root.c_str(), &root_st) == 0) {
        account(root_st);
        if (S_ISDIR(root_st.st_mode)) walk(root);
    }
    return total;
}

json::Value folder_view_json(const EngineConfig &cfg, const Layout &layout, const FolderRecord &record) {
    const FolderGit empty_git{};
    const FolderGit &git = record.git ? *record.git : empty_git;
    const std::string state = folder_unit_state(layout, record.id);
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("agent_socket", json::Value::string(ws::join_path(record.parent, "agent.sock")));
    fields.emplace_back("base", json::Value::string(git.base));
    fields.emplace_back("bind", sorted_object({{"source", json::Value::string(record.parent)},
                                                {"target", json::Value::string(parent_dir_of(record.path_in_container))}}));
    fields.emplace_back("build_dirs", folder_string_list_or_null(record.build_dirs));
    fields.emplace_back("caps", sorted_object({{"max_upper_bytes", json::Value::integer(record.max_upper_bytes)},
                                                {"trash_max_bytes", json::Value::integer(record.trash_max_bytes)}}));
    fields.emplace_back("cleaned", git.cleaned ? folder_cleaned_json(*git.cleaned) : json::Value::null());
    fields.emplace_back("conflicts", folder_string_list_or_null(git.conflicts));
    fields.emplace_back("created", json::Value::string(record.created));
    fields.emplace_back("generation", json::Value::string(record.generation));
    fields.emplace_back("git_store", sorted_object({{"source", json::Value::string(git.canonical)},
                                                     {"target", json::Value::string("/git-store")}}));
    fields.emplace_back("head", json::Value::string(git.head));
    fields.emplace_back("id", json::Value::string(record.id));
    fields.emplace_back("lease", folder_lease_view(cfg, record));
    fields.emplace_back("limits", sorted_object({{"git_refs", json::Value::string("HEAD")},
                                                  {"lockfile", json::Value::boolean(true)}}));
    fields.emplace_back("lost", record.lost ? folder_lost_json(*record.lost) : json::Value::null());
    fields.emplace_back("materialized", folder_string_list_or_null(git.materialized));
    fields.emplace_back("mount", json::Value::string(record.mount));
    fields.emplace_back("owner_uid", json::Value::integer(record.owner_uid));
    fields.emplace_back("parent", json::Value::string(record.parent));
    fields.emplace_back("path_in_container", json::Value::string(record.path_in_container));
    fields.emplace_back("project", json::Value::string(record.project));
    fields.emplace_back("rechains", json::Value::integer(git.rechains));
    fields.emplace_back("repo", json::Value::string(git.repo));
    fields.emplace_back("repo_bind", sorted_object({{"source", json::Value::string(git.repo_parent)},
                                                     {"target", json::Value::string(parent_dir_of(git.repo))}}));
    fields.emplace_back("repo_mount", json::Value::string(git.repo_mount));
    fields.emplace_back("restored", record.restored ? folder_restored_json(*record.restored) : json::Value::null());
    fields.emplace_back("shadow", git.shadow ? folder_shadow_json(*git.shadow) : json::Value::null());
    if (record.kind == "overlay") {
        // The snapshot (null: none yet), why the last attempt failed, and the
        // work the upper holds now.
        fields.emplace_back("snapshot", record.snapshot ? folder_snapshot_json(*record.snapshot) : json::Value::null());
        fields.emplace_back("snapshot_error", record.snapshot_error ? folder_snapshot_error_json(*record.snapshot_error)
                                                                    : json::Value::null());
        const OverlayChanges changes = overlay_changes_of(record);
        std::vector<std::pair<std::string, json::Value>> said{{"clean", json::Value::boolean(changes.clean)}};
        if (!changes.paths.empty()) said.emplace_back("paths", json::Value::strings(changes.paths));
        if (!changes.error.empty()) said.emplace_back("error", json::Value::string(changes.error));
        fields.emplace_back("changes", json::Value::object(std::move(said)));
    }
    fields.emplace_back("space", sorted_object({{"booked", json::Value::integer(record.max_upper_bytes)},
                                                 {"charged", json::Value::integer(static_cast<int64_t>(folder_upper_bytes(record)))}}));
    fields.emplace_back("state", json::Value::string(state));
    fields.emplace_back("unit", json::Value::string(folder_unit_name(layout, record.id)));
    fields.emplace_back("waiting", git.waiting ? folder_waiting_json(*git.waiting) : json::Value::null());
    fields.emplace_back("waiting_rechain",
                        git.waiting_rechain ? folder_waiting_json(*git.waiting_rechain) : json::Value::null());
    return sorted_object(std::move(fields));
}

void folder_print_text(const EngineConfig &cfg, const Layout &layout, const FolderRecord &record) {
    const FolderGit empty_git{};
    const FolderGit &git = record.git ? *record.git : empty_git;
    write_fd(STDOUT_FILENO, record.id + "\t" + record.project + "\t" + record.mount + "\tbase=" + git.base +
                                "\thead=" + git.head + "\tconflicts=" + std::to_string(git.conflicts.size()) + "\t" +
                                folder_unit_state(layout, record.id) + "\n");
    if (record.lost) {
        write_fd(STDOUT_FILENO, "\tlost\t" + record.lost->at + ": " + record.lost->reason + " (store: " +
                                    record.lost->store + ")\n");
    }
    if (record.restored && record.kind == "overlay") {
        const FolderRestored &restored = *record.restored;
        std::string kept;
        for (const std::string &k : restored.kept) kept += (kept.empty() ? "" : "; ") + k;
        write_fd(STDOUT_FILENO, "\trestored\t" + restored.at + " onto " + restored.base + ": " + kept + "\n");
        for (const std::string &lost : restored.lost) {
            write_fd(STDOUT_FILENO, "\tlost\t" + lost + "\n");
        }
    } else if (record.restored) {
        const FolderRestored &restored = *record.restored;
        write_fd(STDOUT_FILENO, "\trestored\t" + restored.at + " from shadow " + restored.shadow + " of " +
                                    restored.shadow_taken + " onto " + restored.base + "\n");
        for (const std::string &lost : restored.lost) {
            write_fd(STDOUT_FILENO, "\tlost\t" + lost + "\n");
        }
    }
    if (record.kind == "overlay") {
        if (!record.snapshot) {
            write_fd(STDOUT_FILENO, "\tsnapshot\tno snapshot yet\n");
        } else {
            write_fd(STDOUT_FILENO, "\tsnapshot\t" + record.snapshot->taken +
                                        (record.snapshot->mapped_flushed
                                             ? ""
                                             : " (stores into shared mappings may be missing)") +
                                        "\n");
        }
        if (record.snapshot_error) {
            write_fd(STDOUT_FILENO,
                     "\tsnapshot failed\t" + record.snapshot_error->at + ": " + record.snapshot_error->reason + "\n");
        }
    }
    for (const std::string &conflict : git.conflicts) {
        write_fd(STDOUT_FILENO, "\tconflict\t" + conflict + "\n");
    }
    if (git.waiting) {
        write_fd(STDOUT_FILENO, "\twaiting\tshadow since " + git.waiting->at + ": " + git.waiting->reason + "\n");
    }
    if (git.waiting_rechain) {
        write_fd(STDOUT_FILENO, "\twaiting\trechain onto " + git.waiting_rechain->base + " since " +
                                    git.waiting_rechain->at + ": " + git.waiting_rechain->reason + "\n");
    }
    if (record.lease) {
        const double idle = folder_lease_idle_of(cfg, record);
        const std::string why = folder_lease_live_reason(*record.lease, idle);
        if (!why.empty()) {
            write_fd(STDOUT_FILENO,
                     "\tlease\tfree: " + folder_lease_holder(*record.lease) + ": " + why + "\n");
        } else {
            write_fd(STDOUT_FILENO,
                     "\tleased\t" + folder_lease_holder(*record.lease) + " (not reaped, not released)\n");
        }
    }
    if (git.cleaned) {
        std::string build_dirs;
        for (const std::string &dir : record.build_dirs) {
            if (!build_dirs.empty()) build_dirs.push_back(':');
            build_dirs += dir;
        }
        write_fd(STDOUT_FILENO, "\tcleaned\tfiles=" + std::to_string(git.cleaned->files) + "\tbytes=" +
                                    std::to_string(git.cleaned->bytes) + "\tbuild_dirs=" + build_dirs +
                                    "\trechain=" + git.cleaned->base + "\n");
    }
}

struct FolderTrashEntry {
    std::string stamp;
    std::string path;
    int64_t bytes = 0;
};

// stampAfter (folder_agent.go): orders trash stamps <ns>-<seq> newest first.
// strconv.ParseUint fails a key with the wrong syntax as 0 and an overflowing
// one as its range limit.
std::pair<std::uint64_t, std::uint64_t> folder_stamp_key(std::string_view stamp) {
    const std::size_t dash = stamp.find('-');
    const std::string_view ns = dash == std::string_view::npos ? stamp : stamp.substr(0, dash);
    const std::string_view seq = dash == std::string_view::npos ? std::string_view{} : stamp.substr(dash + 1);
    const auto parse_uint = [](std::string_view text) -> std::uint64_t {
        if (text.empty()) return 0;
        for (const char c : text) {
            if (c < '0' || c > '9') return 0;
        }
        std::uint64_t value = 0;
        for (const char c : text) {
            const std::uint64_t digit = static_cast<std::uint64_t>(c - '0');
            if (value > (UINT64_MAX - digit) / 10) return UINT64_MAX;
            value = value * 10 + digit;
        }
        return value;
    };
    return {parse_uint(ns), parse_uint(seq)};
}

// trashWalk: filepath.WalkDir(root, ...) of folderTrashEntries. Directories
// are read in name order; every entry that is not a directory is charged its
// lstat size, or 0 when it vanished before the lstat (as Go's d.Info()).
void folder_trash_walk(const std::string &dir, const std::string &rel, const std::string &stamp,
                       std::vector<FolderTrashEntry> &out) {
    auto entries = ovl::sys::stdfs::read_dir(dir);
    if (!entries) return;
    std::sort(entries->begin(), entries->end(),
              [](const auto &a, const auto &b) { return a.name < b.name; });
    for (const auto &entry : *entries) {
        const bool is_dir = entry.ok() && S_ISDIR(entry.metadata->st_mode);
        const std::string child_rel = rel.empty() ? entry.name : rel + "/" + entry.name;
        if (is_dir) {
            folder_trash_walk(entry.path, child_rel, stamp, out);
            continue;
        }
        FolderTrashEntry item;
        item.stamp = stamp;
        item.path = child_rel;
        item.bytes = entry.ok() ? static_cast<int64_t>(entry.metadata->st_size) : 0;
        out.push_back(std::move(item));
    }
}

// trashEntries (folder_agent.go): the folder's trash, newest first:
// <trash>/<ns>-<seq>/<path>. nil when the trash is absent or holds no file.
std::expected<std::vector<FolderTrashEntry>, IoError> folder_trash_entries(const FolderRecord &record) {
    const std::string trash = ws::join_path(record.store, "trash");
    auto stamps = ovl::sys::stdfs::read_dir(trash);
    if (!stamps) {
        if (stamps.error() == ENOENT) return std::vector<FolderTrashEntry>{};
        // os.ReadDir's error is the PathError of the open that fails; a
        // regular file at the trash path reports "open <path>: not a
        // directory" (measured against Go's own workspaced on this host).
        return std::unexpected(IoError{stamps.error(), go_path_error("open", trash, stamps.error())});
    }
    std::sort(stamps->begin(), stamps->end(),
              [](const auto &a, const auto &b) { return a.name < b.name; });
    std::vector<FolderTrashEntry> out;
    for (const auto &stamp : *stamps) {
        if (!(stamp.ok() && S_ISDIR(stamp.metadata->st_mode))) continue;
        folder_trash_walk(stamp.path, "", stamp.name, out);
    }
    std::stable_sort(out.begin(), out.end(), [](const FolderTrashEntry &a, const FolderTrashEntry &b) {
        return folder_stamp_key(a.stamp) > folder_stamp_key(b.stamp);
    });
    return out;
}

json::Value folder_trash_json(const std::vector<FolderTrashEntry> &entries) {
    if (entries.empty()) return json::Value::null();
    std::vector<json::Value> items;
    items.reserve(entries.size());
    for (const FolderTrashEntry &entry : entries) {
        items.push_back(json::Value::object({
            {"stamp", json::Value::string(entry.stamp)},
            {"path", json::Value::string(entry.path)},
            {"bytes", json::Value::integer(entry.bytes)},
        }));
    }
    return json::Value::array(std::move(items));
}

// folderStatus (folder_agent.go): folderView plus the trash, one JSON object.
std::expected<void, IoError> folder_status_cmd(const EngineConfig &cfg, const Layout &layout,
                                               const FolderRecord &record) {
    // folderStatus builds folderView (folderUnitState's hostCtl included)
    // before trashEntries; the order is visible when the trash read fails.
    json::Value view = folder_view_json(cfg, layout, record);
    auto entries = folder_trash_entries(record);
    if (!entries) return std::unexpected(entries.error());
    std::vector<std::pair<std::string, json::Value>> fields = view.object();
    const auto at = std::lower_bound(
        fields.begin(), fields.end(), std::string_view("trash"),
        [](const std::pair<std::string, json::Value> &field, std::string_view key) { return field.first < key; });
    fields.insert(at, {"trash", folder_trash_json(*entries)});
    write_fd(STDOUT_FILENO, json::Value::object(std::move(fields)).dump() + "\n");
    return {};
}

std::expected<void, IoError> folder_list_cmd(const EngineConfig &cfg, const Layout &layout, int uid,
                                             const std::string &only, bool as_json) {
    const std::string dir = folder_state_dir(layout);
    std::vector<std::string> ids;
    std::error_code ec;
    if (std::filesystem::is_directory(dir, ec)) {
        std::filesystem::directory_iterator it(dir, ec);
        const std::filesystem::directory_iterator end;
        while (!ec && it != end) {
            const std::string name = it->path().filename().string();
            if (name.size() > 5 && name.ends_with(".json")) {
                ids.push_back(name.substr(0, name.size() - 5));
            }
            it.increment(ec);
        }
    }
    std::sort(ids.begin(), ids.end());
    std::vector<json::Value> views;
    for (const std::string &id : ids) {
        auto record = ws::load_folder(layout, id);
        if (!record) {
            return std::unexpected(record.error());
        }
        if (uid != static_cast<int>(::geteuid()) && uid != static_cast<int>(record->owner_uid)) {
            continue;
        }
        if (!only.empty() && record->id != only) {
            continue;
        }
        if (as_json) {
            views.push_back(folder_view_json(cfg, layout, *record));
        } else {
            folder_print_text(cfg, layout, *record);
        }
    }
    if (as_json) {
        const json::Value list = views.empty() ? json::Value::null() : json::Value::array(std::move(views));
        write_fd(STDOUT_FILENO, sorted_object({{"folders", list}}).dump() + "\n");
    }
    return {};
}

std::string folder_io_text(const IoError &error) {
    return error.text.empty() ? error.to_string() : error.text;
}

// Go's len(jsonStrings(report[key])): the string items of a JSON array only.
std::size_t report_string_count(const json::Value &report, std::string_view key) {
    const json::Value *field = report.field(key);
    if (field == nullptr || !field->is_array()) {
        return 0;
    }
    return static_cast<std::size_t>(std::count_if(
        field->array().begin(), field->array().end(),
        [](const json::Value &item) { return item.kind() == json::Value::Kind::String; }));
}

// Go's uint64(report["deleted_build_bytes"].(float64)) on amd64: the compiled
// conversion (CVTTSD2SQ, out of range and NaN give int64 min; values at or
// above 2^63 subtract 2^63, convert and set bit 63), a report number as the
// float64 Unmarshal gave, and 0 for an absent or non-number entry.
std::uint64_t report_bytes(const json::Value &report, std::string_view key) {
    const json::Value *field = report.field(key);
    if (field == nullptr || field->kind() != json::Value::Kind::Int) {
        return 0;
    }
    const double value = std::strtod(field->number_text().c_str(), nullptr);
    constexpr double kTwo63 = 9223372036854775808.0;
    const auto cvt_signed = [](double x) -> std::uint64_t {
        // CVTTSD2SQ: NaN and anything outside [INT64_MIN, 2^63) returns 0x8000...
        if (std::isnan(x) || x >= kTwo63 || x < -kTwo63) {
            return UINT64_C(0x8000000000000000);
        }
        return static_cast<std::uint64_t>(static_cast<std::int64_t>(x));
    };
    if (std::isnan(value) || value >= kTwo63) {
        return cvt_signed(value - kTwo63) | UINT64_C(0x8000000000000000);
    }
    return cvt_signed(value);
}

// finishRechain (folder.go:1350-1376), shared by folder -op rechain and
// recoverOne. Each step is idempotent: a recovery of a journal whose record
// already names the new view resumes after the record.
std::expected<void, IoError> folder_rechain_finish(LifecycleWorld &world, FolderRecord &r,
                                                   const FolderRechainJournal &journal, const json::Value *report) {
    if (r.view != journal.view) {
        r.views += 1;
        r.view = journal.view;
        r.lowers = journal.lowers;
        r.generation = journal.generation;
        if (!r.git) r.git = FolderGit{};
        r.git->base = journal.base;
        r.git->gen_commit = journal.base;
        // Go's report["head"].(string): a missing or non-string head is the
        // empty string, never the record's old head.
        r.git->head.clear();
        r.git->conflicts.clear();
        FolderCleaned cleaned;
        cleaned.base = journal.base;
        if (report != nullptr) {
            if (const json::Value *head = report->field("head");
                head != nullptr && head->kind() == json::Value::Kind::String) {
                r.git->head = head->str();
            }
            if (const json::Value *conflicts = report->field("conflicts");
                conflicts != nullptr && conflicts->is_array()) {
                for (const json::Value &item : conflicts->array()) {
                    if (item.kind() == json::Value::Kind::String) r.git->conflicts.push_back(item.str());
                }
            }
            cleaned.files = static_cast<int64_t>(report_string_count(*report, "deleted_build_outputs"));
            cleaned.bytes = report_bytes(*report, "deleted_build_bytes");
        }
        r.git->cleaned = cleaned;
        r.git->rechains += 1;
        r.pending.reset();
        auto saved = save_folder(world.layout, r);
        if (!saved) return saved;
    }
    WS_KILL_POINT("folder-recorded");
    if (world.snaps == nullptr) {
        return std::unexpected(IoError(ENOTCONN, "folder " + r.id + ": no snapshot store for the old view"));
    }
    auto old_removed = world.snaps->remove(journal.old_view);
    if (!old_removed && !old_removed.error().is_not_found()) {
        log_info("folder: old view not removed",
                 {{"folder", r.id}, {"view", journal.old_view}, {"error", old_removed.error().text}}, "WARN");
    }
    WS_KILL_POINT("folder-old-view-removed");
    if (auto started = start_folder_mount_units(world.layout, r, world.config_path, world.self_path); !started) {
        return started;
    }
    const std::string plan = join_path(r.store, "rechain-plan");
    std::error_code ec;
    std::filesystem::remove_all(plan, ec);
    if (ec) return std::unexpected(IoError(ec.value(), "remove " + plan + ": " + ec.message()));
    return remove_folder_rechain_journal(world.layout, r.id);
}

// rollBackRechain (folder.go:1380-1398): the upper is untouched, so the folder
// comes back on its old chain. Returns success once rolled back; the caller
// keeps the cause as its own error. A failure carries Go's cause-prefixed text.
std::expected<void, IoError> folder_rechain_rollback(LifecycleWorld &world, FolderRecord &r,
                                                     const FolderRechainJournal &journal, const std::string &cause) {
    const std::string prefix = cause.empty() ? std::string("%!w(<nil>)") : cause;
    FolderPending settle;
    settle.op = "settle";
    auto settled = folder_job_run(world, r, settle);
    if (!settled) {
        return std::unexpected(IoError(settled.error().errno_value,
                                       prefix + "; rolling back: " + folder_io_text(settled.error())));
    }
    if (world.snaps == nullptr) {
        return std::unexpected(IoError(ENOTCONN, "folder " + r.id + ": no snapshot store for the view"));
    }
    auto removed = world.snaps->remove(journal.view);
    if (!removed && !removed.error().is_not_found()) {
        return std::unexpected(IoError(EINVAL, prefix + "; rolling back: remove view " + journal.view + ": " +
                                                    removed.error().text));
    }
    r.pending.reset();
    auto saved = save_folder(world.layout, r);
    if (!saved) return saved;
    auto started = start_folder_mount_units(world.layout, r, world.config_path, world.self_path);
    if (!started) {
        return std::unexpected(IoError(started.error().errno_value,
                                       prefix + "; and the folder could not be mounted again: " +
                                           folder_io_text(started.error())));
    }
    auto gone = remove_folder_rechain_journal(world.layout, r.id);
    if (!gone) return gone;
    return {};
}

/// parse_flags implements flag.RequestFlagSet.Parse with ContinueOnError for the
/// supplied definitions. Go accepts one or two leading dashes, stops at the
/// first positional argument, and lets a defined flag be set repeatedly.
} // namespace

std::map<std::string, std::string> parse_request_flags(const std::vector<std::string> &args) {
    return parse_request_flags_impl(args);
}

RequestFlagSet parse_flags(const std::vector<std::string> &argv, const std::vector<std::string> &defined,
                            const std::vector<std::string> &bools) {
    goflag::FlagSet set("request", goflag::ErrorHandling::ContinueOnError);
    for (const std::string &name : defined) {
        if (std::find(bools.begin(), bools.end(), name) != bools.end()) set.Bool(name, false, "");
        else set.String(name, "", "");
    }
    RequestFlagSet out;
    (void)set.Parse(argv);
    out.error = set.error();
    out.help = set.help();
    out.positional = set.args();
    for (const std::string &name : defined) {
        if (!set.IsSet(name)) {
            continue; // Go's FlagSet.Visit reports only the flags the argv named
        }
        if (std::find(bools.begin(), bools.end(), name) != bools.end()) out.bools[name] = set.BoolValue(name);
        else out.values[name] = set.StringValue(name);
    }
    return out;
}

std::expected<SnapUsage, SnapError> read_only_usage(SnapshotStore &store, std::string_view key,
                                                    int64_t timeout_seconds, const CancelContext *parent) {
    // readOnly.bound (main.go:625-638): context.WithTimeout(parent, r.timeout)
    // around a synchronous Usage call. It relabels only an error that is
    // already present when the child context has expired; a call blocked in
    // the store's plain flock is not interrupted, as in Go:
    // "plugin unresponsive: Usage KEY timed out after N s".
    CancelContext ctx;
    ctx.has_deadline = true;
    ctx.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
    ctx.cancelled = parent != nullptr ? parent->cancelled : nullptr;
    if (parent != nullptr && parent->has_deadline && parent->deadline < ctx.deadline) {
        ctx.deadline = parent->deadline;
    }
    auto usage = store.usage(key, &ctx);
    if (!usage && ctx.error() == "context deadline exceeded") {
        return std::unexpected(SnapError{SnapErrKind::Other, ETIMEDOUT,
                                         "plugin unresponsive: Usage " + std::string(key) + " timed out after " +
                                             std::to_string(timeout_seconds) + " s"});
    }
    return usage;
}

namespace {

/// logger_warn: a WARN record through auditLogger after the request's own
/// attributes (component, op, request, invocation, pid). auditLogger is not
/// the client logger, so this writes JSONL only.
void logger_warn(std::string_view message, const std::vector<std::pair<std::string, std::string>> &attrs) {
    const int pid = sysx::get_pid();
    std::vector<std::pair<std::string, std::string>> fields = {
        {"component", std::string(kProgramName)}, {"op", g_op}, {"request", g_request_id},
        {"invocation", g_invocation}, {"pid", std::to_string(pid)},
    };
    fields.insert(fields.end(), attrs.begin(), attrs.end());
    if (g_log_cfg == nullptr || g_log_cfg->log_file.empty()) {
        return;
    }
    std::vector<Attr> record_attrs;
    record_attrs.reserve(attrs.size());
    for (const auto &item : attrs) {
        record_attrs.push_back(Attr::str(item.first, item.second));
    }
    if (g_audit_session) {
        g_audit_session->record(Level::Warn, message, std::move(record_attrs));
    }
}


// config (daemon.go:105, main.go:475-476): showConfig -project P, the stored
// project file of P (project.go loadProject: "does not exist on this service"
// when there is no record), or every stored project's file in name order,
// each named on stderr when it does not load.
int cmd_config(const EngineConfig &cfg, const std::vector<std::string> &args) {
    const RequestFlagSet flags = parse_flags(args, {"config", "project"}, {});
    if (flags.help) {
        write_fd(STDERR_FILENO, flag_usage("config"));
        g_recorded = true;
        return 0;
    }
    if (!flags.error.empty()) {
        write_fd(STDERR_FILENO, flags.error + "\n" + flag_usage("config"));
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
    const RequestFlagSet flags = parse_flags(args, {"config", "full-argv", "project"}, {"full-argv"});
    if (flags.help) {
        return 0;
    }
    const bool full = flags.bools.count("full-argv") != 0 && flags.bools.at("full-argv");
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
    const RequestFlagSet flags = parse_flags(args, {"config", "full-argv"}, {"full-argv"});
    if (flags.positional.size() != 1 || !(request_id_ok(flags.positional[0]) || oid_pattern(flags.positional[0]))) {
        return command_usage_error("explain", "explain takes one request id (12 hex digits), or one full commit id");
    }
    const std::string key = flags.positional[0];
    const bool full = flags.bools.count("full-argv") != 0 && flags.bools.at("full-argv");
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
        if (id.empty() || own_full_argv_disclosure(fields, full, key)) {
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

std::expected<ArchiveHeadroom, IoError> archive_headroom(const EngineConfig &cfg, SnapshotStore &store);
std::string admission_space_account(const EngineConfig &cfg, SnapshotStore &store, const ArchiveHeadroom &headroom);
bool maintenance_interval_elapsed(const EngineConfig &cfg);
bool wait_maintenance(const EngineConfig &cfg, std::chrono::system_clock::time_point asked,
                      std::chrono::milliseconds bound);
int archive_restore_error(const IoError &error);

std::string run_isolation_json_impl(const EngineConfig &cfg) {
    // Config.isolation (isolation.go:82-165), including the project branch
    // selected by OVERLAY_LAND_PROJECT.
    const auto cover_json = [](std::string_view dir, bool writable = false, bool single = false) {
        std::vector<std::pair<std::string, json::Value>> fields{{"dir", json::Value::string(std::string(dir))},
                                                                  {"writable", json::Value::boolean(writable)}};
        if (single) fields.emplace_back("single", json::Value::boolean(true));
        return json::Value::object(std::move(fields));
    };
    const auto parent_dir = [](const std::string &path) {
        if (path.empty()) return std::string(".");
        const std::size_t slash = path.rfind('/');
        if (slash == std::string::npos) return std::string(".");
        return slash == 0 ? std::string("/") : path.substr(0, slash);
    };
    const auto getenv = [](const char *name) {
        const char *value = ::getenv(name);
        return value != nullptr ? std::string(value) : std::string();
    };
    const auto absolute = [](const std::string &path) {
        // main.go absolute: absolute, already canonical, and not "/".
        return !path.empty() && path.front() == '/' && clean_path(path) == path && path != "/";
    };
    const std::string current = getenv("OVERLAY_LAND_PROJECT");
    std::vector<std::string> ro{cfg.root, cfg.state, parent_dir(cfg.socket)};
    if (!cfg.log_file.empty()) ro.push_back(parent_dir(cfg.log_file));
    if (!cfg.projects.empty()) ro.push_back(cfg.projects);
    if (!cfg.control.empty() && cfg.control.front() == '/') ro.push_back(parent_dir(cfg.control));
    std::vector<std::string> forbidden;
    for (const std::string *dir : {&cfg.root, &cfg.state, &cfg.view, &cfg.projects}) {
        if (!dir->empty() && *dir != ".") forbidden.push_back(*dir);
    }
    for (const std::string *path : {&cfg.socket, &cfg.log_file, &cfg.control}) {
        const std::string dir = parent_dir(*path);
        if (!path->empty() && dir != ".") forbidden.push_back(dir);
    }
    forbidden.insert(forbidden.end(), {"/run", "/proc", "/sys"});
    if (!cfg.projects.empty()) {
        std::error_code error;
        std::vector<std::string> claims;
        // filepath.Glob(path.Join(projects, "*.claim")) treats glob metacharacters
        // in projects as patterns; mirror it rather than iterating the literal dir.
        const std::filesystem::path project_path(cfg.projects);
        const std::filesystem::path parent = project_path.parent_path();
        const std::string pattern = project_path.filename().string();
        for (const auto &dir : std::filesystem::directory_iterator(parent.empty() ? "." : parent, error)) {
            if (error || !dir.is_directory(error)) continue;
            if (::fnmatch(pattern.c_str(), dir.path().filename().c_str(), 0) != 0) continue;
            for (const auto &entry : std::filesystem::directory_iterator(dir.path(), error)) {
                if (error || !entry.is_regular_file(error)) continue;
                const std::string path = entry.path().string();
                if (path.ends_with(".claim")) claims.push_back(path);
            }
        }
        std::sort(claims.begin(), claims.end()); // filepath.Glob order
        for (const std::string &path : claims) {
            auto data = ovl::sys::stdfs::read_to_string(path);
            if (!data) continue;
            auto claim = parse_claim(*data);
            if (!claim) continue;
            const std::size_t slash = path.find_last_of('/');
            const std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
            const std::string name = base.substr(0, base.size() - std::string_view(".claim").size());
            std::vector<std::string> dirs;
            for (const std::string &dir : *claim) {
                if (dir.starts_with(kLegacyWorktreeClaimPrefix)) continue;
                dirs.push_back(dir);
            }
            if (name != current) forbidden.insert(forbidden.end(), dirs.begin(), dirs.end());
            if (current.empty()) ro.insert(ro.end(), dirs.begin(), dirs.end());
        }
    }
    std::sort(ro.begin(), ro.end());
    std::vector<json::Value> covers;
    for (const std::string &dir : ro) {
        if (!covers.empty() && covers.back().field("dir")->str() == dir) continue;
        bool nested = false;
        for (const json::Value &parent : covers) {
            const std::string &parent_dir = parent.field("dir")->str();
            nested = nested || (dir.size() > parent_dir.size() && dir.starts_with(parent_dir) && dir[parent_dir.size()] == '/');
        }
        if (!nested) covers.push_back(cover_json(dir));
    }
    bool minimal_root = false;
    bool network = true;
    std::vector<json::Value> exposes;
    const bool project = !current.empty();
    if (project) {
        // isolation.go:125-149: a project build gets a minimal root, no
        // network, a writable view and path, read-only repository, modules and
        // tar directory; non-absolute exposes are dropped.
        minimal_root = true;
        network = false;
        std::vector<std::pair<std::string, std::pair<bool, bool>>> wanted{
            {cfg.view, {true, false}},
            {getenv("OVERLAY_LAND_PATH"), {true, true}},
            {getenv("OVERLAY_LAND_REPO"), {false, false}},
            {getenv("OVERLAY_LAND_MODULES"), {false, false}},
        };
        // filepath.Dir of the tar: Clean of everything before its last slash.
        const std::string tar = getenv("OVERLAY_LAND_TAR");
        if (!tar.empty()) {
            const std::size_t slash = tar.rfind('/');
            wanted.push_back({slash == std::string::npos ? std::string(".") : clean_path(tar.substr(0, slash + 1)),
                              {false, false}});
        }
        for (const auto &[dir, flags] : wanted) {
            if (!absolute(dir)) continue;
            exposes.push_back(cover_json(dir, flags.first, flags.second));
        }
    }
    json::Value exposes_value = project ? json::Value::array(std::move(exposes)) : json::Value::null();
    return json::Value::object({
        {"covers", json::Value::array(std::move(covers))},
        {"exposes", std::move(exposes_value)},
        {"network", json::Value::boolean(network)},
        {"forbidden", [&] { std::vector<json::Value> values; for (const std::string &dir : forbidden) values.push_back(json::Value::string(dir)); return json::Value::array(std::move(values)); }()},
        {"minimal_root", json::Value::boolean(minimal_root)},
    }).dump();
}

std::expected<std::vector<SnapMount>, IoError> run_fork_mounts(std::vector<SnapMount> mounts) {
    for (SnapMount &mount : mounts) {
        if (mount.type != "overlay") continue;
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

void restore_workdirs(const std::vector<SnapMount> &mounts) {
    for (const SnapMount &mount : mounts) {
        for (const std::string &option : mount.options) {
            if (!option.starts_with("workdir=")) continue;
            const std::string path = option.substr(std::string("workdir=").size()) + "/work";
            struct stat info {};
            if (::lstat(path.c_str(), &info) == 0 && (info.st_mode & 0700) != 0700 && info.st_uid == ::geteuid()) {
                if (::chmod(path.c_str(), 0700) != 0) {
                    logger_warn("cannot restore owner access to overlay workdir", {{"path", path}, {"error", go_errno_text(errno)}});
                }
            }
        }
    }
}

int cmd_run(const EngineConfig &cfg, const std::vector<std::string> &args) {
    // Go's request context is cancelled by SIGTERM from the start of the
    // request (signal.NotifyContext in Main), not only while the command runs:
    // a TERM before the build starts cancels it ("context canceled").
    struct sigaction run_term {};
    struct sigaction old_term {};
    run_term.sa_handler = run_cancel;
    ::sigemptyset(&run_term.sa_mask);
    run_term.sa_flags = 0;
    g_run_cancelled = 0;
    g_run_child = -1;
    if (::sigaction(SIGTERM, &run_term, &old_term) != 0) {
        return fail_with("sigaction: " + std::string(std::strerror(errno)));
    }
    struct RestoreTerm {
        struct sigaction old;
        ~RestoreTerm() { (void)::sigaction(SIGTERM, &old, nullptr); }
    } restore_term{old_term};
    const RequestFlagSet flags = parse_flags(args, {"config", "commit", "generation", "protect"}, {});
    if (flags.help) {
        write_fd(STDERR_FILENO, flag_usage("run"));
        g_recorded = true;
        return 0;
    }
    if (!flags.error.empty()) return command_usage_error("run", flags.error);
    const auto commit = flags.values.find("commit");
    if (commit == flags.values.end() || flags.positional.empty()) {
        return command_usage_error("run", "run requires -commit NAME -- command [args...]");
    }
    const std::string generation = flags.values.count("generation") ? flags.values.at("generation") : "";
    std::vector<std::string> protects;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string &arg = args[i];
        if (arg == "--" || arg.empty() || arg[0] != '-') {
            break;
        }
        if (arg == "-protect" || arg == "--protect") {
            if (i + 1 < args.size()) {
                protects.push_back(args[++i]);
            }
        } else if (arg.starts_with("-protect=") || arg.starts_with("--protect=")) {
            protects.push_back(arg.substr(arg.find('=') + 1));
        } else if (arg.find('=') == std::string::npos && i + 1 < args.size()) {
            // All run flags are strings. Skip their value, but never inspect a
            // command argument after a positional or `--` terminates parsing.
            ++i;
        }
    }
    for (const std::string *name : {&commit->second, &generation}) {
        if (!name->empty()) {
            auto valid = check_snapshot_name("snapshot name", *name);
            if (!valid) {
                g_last_error = valid.error().text;
                return kExitUsage;
            }
        }
    }
    for (const std::string &protect : protects) {
        const std::string *name = &protect;
        if (!name->empty()) {
            auto valid = check_snapshot_name("snapshot name", *name);
            if (!valid) {
                g_last_error = valid.error().text;
                return kExitUsage;
            }
        }
    }
    // runBuild dials the plugin once before all direct SnapshotStore calls;
    // the Go plugin itself exposes readiness only, not snapshot RPC methods.
    auto plugin = dial_snapshot_plugin(cfg.socket,
                                       readonly_plugin_timeout(cfg));
    if (!plugin) return fail_with(plugin.error());
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) return fail_with(store.error().text);
    // Go resolves before any admission side effect, so an invalid parent or an
    // occupied destination neither increments admissions nor requests maintenance.
    auto initial = resolve_build(*store, commit->second, generation, cfg.checkpoint_depth);
    if (!initial) return fail_with(initial.error().text);
    const std::string lease_dir = join_path(cfg.state, "leases");
    if (auto made = mkdir_all_0700(lease_dir); !made) return fail_with(made.error().to_string());
    std::vector<ovl::sys::UniqueFd> pins;
    std::vector<std::string> pinned_names = protects;
    if (!generation.empty()) {
        pinned_names.push_back(generation);
    }
    for (const std::string &name : pinned_names) {
        auto pin = lock_verified(join_path(lease_dir, name + ".lease"), LockMode::Shared,
                                 std::chrono::seconds(cfg.lock_timeout_seconds), "lease " + name);
        if (!pin) return fail_with("pin \"" + name + "\" for the build: " + pin.error().to_string());
        pins.push_back(std::move(*pin));
    }
    const std::string pause_path = join_path(cfg.state, "paused");
    auto pause = ovl::sys::stdfs::read_to_string(pause_path);
    if (pause) {
        g_last_error = "admission paused by operator: " + trim_space(*pause) + " (run `resume` to admit builds)";
        return kExitTemporary;
    }
    if (pause.error() != ENOENT) {
        return fail_with("admission: read pause flag: " + ovl::sys::stdfs::io_error_text(pause.error()));
    }
    auto due = count_admission(cfg.state, cfg.maintenance_every, std::chrono::seconds(cfg.lock_timeout_seconds));
    if (!due) return fail_with(due.error().text);
    auto headroom = archive_headroom(cfg, *store);
    const ArchiveAdmissionConfig admission{cfg.root, cfg.min_free_bytes, cfg.max_backend_bytes};
    bool low = !headroom || !archive_shortfall(*headroom, admission, 0).empty();
    std::string waited;
    if (*due || low) {
        const std::string reason = low ? "low space" : "scheduled";
        if (low && !*due && !maintenance_interval_elapsed(cfg)) {
            logger_warn("low space; sweep skipped, last sweep is more recent than maintenance_min_interval_seconds",
                        {{"interval_s", std::to_string(cfg.maintenance_min_interval_seconds)}});
        } else {
            const auto asked = std::chrono::system_clock::now();
            log_info("automatic maintenance", {{"reason", reason}, {"where", "background"}});
            auto requested = request_maintenance(cfg.state);
            if (!requested) {
                logger_warn("automatic maintenance failed; admission continues on the space check",
                            {{"error", requested.error().to_string()}});
            } else if (low) {
                const auto bound = std::min(std::chrono::seconds(5), std::chrono::seconds(cfg.lock_timeout_seconds));
                log_info_number("admission waits for the background sweep (low space)", "bound_s", bound.count());
                if (wait_maintenance(cfg, asked, std::chrono::duration_cast<std::chrono::milliseconds>(bound))) {
                    const auto elapsed = std::chrono::system_clock::now() - asked;
                    waited = "background sweep finished after " +
                             ws::go_duration_text(std::chrono::duration_cast<std::chrono::milliseconds>(
                                 elapsed + std::chrono::microseconds(500)).count() * 1000000LL);
                } else {
                    waited = "background sweep not finished within " +
                             ws::go_duration_text(
                                 std::chrono::duration_cast<std::chrono::milliseconds>(bound).count() * 1000000LL) +
                             " (admission does not wait longer)";
                }
                log_info("admission waited for the background sweep", {{"result", waited}});
                headroom = archive_headroom(cfg, *store);
            }
        }
    }
    if (!headroom) {
        g_last_error = "admission refused: " + headroom.error().text;
        return kExitTemporary;
    }
    if (const std::string shortfall = archive_shortfall(*headroom, admission, 0); !shortfall.empty()) {
        g_last_error = "admission refused (space): " + shortfall + "; " +
                       admission_space_account(cfg, *store, *headroom);
        if (!waited.empty()) g_last_error += "; " + waited;
        log_error(kExitTemporary);
        g_audit_session.reset();
        g_recorded = true;
        return kExitTemporary;
    }
    auto active = ArchiveTransient::create(Layout{cfg.root, cfg.state, cfg.projects, cfg.socket}, *store, "build",
                                           std::chrono::seconds(cfg.lock_timeout_seconds));
    if (!active) return fail_with("acquire build lease: " + active.error().to_string());
    auto target_pin = lock_verified(join_path(lease_dir, commit->second + ".lease"), LockMode::Shared,
                                    std::chrono::seconds(cfg.lock_timeout_seconds), "lease " + commit->second);
    if (!target_pin) return fail_with("pin \"" + commit->second + "\": " + target_pin.error().to_string());
    auto maint = lock_maintenance_shared(Layout{cfg.root, cfg.state, cfg.projects, cfg.socket},
                                         std::chrono::seconds(cfg.lock_timeout_seconds));
    if (!maint) return fail_with(maint.error().to_string());
    auto resolved = resolve_build(*store, commit->second, generation, cfg.checkpoint_depth);
    if (!resolved) return fail_with(resolved.error().text);
    if (resolved->compact) {
        maint->reset();
        auto checkpoint = checkpoint_snapshot(Layout{cfg.root, cfg.state, cfg.projects, cfg.socket}, *store, admission,
                                              *headroom, cfg.view, resolved->parent,
                                              std::chrono::seconds(cfg.lock_timeout_seconds));
        if (!checkpoint) return fail_with(checkpoint.error().text);
        if (checkpoint->compacted) {
            log_info_compacted(resolved->parent, checkpoint->layers, checkpoint->name, checkpoint->bytes_bound);
        }
        maint = lock_maintenance_shared(Layout{cfg.root, cfg.state, cfg.projects, cfg.socket},
                                         std::chrono::seconds(cfg.lock_timeout_seconds));
        if (!maint) return fail_with(maint.error().to_string());
        resolved = resolve_build(*store, commit->second, generation, cfg.checkpoint_depth);
        if (!resolved) return fail_with(resolved.error().text);
        if (resolved->compact) return fail_with("checkpoint of \"" + resolved->parent + "\" vanished before prepare");
    }
    // Track before Prepare: the store can complete its transaction after this
    // request has failed, and the transient must then remove that active key.
    active->track(active->id());
    auto mounts = store->prepare(active->id(), resolved->physical);
    maint->reset();
    if (!mounts) return fail_with("prepare build from \"" + resolved->parent + "\" (layer \"" + resolved->physical + "\"): " + mounts.error().text);
    log_info("preparing build", std::vector<std::pair<std::string, std::string>>{
                                    std::pair<std::string, std::string>{"build", active->id()},
                                    std::pair<std::string, std::string>{"parent", resolved->parent},
                                    std::pair<std::string, std::string>{"layer", resolved->physical}});
    log_info("build prepared", std::vector<std::pair<std::string, std::string>>{
                                    std::pair<std::string, std::string>{"build", active->id()},
                                    std::pair<std::string, std::string>{"parent", resolved->parent},
                                    std::pair<std::string, std::string>{"layer", resolved->physical},
                                    std::pair<std::string, std::string>{"commit", commit->second}});
    WS_KILL_POINT("vfolder-prepared");
    auto forked = run_fork_mounts(*mounts);
    const std::string isolation_json = run_isolation_json(cfg);
    // Cancelled before the command started: Go's exec refuses a done context.
    const bool cancelled_before = g_run_cancelled != 0;
    int status = forked && !cancelled_before
                     ? run_mount_worker(cfg.view, *forked, flags.positional, isolation_json, active->lease_fd(),
                                        &g_run_child)
                     : 1;
    g_run_child = -1;
    restore_workdirs(*mounts);
    WS_KILL_POINT("vfolder-ran");
    if (!forked) return fail_with(forked.error().text);
    if (g_run_cancelled != 0) {
        const std::string build_exit = cancelled_before ? "context canceled" : "signal: killed";
        g_last_error = "build cancelled (its request was stopped): " + build_exit;
        log_info("build cancelled", {{"build", active->id()}, {"build_exit", build_exit}});
        return kExitFailure;
    }
    if (status != 0) {
        // mount-worker has already reported a terminating command as Go's
        // exec.ExitError. Run itself receives its normalized exit code.
        const int code = status >= 128 ? kExitFailure : status;
        const std::string exit = "exit status " + std::to_string(code);
        g_last_error = "build command: " + exit;
        write_fd(STDERR_FILENO, slog_text_line("build command failed",
                                               {{"component", std::string(kProgramName)}, {"op", g_op},
                                                {"request", g_request_id}, {"invocation", g_invocation},
                                                {"pid", std::to_string(sysx::get_pid())}, {"build", active->id()},
                                                {"error", exit}}, "WARN"));
        if (g_log_cfg != nullptr && !g_log_cfg->log_file.empty() && g_audit_session) {
            g_audit_session->record(Level::Warn, "build command failed",
                                    {Attr::str("build", active->id()), Attr::str("error", exit)});
        }
        log_error(code);
        g_audit_session.reset();
        g_recorded = true;
        return code;
    }
    maint = lock_maintenance_shared(Layout{cfg.root, cfg.state, cfg.projects, cfg.socket},
                                     std::chrono::seconds(cfg.lock_timeout_seconds));
    if (!maint) return fail_with(maint.error().to_string());
    if (auto committed = store->commit(commit->second, active->id()); !committed) {
        return fail_with("commit snapshot \"" + commit->second + "\": " + committed.error().text);
    }
    active->forget(active->id());
    WS_KILL_POINT("vfolder-committed");
    log_info("snapshot committed", std::vector<std::pair<std::string, std::string>>{
                                     std::pair<std::string, std::string>{"build", active->id()},
                                     std::pair<std::string, std::string>{"snapshot", commit->second},
                                     std::pair<std::string, std::string>{"parent", resolved->parent}});
    return 0;
}

// The sweep body receives dispatch_main's parsed flags and loaded config.
int cmd_pin(const EngineConfig &cfg, const std::vector<std::string> &args) {
    const RequestFlagSet flags = parse_flags(args, {"config"}, {});
    // request_main parsed pin's flags before setupLogging, as Go does.
    // flag.Parse consumes the first -- before dispatch gives pin its positionals.
    if (flags.positional.size() < 3 || flags.positional[1] != "--") {
        g_last_error = "pin requires NAME -- command [args...]";
        return kExitUsage;
    }
    const std::string &name = flags.positional[0];
    static const std::regex snapshot_name("^[A-Za-z0-9][A-Za-z0-9._-]{0,200}$");
    static const std::regex managed_name("^(build|ckpt|arch|rest)-[0-9a-f]{32}");
    if (!std::regex_match(name, snapshot_name) || std::regex_search(name, managed_name)) {
        g_last_error = "snapshot name \"" + clip_client(name) +
                       "\" must match ^[A-Za-z0-9][A-Za-z0-9._-]{0,200}$ and must not use a managed "
                       "prefix (build-, ckpt-, arch-, rest-)";
        return kExitUsage;
    }
    struct sigaction action {};
    struct sigaction old_term {};
    struct sigaction old_int {};
    action.sa_handler = pin_cancel;
    ::sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    if (::sigaction(SIGTERM, &action, &old_term) < 0 || ::sigaction(SIGINT, &action, &old_int) < 0) {
        g_last_error = "sigaction: " + std::string(std::strerror(errno));
        return kExitFailure;
    }
    g_pin_cancelled = 0;
    const auto restore_signals = [&] {
        (void)::sigaction(SIGTERM, &old_term, nullptr);
        (void)::sigaction(SIGINT, &old_int, nullptr);
    };
    const std::string lease_dir = join_path(cfg.state, "leases");
    if (auto made = mkdir_all_0700(lease_dir); !made) {
        restore_signals();
        g_last_error = "mkdir " + lease_dir + ": " + made.error().to_string();
        return kExitFailure;
    }
    const std::string lease = join_path(lease_dir, name + ".lease");
    log_info("pinned", name);
    auto held = lock_verified(lease, LockMode::Shared, std::chrono::seconds{cfg.lock_timeout_seconds}, "lease " + name);
    if (g_pin_cancelled != 0) {
        restore_signals();
        g_last_error = "context canceled";
        return kExitFailure;
    }
    if (!held) {
        restore_signals();
        g_last_error = held.error().to_string();
        return held.error().errno_value == ETIMEDOUT ? 75 : kExitFailure;
    }
    std::vector<std::string> command(flags.positional.begin() + 2, flags.positional.end());
    if (g_pin_cancelled != 0) {
        restore_signals();
        g_last_error = "context canceled";
        return kExitFailure;
    }
    auto child = sysx::spawn_inherited_session(command[0], {command.begin() + 1, command.end()});
    if (!child) {
        restore_signals();
        std::string reason = std::strerror(child.error());
        std::transform(reason.begin(), reason.end(), reason.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        g_last_error = "fork/exec " + command[0] + ": " + reason;
        return kExitFailure;
    }
    g_pin_child = static_cast<sig_atomic_t>(*child);
    int status = 0;
    bool killed_after_delay = false;
    std::optional<std::chrono::steady_clock::time_point> cancel_at;
    for (;;) {
        const pid_t waited = ::waitpid(*child, &status, WNOHANG);
        if (waited == *child || (waited < 0 && errno != EINTR)) {
            break;
        }
        if (g_pin_cancelled != 0) {
            const auto now = std::chrono::steady_clock::now();
            if (!cancel_at.has_value()) {
                cancel_at = now;
            } else if (now - *cancel_at >= std::chrono::seconds{cfg.cleanup_timeout_seconds}) {
                (void)::kill(*child, SIGKILL);
                killed_after_delay = true;
            }
        }
        const timespec pause{0, 10'000'000};
        (void)::nanosleep(&pause, nullptr);
    }
    g_pin_child = -1;
    restore_signals();
    if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        if (g_pin_cancelled != 0) {
            g_last_error = "exit status " + std::to_string(WEXITSTATUS(status));
        }
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        const int signal = WTERMSIG(status);
        const char *name = signal == SIGKILL ? "killed" : signal == SIGTERM ? "terminated" : ::strsignal(signal);
        g_last_error = "signal: " + std::string(name);
        return kExitFailure;
    }
    if (g_pin_cancelled != 0 || killed_after_delay) {
        g_last_error = "context canceled";
        return kExitFailure;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : kExitFailure;
}

int cmd_sweep(const EngineConfig &cfg, const RequestFlagSet &flags) {
    const bool apply = flags.bools.count("apply") != 0 && flags.bools.at("apply");
    const bool everything = flags.bools.count("everything") != 0 && flags.bools.at("everything");
    ws::ControlSweepRun run = ws::control_sweep_run(cfg, flags.positional, apply, everything);
    write_fd(STDOUT_FILENO, run.stdout_text);
    return run.code;
}

std::string remove_usage() {
    return "Usage of remove:\n  -apply\n    \tperform removals; without it only the plan is printed\n"
           "  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n";
}

int remove_usage_error(std::string_view message) {
    write_fd(STDERR_FILENO, std::string(message) + "\n" + remove_usage());
    write_fd(STDERR_FILENO, slog_text_line(message,
                                           {{"component", std::string(kProgramName)}, {"exit", "2"}}));
    return kExitUsage;
}

bool snapshot_name_ok(const std::string &name) {
    static const std::regex snapshot_name("^[A-Za-z0-9][A-Za-z0-9._-]{0,200}$");
    static const std::regex managed_name("^(build|ckpt|arch|rest)-[0-9a-f]{32}");
    return std::regex_match(name, snapshot_name) && !std::regex_search(name, managed_name);
}

bool maintenance_interval_elapsed(const EngineConfig &cfg) {
    struct stat stamp {};
    const std::string path = join_path(cfg.state, "maintenance.stamp");
    if (::stat(path.c_str(), &stamp) != 0) return true;
    const auto modified = std::chrono::system_clock::from_time_t(stamp.st_mtim.tv_sec) +
                          std::chrono::nanoseconds(stamp.st_mtim.tv_nsec);
    return std::chrono::system_clock::now() - modified >=
           std::chrono::seconds(cfg.maintenance_min_interval_seconds);
}

bool wait_maintenance(const EngineConfig &cfg, std::chrono::system_clock::time_point asked,
                      std::chrono::milliseconds bound) {
    const auto deadline = std::chrono::system_clock::now() + bound;
    const std::string path = join_path(cfg.state, "maintenance.ran");
    for (;;) {
        struct stat ran {};
        if (::stat(path.c_str(), &ran) == 0) {
            const auto modified = std::chrono::system_clock::from_time_t(ran.st_mtim.tv_sec) +
                                  std::chrono::nanoseconds(ran.st_mtim.tv_nsec);
            if (modified >= asked) return true;
        }
        if (std::chrono::system_clock::now() > deadline) return false;
        ::usleep(20 * 1000);
    }
}

std::string admission_space_account(const EngineConfig &cfg, SnapshotStore &store, const ArchiveHeadroom &headroom) {
    auto usage = backend_usage(store);
    if (!usage) return "snapshot store usage unknown: " + usage.error().text;
    std::string account = "snapshot store holds " + std::to_string(*usage) + " bytes";
    if (headroom.quota_checked && headroom.quota_used > *usage) {
        account += ", " + std::to_string(headroom.quota_used - *usage) +
                   " bytes of the user quota are used outside the store and no sweep can reclaim them";
    }
    struct stat stamp {};
    if (::stat(join_path(cfg.state, "maintenance.stamp").c_str(), &stamp) == 0) {
        const auto modified = std::chrono::system_clock::from_time_t(stamp.st_mtim.tv_sec) +
                              std::chrono::nanoseconds(stamp.st_mtim.tv_nsec);
        const auto elapsed = std::chrono::system_clock::now() - modified;
        account += ", last sweep " + ws::go_duration_text(std::chrono::duration_cast<std::chrono::milliseconds>(
            elapsed + std::chrono::milliseconds(500)).count() * 1000000LL) +
                   " ago (maintenance_min_interval_seconds=" +
                   std::to_string(cfg.maintenance_min_interval_seconds) + ")";
    }
    return account;
}

std::expected<ArchiveHeadroom, IoError> archive_headroom(const EngineConfig &cfg, SnapshotStore &store) {
    struct statfs fs {};
    ArchiveHeadroom out;
    if (::statfs(cfg.root.c_str(), &fs) != 0) {
        return std::unexpected(IoError{errno, "space check: statfs " + cfg.root + ": " + go_errno_text(errno)});
    }
    out.fs_avail = static_cast<uint64_t>(fs.f_bavail) * static_cast<uint64_t>(fs.f_bsize);
    const QuotaSettings quota{cfg.user_quota, cfg.quota_bytes};
    const QuotaObservation observation = measure_quota(quota, cfg.root, out.fs_avail, QuotaReads::on_this_host());
    if (!observation.error.empty()) {
        return std::unexpected(IoError{observation.refusal ? 0 : EIO, observation.error});
    }
    out.quota_checked = observation.checked;
    out.quota_limit = observation.limit;
    out.quota_used = observation.used;
    if (cfg.max_backend_bytes != 0) {
        auto usage = backend_usage(store);
        if (!usage) {
            return std::unexpected(IoError{usage.error().errno_value,
                                           "space check: backend usage: " + usage.error().text});
        }
        out.backend_bytes = *usage;
        out.backend_known = true;
    }
    return out;
}

int archive_restore_error(const IoError &error) {
    g_last_error = error.text.empty() ? error.to_string() : error.text;
    if (error.errno_value == EINVAL) {
        return kExitUsage;
    }
    if (g_last_error.find("refused (space):") != std::string::npos || error.errno_value == ETIMEDOUT) {
        return 75;
    }
    if (g_last_error.find(": tar: exit status ") != std::string::npos && error.errno_value > 0) {
        return error.errno_value;
    }
    return kExitFailure;
}

int cmd_archive(const EngineConfig &cfg, const RequestFlagSet &flags) {
    if (flags.positional.size() != 1) {
        g_last_error = "archive requires -o FILE and one snapshot name";
        return kExitUsage;
    }
    const auto output = flags.values.find("o");
    const std::string output_path = output == flags.values.end() ? "" : output->second;
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        return fail_with(store.error().text);
    }
    const ArchiveAdmissionConfig admission{cfg.root, cfg.min_free_bytes, cfg.max_backend_bytes};
    auto headroom = archive_headroom(cfg, *store);
    if (!headroom) return archive_restore_error(headroom.error());
    auto archived = archive_snapshot(Layout{cfg.root, cfg.state, cfg.projects, cfg.socket}, *store, admission,
                                     *headroom, flags.positional[0], output_path,
                                     std::chrono::seconds{cfg.lock_timeout_seconds});
    if (!archived) {
        return archive_restore_error(archived.error());
    }
    log_info("archived", {{"snapshot", flags.positional[0]}, {"layer", archived->layer},
                          {"output", archived->output}, {"sha256", archived->sha256}});
    write_fd(STDOUT_FILENO, archived->sha256 + "  " + archived->output + "\n");
    return 0;
}

int cmd_restore(const EngineConfig &cfg, const RequestFlagSet &flags) {
    if (flags.positional.size() != 1) {
        g_last_error = "restore requires -i FILE and one snapshot name";
        return kExitUsage;
    }
    const bool set_head = flags.bools.count("head") != 0 && flags.bools.at("head");
    const std::string expect = flags.values.count("expect") != 0 ? flags.values.at("expect") : "";
    if (!snapshot_name_ok(flags.positional[0])) {
        g_last_error = "snapshot name \"" + clip_client(flags.positional[0]) +
                       "\" must match ^[A-Za-z0-9][A-Za-z0-9._-]{0,200}$ and must not use a managed "
                       "prefix (build-, ckpt-, arch-, rest-)";
        return kExitUsage;
    }
    if (!expect.empty() && !set_head) {
        g_last_error = "-expect requires -head";
        return kExitUsage;
    }
    const auto input = flags.values.find("i");
    const std::string input_path = input == flags.values.end() ? "" : input->second;
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        return fail_with(store.error().text);
    }
    const ArchiveAdmissionConfig admission{cfg.root, cfg.min_free_bytes, cfg.max_backend_bytes};
    if (input_path.empty() || input_path.front() != '/') {
        return archive_restore_error(IoError{EINVAL, "restore requires an absolute -i path"});
    }
    struct stat input_info {};
    if (::stat(input_path.c_str(), &input_info) != 0) {
        return archive_restore_error(IoError{errno, "restore: stat " + input_path + ": " + go_errno_text(errno)});
    }
    auto headroom = archive_headroom(cfg, *store);
    if (!headroom) return archive_restore_error(headroom.error());
    auto restored = restore_snapshot(Layout{cfg.root, cfg.state, cfg.projects, cfg.socket}, *store, admission,
                                     *headroom, flags.positional[0], input_path, set_head, expect,
                                     std::chrono::seconds{cfg.lock_timeout_seconds});
    if (!restored) {
        // Go logs the committed snapshot before publishHead. A failed CAS keeps
        // that snapshot, so its INFO record precedes the request's ERROR.
        if (restored.error().text.find(" kept but not published: ") != std::string::npos) {
            log_info("restored", {{"snapshot", flags.positional[0]}, {"input", input_path}});
        }
        return archive_restore_error(restored.error());
    }
    log_info("restored", {{"snapshot", flags.positional[0]}, {"input", input_path}});
    if (set_head) log_info("published", {{"snapshot", flags.positional[0]}, {"previous", expect}});
    write_fd(STDOUT_FILENO, flags.positional[0] + "\n");
    return 0;
}

int cmd_remove(const EngineConfig &cfg, const RequestFlagSet &flags) {
    if (flags.positional.size() != 1) {
        g_last_error = "remove requires exactly one snapshot name";
        return kExitUsage;
    }
    const bool apply = flags.bools.count("apply") != 0 && flags.bools.at("apply");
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
    const std::string invocation = g_invocation;
    write_fd(STDERR_FILENO, slog_text_line("snapshot removed",
                                           {{"component", std::string(kProgramName)}, {"op", "remove"},
                                            {"request", g_request_id}, {"invocation", invocation},
                                            {"pid", std::to_string(sysx::get_pid())}, {"snapshot", removed->name},
                                            {"parent", removed->parent}},
                                           "INFO"));
    if (g_audit_session) {
        g_audit_session->record(Level::Info, "snapshot removed",
                                {Attr::str("snapshot", removed->name), Attr::str("parent", removed->parent)});
    }
    write_fd(STDOUT_FILENO, "removed " + snapshot + "\n");
    if (auto cleaned = gc_cleanup_backend(remove_cfg); !cleaned) {
        return fail_with(cleaned.error().to_string());
    }
    return 0;
}

std::string io_error_text(const IoError &error) {
    return error.text.empty() ? error.to_string() : error.text;
}

std::string tail_text(const std::string &text, std::size_t n) {
    return text.size() > n ? text.substr(text.size() - n) : text;
}

std::string exit_error_text(int status) {
    if (WIFEXITED(status)) return "exit status " + std::to_string(WEXITSTATUS(status));
    if (WIFSIGNALED(status)) {
        std::string name = ::strsignal(WTERMSIG(status));
        for (char &c : name) c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
        return "signal: " + name;
    }
    return "exit status 1";
}

// Go gitText (git_source.go:369-372): sessionCommand("git", -C DIR ARGS).Output().
std::expected<std::string, std::string> git_text_go(const std::string &dir, const std::vector<std::string> &args) {
    std::vector<std::string> full{"-C", dir};
    full.insert(full.end(), args.begin(), args.end());
    GitCaptured ran = git_capture(full);
    if (ran.code != 0) {
        if (ran.code > 0) return std::unexpected("exit status " + std::to_string(ran.code));
        return std::unexpected("signal: killed");
    }
    return trim_space(ran.out);
}

struct RestoreFailure {
    bool busy = false;
    std::string text;
};

std::expected<void, RestoreFailure> restore_project_body(const EngineConfig &cfg, const std::string &name) {
    ProjectConfig pcfg = project_config_of(cfg);
    pcfg.lock_timeout = std::chrono::seconds{cfg.lock_timeout_seconds};
    pcfg.readonly_plugin_timeout_seconds = cfg.readonly_plugin_timeout_seconds;
    auto lock = acquire_project_up_lock(pcfg.layout, name, "restoring");
    if (!lock) {
        if (lock.error().errno_value == EAGAIN) {
            return std::unexpected(RestoreFailure{true, {}});
        }
        return std::unexpected(RestoreFailure{false, io_error_text(lock.error())});
    }
    auto loaded = load_project(pcfg, name);
    if (!loaded) {
        return std::unexpected(RestoreFailure{false, io_error_text(loaded.error())});
    }
    const ProjectRecord &project = *loaded;
    if (project.down) return {};
    if (auto prepared = prepare_project_path(project.file.path); !prepared) {
        return std::unexpected(RestoreFailure{false, io_error_text(prepared.error())});
    }
    if (!project.kind.empty() && project.kind != "git" && project.kind != "overlay") {
        return std::unexpected(RestoreFailure{
            false, "project " + name + ": its record names kind " + go_quote(clip_client(project.kind)) +
                       ", and this release knows \"git\" and \"overlay\""});
    }
    if (project.kind == "overlay") {
        auto store = SnapshotStore::open_shared(pcfg.layout.root);
        if (!store) {
            return std::unexpected(RestoreFailure{
                false, "open snapshot store " + pcfg.layout.root + ": " + store.error().text});
        }
        OverlayConfig overlay;
        overlay.layout = pcfg.layout;
        overlay.project_paths = pcfg.project_paths;
        overlay.lock_timeout = pcfg.lock_timeout;
        OverlayProject base;
        base.name = project.name;
        base.epoch = project.epoch;
        base.owner = project.owner;
        base.kind = project.kind;
        base.down = project.down;
        base.file = project.file_text;
        base.path = project.file.path;
        const OverlaySeedFn seed = fill_overlay_seed(*store, overlay);
        if (auto reseeded = overlay_reseed(overlay, base, seed); !reseeded) {
            return std::unexpected(RestoreFailure{false, io_error_text(reseeded.error())});
        }
        return {};
    }
    auto missing = missing_runtime(pcfg, project);
    if (!missing) {
        return std::unexpected(RestoreFailure{false, io_error_text(missing.error())});
    }
    if (!missing->generation_missing) return {};
    auto current = git_text_go(project.repo, {"rev-parse", "--verify", std::string(kPublishedRef)});
    if (!current) {
        return std::unexpected(RestoreFailure{false, "read the published line: " + current.error()});
    }
    const std::string snapshot = project.name + "." + std::to_string(project.epoch) + ".git-" + *current;
    const std::string lease_dir = join_path(pcfg.layout.state, "leases");
    if (auto made = mkdir_all_0700(lease_dir); !made) {
        return std::unexpected(RestoreFailure{false, io_error_text(made.error())});
    }
    auto lease = lock_verified(join_path(lease_dir, snapshot + ".lease"), LockMode::Shared, pcfg.lock_timeout,
                               "lease " + snapshot);
    if (!lease) {
        return std::unexpected(RestoreFailure{false, lease.error().to_string()});
    }
    auto prepared = prepare_source_snapshot_command(pcfg, project, project.epoch, *current);
    if (!prepared) {
        return std::unexpected(RestoreFailure{false, io_error_text(prepared.error())});
    }
    if (prepared->noop) return {};
    if (g_restore_cancelled != 0) {
        // Go's Cmd.Start checks ctx before starting (os/exec exec.go:713-719):
        // a restore already stopped refuses the seed with context.Canceled.
        return std::unexpected(RestoreFailure{false, "context canceled"});
    }
    // A signal between the spawn and g_restore_child's assignment found no pid
    // to kill and the seed outlived the stop. Hold SIGTERM/SIGINT across the
    // spawn and the assignment so the handler sees the pid and kills it.
    sigset_t restore_block {};
    sigset_t restore_old {};
    ::sigemptyset(&restore_block);
    ::sigaddset(&restore_block, SIGTERM);
    ::sigaddset(&restore_block, SIGINT);
    const bool masked = ::sigprocmask(SIG_BLOCK, &restore_block, &restore_old) == 0;
    auto spawned = sysx::spawn_piped_session(prepared->program, prepared->args, prepared->env, prepared->dir, true);
    ovl::sys::Spawned child;
    if (spawned) {
        child = std::move(*spawned);
        child.stdin_write.reset();
        g_restore_child = child.pid;
    }
    if (masked) (void)::sigprocmask(SIG_SETMASK, &restore_old, nullptr);
    if (!spawned) {
        return std::unexpected(RestoreFailure{
            false, "fork/exec " + prepared->program + ": " + go_errno_text(spawned.error())});
    }
    if (g_restore_cancelled != 0) {
        // The signal was deferred by the mask (delivered on unblock) or ran on
        // another thread while g_restore_child was still -1.
        (void)::kill(child.pid, SIGKILL);
    }
    const int out_fd = child.stdout_read.as_raw_fd();
    std::string output;
    bool reaped = false;
    bool eof = false;
    int status = 0;
    int wait_error = 0;
    bool wait_delay_expired = false;
    std::chrono::steady_clock::time_point exit_deadline{};
    for (;;) {
        if (!eof) {
            struct pollfd pfd {out_fd, POLLIN | POLLHUP, 0};
            const int polled = ::poll(&pfd, 1, 10);
            if (polled > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
                char bytes[4096];
                const ssize_t n = ::read(out_fd, bytes, sizeof bytes);
                if (n > 0) output.append(bytes, static_cast<std::size_t>(n));
                else if (n == 0) eof = true;
                else if (errno != EINTR && errno != EAGAIN) eof = true;
            }
        } else {
            ::usleep(10000);
        }
        if (!reaped) {
            int ws = 0;
            const pid_t waited = ::waitpid(child.pid, &ws, WNOHANG);
            if (waited == child.pid) {
                reaped = true;
                status = ws;
            } else if (waited < 0 && errno != EINTR) {
                reaped = true;
                wait_error = errno;
            }
        }
        if (reaped && !eof) {
            const auto now = std::chrono::steady_clock::now();
            if (exit_deadline.time_since_epoch().count() == 0) {
                exit_deadline = now + std::chrono::seconds(1);
            } else if (now >= exit_deadline) {
                wait_delay_expired = true;
                break;
            }
        }
        if (reaped && eof) break;
    }
    g_restore_child = -1;
    const std::string at = current->substr(0, std::min<std::size_t>(12, current->size()));
    if (g_restore_cancelled != 0) {
        return std::unexpected(RestoreFailure{
            false, "the source checkout of " + name + " at " + at + " was stopped (context canceled): " +
                       tail_text(trim_space(output), 400)});
    }
    if (wait_error != 0) {
        return std::unexpected(RestoreFailure{
            false, "the source checkout of " + name + " at " + at + " failed (wait: " + go_errno_text(wait_error) +
                       "): " + tail_text(trim_space(output), 400)});
    }
    if (wait_delay_expired && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        // Go's Cmd.Wait (os/exec awaitGoroutines): the process exited 0 but a
        // descendant still held the I/O pipe open after WaitDelay=1s, so Wait
        // returns exec.ErrWaitDelay instead of nil.
        return std::unexpected(RestoreFailure{
            false, "the source checkout of " + name + " at " + at +
                       " failed (exec: WaitDelay expired before I/O complete): " +
                       tail_text(trim_space(output), 400)});
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return {};
    return std::unexpected(RestoreFailure{
        false, "the source checkout of " + name + " at " + at + " failed (" + exit_error_text(status) + "): " +
                   tail_text(trim_space(output), 400)});
}

int cmd_restore_runtime(const EngineConfig &cfg, const std::string &project) {
    struct sigaction action {};
    action.sa_handler = restore_cancel;
    ::sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    struct sigaction old_term {};
    struct sigaction old_int {};
    (void)::sigaction(SIGTERM, &action, &old_term);
    (void)::sigaction(SIGINT, &action, &old_int);
    g_restore_cancelled = 0;
    g_restore_child = -1;
    auto result = restore_project_body(cfg, project);
    (void)::sigaction(SIGTERM, &old_term, nullptr);
    (void)::sigaction(SIGINT, &old_int, nullptr);
    if (result) return 0;
    if (result.error().busy) {
        write_fd(STDOUT_FILENO, "restore-runtime: the project's up lock is held\n");
        return kExitTemporary;
    }
    std::string line = result.error().text;
    for (char &c : line) {
        if (c == '\n') c = ' ';
    }
    write_fd(STDOUT_FILENO, line + "\n");
    return kExitFailure;
}

} // namespace

std::string run_isolation_json(const EngineConfig &cfg) { return run_isolation_json_impl(cfg); }

void command_failure(std::string_view message, int) { g_last_error = message; }

void command_record(std::string_view message, const std::vector<Attr> &attrs) {
    command_record("INFO", message, attrs);
}

void command_record(std::string_view level, std::string_view message, const std::vector<Attr> &attrs) {
    std::vector<std::pair<std::string, std::string>> fields;
    fields.reserve(attrs.size());
    for (const Attr &attr : attrs) {
        if (attr.kind == Attr::Kind::Int) {
            fields.emplace_back(attr.key, std::to_string(attr.i));
        } else if (attr.kind == Attr::Kind::Time) {
            fields.emplace_back(attr.key, rfc3339_millis_at(attr.i, attr.nanos, attr.offset));
        } else {
            fields.emplace_back(attr.key, attr.text);
        }
    }
    log_info(message, fields, level);
}

// The one dispatch for direct invocations and control-server request children.
// Both enter with Go's COMMAND [ARGS...] shape; no private marker changes what
// a command's FlagSet sees.
int dispatch_main(int argc, char **argv) {
    if (argc < 2) {
        write_fd(STDERR_FILENO, usage_text());
        return kExitUsage;
    }
    const std::string command = argv[1];
    std::vector<std::string> args;
    for (int i = 2; i < argc; ++i) {
        args.emplace_back(argv[i]);
    }
    if (command == "init") return run_init(args);
    if (command == "journal-points") return run_journal_points(args);
    const bool known_command = command == "status" || command == "ps" || command == "list" || command == "head" ||
                               command == "config" || command == "logs" || command == "explain" || command == "pin" ||
                               command == "folder" || command == "sweep" || command == "remove" || command == "archive" ||
                               command == "restore" || command == "run" || command == "restore-runtime" ||
                               command == "pause" || command == "resume" || command == "project" ||
                               command == "generation" || command == "check-state" || ws::request::handles(command);
    if (!known_command) {
        const std::string error = "unknown command \"" + command + "\"";
        write_fd(STDERR_FILENO, usage_text());
        write_fd(STDERR_FILENO, slog_text_line(error,
                                               {{"component", std::string(kProgramName)},
                                                {"exit", std::to_string(kExitUsage)}}));
        return kExitUsage;
    }
    // main.go's flagBefore runs before FlagSet.Parse: every client command
    // therefore routes without letting this service reject a client-only flag.
    const auto config_before = [&] {
        for (const std::string &arg : args) {
            if (arg == "--") break;
            const std::size_t bare_at = arg.find_first_not_of('-');
            const std::string_view bare = bare_at == std::string::npos ? std::string_view{} : std::string_view(arg).substr(bare_at);
            if (bare_at != 0 && (bare == "config" || bare.starts_with("config="))) return true;
        }
        return false;
    };
    const bool client_command = command == "up" || command == "down" || command == "ps" || command == "config" ||
                                command == "logs" || command == "explain" || command == "project" || command == "status" ||
                                command == "list" || command == "head" || command == "sweep" || command == "folder";
    if (client_command && sysx::get_env(kConfigEnv).empty() && !config_before()) {
        if (command == "ps" || command == "down" || command == "logs") {
            control::Call request;
            request.program = control::Program::Workspaced;
            request.argv.push_back(command);
            request.argv.insert(request.argv.end(), args.begin(), args.end());
            const control::Outcome outcome = control::call(request);
            if (outcome.usage) {
                write_fd(STDERR_FILENO, outcome.error + "\n");
                return kExitUsage;
            }
            if (!outcome.replied) {
                g_last_error = outcome.error;
                log_failure(command, g_last_error, kExitFailure);
                return kExitFailure;
            }
            return outcome.exit_code;
        }
        const std::string error = command + " is the workspace program's command: run `workspace " + command +
                                  "` as yourself, or set the service's config (workspaced " + command +
                                  " -config FILE) to run it here as the service user";
        write_fd(STDERR_FILENO, slog_text(error, {{"exit", std::to_string(kExitUsage)}}));
        return kExitUsage;
    }
    // main.go parses every command's flag set before loadConfig and
    // setupLogging. A flag refusal therefore prints no request banner.
    RequestFlagSet early_flags;
    std::string early_usage;
    if (command == "remove") {
        early_flags = parse_flags(args, {"apply", "config"}, {"apply"});
        early_usage = remove_usage();
    } else if (command == "sweep") {
        early_flags = parse_flags(args, {"config", "apply", "everything"}, {"apply", "everything"});
        early_usage = "Usage of sweep:\n  -apply\n    \tperform removals; without it only the plan is printed\n"
                      "  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n"
                      "  -everything\n    \tallow a sweep with no roots at all\n";
    } else if (command == "config") {
        early_flags = parse_flags(args, {"config", "project"}, {});
        early_usage = flag_usage("config");
    } else if (command == "logs") {
        early_flags = parse_flags(args, {"config", "full-argv", "project"}, {"full-argv"});
        early_usage = flag_usage("logs");
    } else if (command == "status") {
        early_flags = parse_flags(args, {"config", "json"}, {"json"});
        early_usage = flag_usage("status");
    } else if (command == "list") {
        early_flags = parse_flags(args, {"config", "usage"}, {"usage"});
        early_usage = flag_usage("list");
    } else if (command == "explain") {
        early_flags = parse_flags(args, {"config", "full-argv"}, {"full-argv"});
        early_usage = flag_usage("explain");
    } else if (command == "head" || command == "ps") {
        early_flags = parse_flags(args, {"config"}, {});
        early_usage = flag_usage(command);
    } else if (command == "folder") {
        early_flags = parse_flags(args, {"config", "op", "project", "id", "base", "json", "objects-fd", "pid", "label"}, {"json"});
        early_usage = flag_usage("folder");
    } else if (command == "archive") {
        early_flags = parse_flags(args, {"config", "o"}, {});
        early_usage = flag_usage("archive");
    } else if (command == "restore") {
        early_flags = parse_flags(args, {"config", "i", "expect", "head"}, {"head"});
        early_usage = flag_usage("restore");
    } else if (command == "run") {
        early_flags = parse_flags(args, {"config", "generation", "commit", "protect"}, {});
        early_usage = flag_usage("run");
    } else if (command == "restore-runtime") {
        early_flags = parse_flags(args, {"config", "project"}, {});
        early_usage = flag_usage("restore-runtime");
    } else if (command == "pause") {
        early_flags = parse_flags(args, {"config", "reason"}, {});
        early_usage = flag_usage("pause");
    } else if (command == "resume" || command == "check-state") {
        early_flags = parse_flags(args, {"config"}, {});
        early_usage = flag_usage(command);
    } else if (command == "project" || command == "generation") {
        early_flags = parse_flags(args, {"config", "project"}, {});
        early_usage = flag_usage(command);
    } else if (ws::request::handles(command)) {
        goflag::FlagSet flags(command, goflag::ErrorHandling::ContinueOnError);
        flags.String("config", "", "pipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)");
        if (command == "up") {
            flags.Int("file-fd", -1, "descriptor carrying the project file (required)");
            flags.String("kind", "", "kind of base: git (default) or overlay");
            flags.Int("tar-fd", -1, "descriptor carrying a tar of the base's directory (up -kind overlay)");
            flags.Int64("tar-bytes", 0, "the tar's byte count, as the client declares it (up -kind overlay)");
            flags.String("tar-sha256", "", "the tar's sha256, as the client declares it (up -kind overlay)");
            flags.Int("objects-fd", -1, "descriptor carrying a pack with the first published commit of a new project");
            flags.String("tip", "", "the first published commit of a new project");
            flags.Int("modules-fd", -1, "descriptor carrying a tar of packs of the submodule commits of the published tip");
        } else {
            flags.String("project", "", "project name");
            flags.Bool("purge", false, "also delete the canonical repository and the stored file (operator only)");
        }
        const bool parsed = flags.Parse(args);
        early_usage = flags.PrintDefaults();
        early_flags.values["config"] = flags.StringValue("config");
        early_flags.positional = flags.args();
        early_flags.help = flags.help();
        early_flags.error = flags.error();
        if (parsed) {
            early_flags.values["file-fd"] = std::to_string(flags.Int64Value("file-fd", -1));
            early_flags.values["kind"] = flags.StringValue("kind");
            early_flags.values["tar-fd"] = std::to_string(flags.Int64Value("tar-fd", -1));
            early_flags.values["tar-bytes"] = std::to_string(flags.Int64Value("tar-bytes"));
            early_flags.values["tar-sha256"] = flags.StringValue("tar-sha256");
            early_flags.values["objects-fd"] = std::to_string(flags.Int64Value("objects-fd", -1));
            early_flags.values["tip"] = flags.StringValue("tip");
            early_flags.values["modules-fd"] = std::to_string(flags.Int64Value("modules-fd", -1));
            early_flags.values["project"] = flags.StringValue("project");
            early_flags.bools["purge"] = flags.BoolValue("purge");
        }
    }
    if (command == "pin") {
        early_flags = parse_flags(args, {"config"}, {});
        early_usage = "Usage of pin:\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n";
    }
    if (!early_usage.empty() && early_flags.help) {
        write_fd(STDERR_FILENO, early_usage);
        return 0;
    }
    // folderCommand is selected before main.go builds the general FlagSet and
    // logging session. Its FlagSet and local admission refusals therefore show
    // folder usage with a bare component/exit record and never enter audit.
    if (command == "folder" && early_flags.error.empty()) {
        const auto pid = early_flags.values.find("pid");
        if (pid != early_flags.values.end()) {
            int parsed = 0;
            const auto result = std::from_chars(pid->second.data(), pid->second.data() + pid->second.size(), parsed);
            if (result.ec != std::errc{} || result.ptr != pid->second.data() + pid->second.size()) {
                early_flags.error = "invalid value " + go_quote(pid->second) + " for flag -pid: parse error";
            }
        }
    }
    if (command == "folder" && !early_flags.error.empty()) {
        write_fd(STDERR_FILENO, early_flags.error + "\n" + early_usage);
        write_fd(STDERR_FILENO, slog_text_line(early_flags.error,
                                               {{"component", std::string(kProgramName)},
                                                {"exit", std::to_string(kExitUsage)}}));
        return kExitUsage;
    }
    if (command == "folder" && early_flags.error.empty()) {
        const auto op = early_flags.values.find("op");
        const bool valid_op = op != early_flags.values.end() &&
            (op->second == "ls" || op->second == "status" || op->second == "lease" || op->second == "unlease" ||
             op->second == "create" || op->second == "release" || op->second == "rechain" || op->second == "undelete" ||
             (sysx::get_env("BUILD_SNAPSHOTTER_PEER_UID").empty() && (op->second == "recover" || op->second == "shadow" || op->second == "tick")));
        const bool id_required = op != early_flags.values.end() &&
            (op->second == "status" || op->second == "lease" || op->second == "unlease" || op->second == "undelete");
        std::string admission;
        if (!valid_op || (op->second != "undelete" && !early_flags.positional.empty())) {
            admission = "folder -op create|release|ls|rechain|status|undelete|recover|shadow|tick [-project P] [-id ID] [-base OID] [-objects-fd 3] [-json] [PATH... (undelete)]";
        } else if (id_required && (!early_flags.values.contains("id") || early_flags.values.at("id").empty())) {
            admission = "folder -op " + op->second + " needs -id";
        }
        if (!admission.empty()) {
            write_fd(STDERR_FILENO, slog_text_line(admission,
                                                   {{"component", std::string(kProgramName)},
                                                    {"exit", std::to_string(kExitUsage)}}));
            return kExitUsage;
        }
    }
    if (!early_usage.empty() && !early_flags.error.empty()) {
        if (command == "remove") {
            return remove_usage_error(early_flags.error);
        }
        write_fd(STDERR_FILENO, early_flags.error + "\n" + early_usage);
        write_fd(STDERR_FILENO, slog_text_line(early_flags.error,
                                               {{"component", std::string(kProgramName)},
                                                {"exit", std::to_string(kExitUsage)}}));
        return kExitUsage;
    }
    const RequestFlagSet &remove_flags = early_flags;
    // A file or document that does not load at all is the loader's failure; a
    // document validate refuses is the loader's record too, and the request
    // stops there (Go's runtime gate refuses it with the same sentence). No
    // banner and no second record: the loader wrote its own.
    const std::string config_path = early_flags.values.count("config") != 0
                                        ? early_flags.values.at("config")
                                        : sysx::get_env(kConfigEnv);
    // main.go's status plus readOnlyHelped commands load through
    // loadConfigBounded. The helper owns the filesystem operation; this
    // parent parses only its returned bytes and never reopens config_path.
    const bool bounded_config = command == "status" || command == "ps" || command == "list" ||
                                command == "head" || command == "config" || command == "logs" || command == "explain";
    std::expected<EngineConfig, std::string> cfg = std::unexpected("");
    if (bounded_config && !config_path.empty()) {
        auto data = fsread::read_config_bounded(config_path);
        if (!data) {
            // read_config_bounded is loadConfigBounded's fs-read boundary and
            // returns the loader's complete diagnostic, including its prefix.
            cfg = std::unexpected(data.error());
        } else {
            auto parsed = parse_control_config(config_path, *data);
            cfg = parsed ? std::expected<EngineConfig, std::string>(engine_config(*parsed))
                         : std::expected<EngineConfig, std::string>(std::unexpected(parsed.error()));
        }
    } else {
        cfg = load_config(config_path);
    }
    if (!cfg) {
        const std::string error = cfg.error();
        const int code = error.starts_with("no config:") ? kExitUsage : kExitFailure;
        write_fd(STDERR_FILENO, config_refusal_text(error, code));
        return code;
    }
    // main.go keeps setupLogging on its discard logger for every read-only
    // command. logs -full-argv enables its audit sink in cmd_logs because
    // revealing argv is itself an audited disclosure.
    g_log_cfg = nullptr;
    const bool read_only = bounded_config;
    if (!read_only) {
        g_log_cfg = &*cfg;
    }
    // check-state reports format compatibility without creating an audit record.
    if (command == "check-state") {
        g_log_cfg = nullptr;
    }
    // main.go enables the audit sink before dispatch for any -full-argv
    // request, so even an argument or service-only-file refusal is recorded.
    if (command == "logs" || command == "explain") {
        const RequestFlagSet disclosure = parse_flags(args, {"config", "full-argv", "project"}, {"full-argv"});
        if (disclosure.bools.count("full-argv") != 0 && disclosure.bools.at("full-argv")) {
            g_log_cfg = &*cfg;
        }
    }
    g_request_id = sysx::get_env(control::kRequestEnv);
    const bool daemon_request = !g_request_id.empty();
    g_invocation = control::new_request_id();
    // setupLogging (ops.go:83-92): a command invoked outside the daemon owns
    // its request, so every record names this invocation as its request.
    if (!daemon_request) {
        g_request_id = g_invocation;
    }
    g_op = command;
    g_audit_session.reset();
    if (g_log_cfg != nullptr && !g_log_cfg->log_file.empty()) {
        // ops.go setupLogging refills E before opening the audit sink, so every
        // logged direct command creates state/.reserve/{audit-dropped,spare-0..3}.
        fill_reserve(*g_log_cfg);
        LogConfig audit_config;
        audit_config.config_path = cfg->path;
        audit_config.config_json = cfg->config_json;
        audit_config.log_file = g_log_cfg->log_file;
        audit_config.state_dir = g_log_cfg->state;
        audit_config.log_max_bytes = static_cast<int64_t>(g_log_cfg->log_max_bytes);
        audit_config.log_keep = static_cast<int>(g_log_cfg->log_keep);
        audit_config.lock_timeout = std::chrono::seconds(g_log_cfg->lock_timeout_seconds);
        audit_config.helper_bound = std::chrono::seconds(g_log_cfg->request_timeout_seconds);
        audit_config.append_bound = audit_config.helper_bound + std::chrono::seconds(2);
        const LogIdentity audit_identity{std::string(kProgramName), g_op, g_request_id, g_invocation,
                                         sysx::get_pid(), true};
        if (auto opened = AuditSession::open(std::move(audit_config), g_op, audit_identity)) {
            g_audit_session = std::move(*opened);
        }
    }
    // setupLogging's topOfRequest branch (ops.go:89): only a request passed
    // down by the daemon emits this request-id line.
    if (daemon_request && sysx::get_env(control::kRequestQuietEnv) != "1" &&
        sysx::get_env("BUILD_SNAPSHOTTER_REQUEST_NESTED").empty()) {
        write_fd(STDERR_FILENO, std::string(kProgramName) + ": request " + g_request_id + " (explain: " +
                                    std::string(kProgramName) + " explain " + g_request_id + ")\n");
    }
    g_last_error.clear();
    g_recorded = false;
    // Main runs checkStateFormat after setupLogging and before every command
    // body except daemon and check-state. All request commands arrive here
    // after their FlagSet and config were accepted, so this is the sole gate.
    int state_format_version = 0;
    if (const auto format_error = state_format_error(*cfg, &state_format_version); command != "check-state" && format_error) {
        const int format_code = format_error->starts_with("state format: ") ? kExitFailure : 75;
        if (command == "status") {
            write_fd(STDOUT_FILENO, "release=" + release_id(WS_RELEASE_COMMIT, WS_RELEASE_DIRTY != 0) + "\nstate_format_version=" +
                                        std::to_string(state_format_version) + "\nstate_format_supported=" +
                                        std::to_string(kStateFormatVersion) + "\nstate_format_error=" + *format_error + "\n");
        }
        g_last_error = *format_error;
        // Go closes its audit session before returning this gate refusal
        // (main.go:395-403), so Main's final stderr record is not persisted.
        g_log_cfg = nullptr;
        log_error(format_code);
        return format_code;
    }
    // Go dials before the command switch, so these commands report an absent
    // plugin before their command-specific positional or filesystem checks.
    if (command == "sweep" || command == "remove" || command == "archive" || command == "restore") {
        if (auto plugin = dial_snapshot_plugin(cfg->socket,
                                               readonly_plugin_timeout(*cfg));
            !plugin) {
            g_last_error = plugin.error();
            log_error(kExitFailure);
            return kExitFailure;
        }
        if (auto store = SnapshotStore::open_shared(cfg->root); !store) {
            const std::string detail = store.error().text.empty() ? IoError{store.error().errno_value}.to_string()
                                                                   : store.error().text;
            g_last_error = "open snapshot store " + cfg->root + ": " + detail;
            log_error(kExitFailure);
            return kExitFailure;
        }
    }
    std::unique_ptr<FolderCancelContext> folder_cancel;
    if (command == "folder") {
        folder_cancel = std::make_unique<FolderCancelContext>();
    }
    int code = kExitFailure;
    if (command == "status") {
        code = cmd_status(*cfg, args);
    } else if (command == "ps") {
        code = cmd_ps(*cfg, args);
    } else if (command == "list") {
        code = cmd_list(*cfg, args);
    } else if (command == "head") {
        code = cmd_head(*cfg, args);
    } else if (command == "config") {
        code = cmd_config(*cfg, args);
    } else if (command == "logs") {
        code = cmd_logs(*cfg, args);
    } else if (command == "pin") {
        code = cmd_pin(*cfg, args);
    } else if (command == "explain") {
        code = cmd_explain(*cfg, args);
    } else if (command == "folder") {
        RequestFlagSet folder = parse_flags(args, {"config", "op", "project", "id", "base", "json", "objects-fd", "pid", "label"}, {"json"});
        const auto op = folder.values.find("op");
        if (!folder.error.empty() || (op != folder.values.end() && op->second != "undelete" && !folder.positional.empty()) || op == folder.values.end() ||
            (op->second != "ls" && op->second != "status" && op->second != "lease" && op->second != "unlease" && op->second != "create" && op->second != "release" && op->second != "recover" && op->second != "shadow" && op->second != "tick" && op->second != "undelete" && op->second != "rechain")) {
            code = command_usage_error("folder", "folder -op create|release|ls|rechain|status|undelete|recover|shadow|tick [-project P] [-id ID] [-base OID] [-objects-fd 3] [-json] [PATH... (undelete)]");
        } else {
            // Go passes an omitted -id as the empty string to release/rechain,
            // which then reports `folder  does not exist`; it is not a crash.
            if (!folder.values.contains("id")) folder.values.emplace("id", "");
            const auto id = folder.values.find("id");
            if ((op->second == "status" || op->second == "lease" || op->second == "unlease" || op->second == "undelete") &&
                (id == folder.values.end() || id->second.empty())) {
                code = command_usage_error("folder", "folder -op " + op->second + " needs -id");
            } else if (op->second == "lease" && !folder_pid(folder).has_value()) {
                code = command_usage_error("folder", "folder lease " + (id == folder.values.end() ? "" : id->second) + " needs -pid");
            } else if (op->second == "create") {
                const std::string project = folder.values.contains("project") ? folder.values.at("project") : "";
                // folderCreate loads the project before it chooses or validates
                // the folder id, so a broken project wins over a bad id.
                auto loaded = ws::load_project(project_config_of(*cfg), project);
                if (!loaded && loaded.error().classification == IoError::Classification::Usage) {
                    // loadProject's error chain carries usageError (its name
                    // rule and parseProjectFile's refusals, Go project.go:438);
                    // errors.As reads it through the %w wrap and exits 2.
                    code = command_usage_error("folder", loaded.error().text);
                } else if (!loaded) {
                    code = fail_with(loaded.error().text);
                } else if (loaded->file.path.empty()) {
                    code = command_usage_error("folder", "project " + project +
                                                         " declares no path: a folder stands on its source snapshots");
                } else {
                    // folder.go:645-661: id choice and rule, linger, the folder
                    // lock, then the existing-record refusal. Everything after
                    // the lock is the next slice.
                    code = [&]() -> int {
                        std::string created = id->second;
                        if (created.empty()) {
                            auto token = ws::random_hex(4);
                            if (!token) return fail_with(token.error().text);
                            created = project + "-" + *token;
                        }
                        if (!folder_id_ok(created)) {
                            return command_usage_error("folder", "folder id \"" + created +
                                                                    "\" must match ^[a-z0-9][a-z0-9-]{0,47}$");
                        }
                        if (auto lingered = ws::check_linger(); !lingered) {
                            return fail_with(lingered.error().text);
                        }
                        const Layout layout{cfg->root, cfg->state, cfg->projects, cfg->control};
                        auto held = lock_folder(layout, created, std::chrono::seconds{cfg->lock_timeout_seconds});
                        if (!held) return folder_lock_failure(held.error());
                        struct stat info {};
                        // Go's os.Stat checks only err == nil: any other stat
                        // error is treated as no record and create continues.
                        if (::stat(folder_record_file(layout, created).c_str(), &info) == 0) {
                            return command_usage_error("folder", "folder " + created + " exists");
                        }
                        // folder.go:662-691: owner gid, caps, the folder kind
                        // and the folder's work rules, refused before anything
                        // of the folder is written.
                        LifecycleWorld world;
                        world.record_log = log_record_attrs;
                        world.layout = layout;
                        world.folders_dir = cfg->folders;
                        world.shadow_root = cfg->shadow_root;
                        world.default_worktree_reservation_bytes = cfg->default_worktree_reservation_bytes;
                        world.project_paths = cfg->project_paths;
                        world.config_path = cfg->path;
                        world.lock_timeout = std::chrono::seconds{cfg->lock_timeout_seconds};
                        world.fuse_bin = cfg->fuse_overlayfs;
                        if (world.fuse_bin.empty()) {
                            std::error_code self_ec;
                            const std::string self = std::filesystem::canonical("/proc/self/exe", self_ec).string();
                            if (!self_ec) {
                                world.fuse_bin = (std::filesystem::path(self).parent_path() / "bin/fuse-overlayfs").string();
                            }
                        }
                        world.plugin_socket = cfg->socket;
                        world.plugin_timeout_seconds = readonly_plugin_timeout(*cfg);
                        auto plan = ws::folder_create_plan(world, *loaded, folder_caller(), created);
                        if (!plan) {
                            if (plan.error().classification == IoError::Classification::Usage) {
                                return command_usage_error("folder", plan.error().text);
                            }
                            return fail_with(plan.error().text.empty() ? plan.error().to_string() : plan.error().text);
                        }
                        // folder.go:692-725: the create journal, the store and
                        // the snapshot dial. The body after the dial is the
                        // next slice.
                        auto started = ws::folder_create_start(world, *plan);
                        if (!started) {
                            return fail_with(started.error().text.empty() ? started.error().to_string()
                                                                         : started.error().text);
                        }
                        const std::string base = folder.values.contains("base") ? folder.values.at("base") : "";
                        if (plan->kind == "overlay") {
                            // folder.go:726-764: overlay base resolution, prepare,
                            // mount and the create journal's removal.
                            auto created_overlay = ws::folder_create_overlay(world, started->record, base);
                            if (!created_overlay) {
                                const IoError &error = created_overlay.error();
                                if (error.classification == IoError::Classification::Usage) {
                                    return command_usage_error("folder", error.text);
                                }
                                if (error.errno_value == ETIMEDOUT) {
                                    return folder_lock_failure(error);
                                }
                                return fail_with_error(error);
                            }
                            std::vector<Attr> attrs;
                            attrs.push_back(Attr::str("folder", started->record.id));
                            attrs.push_back(Attr::str("project", started->record.project));
                            attrs.push_back(Attr::integer("owner_uid", started->record.owner_uid));
                            attrs.push_back(Attr::str("base", started->record.generation));
                            attrs.push_back(Attr::str("generation", started->record.generation));
                            attrs.push_back(Attr::integer("lowers",
                                                          static_cast<int64_t>(started->record.lowers.size())));
                            attrs.push_back(Attr::str("kind", started->record.kind));
                            log_record_attrs(Level::Info, "folder created", attrs);
                            const bool as_json = folder.bools.contains("json") && folder.bools.at("json");
                            if (as_json) {
                                write_fd(STDOUT_FILENO,
                                         folder_view_json(*cfg, layout, started->record).dump() + "\n");
                            } else {
                                folder_print_text(*cfg, layout, started->record);
                            }
                            return 0;
                        }
                        if (plan->kind == "git") {
                            // folder.go:765-802: the git base, prepare, mount
                            // and the create journal's removal.
                            int objects_fd = -1;
                            if (folder.values.contains("objects-fd")) {
                                const std::string &text = folder.values.at("objects-fd");
                                int parsed = 0;
                                const auto result =
                                    std::from_chars(text.data(), text.data() + text.size(), parsed);
                                if (result.ec == std::errc{} && result.ptr == text.data() + text.size()) {
                                    objects_fd = parsed;
                                }
                            }
                            auto resolved_base =
                                ws::folder_create_git(world, started->record, *loaded, base, objects_fd);
                            if (!resolved_base) {
                                const IoError &error = resolved_base.error();
                                if (error.classification == IoError::Classification::Usage) {
                                    return command_usage_error("folder", error.text);
                                }
                                if (error.errno_value == ETIMEDOUT) {
                                    return folder_lock_failure(error);
                                }
                                return fail_with_error(error);
                            }
                            std::vector<Attr> attrs;
                            attrs.push_back(Attr::str("folder", started->record.id));
                            attrs.push_back(Attr::str("project", started->record.project));
                            attrs.push_back(Attr::integer("owner_uid", started->record.owner_uid));
                            attrs.push_back(Attr::str("base", *resolved_base));
                            attrs.push_back(Attr::str("generation", started->record.generation));
                            attrs.push_back(Attr::integer("lowers",
                                                          static_cast<int64_t>(started->record.lowers.size())));
                            log_record_attrs(Level::Info, "folder created", attrs);
                            const bool as_json = folder.bools.contains("json") && folder.bools.at("json");
                            if (as_json) {
                                write_fd(STDOUT_FILENO,
                                         folder_view_json(*cfg, layout, started->record).dump() + "\n");
                            } else {
                                folder_print_text(*cfg, layout, started->record);
                            }
                            return 0;
                        }
                        return fail_with("folder_lifecycle: create kind " + plan->kind + " is neither overlay nor git");
                    }();
                }
            } else if (op->second == "lease") {
                const Layout layout{cfg->root, cfg->state, cfg->projects, cfg->control};
                auto held = lock_folder(layout, id->second, std::chrono::seconds{cfg->lock_timeout_seconds});
                if (!held) code = folder_lock_failure(held.error());
                else {
                    auto record = load_folder_record(layout, id->second);
                    if (!record && record.error().errno_value == ENOENT) code = command_usage_error("folder", "folder " + id->second + " does not exist");
                    else if (!record) code = fail_with("folder: " + record.error().text);
                    else {
                        const int caller = folder_caller();
                        if (caller != static_cast<int>(::geteuid()) && caller != record->owner_uid) {
                            code = command_usage_error("folder", "folder " + record->id + " belongs to uid " + std::to_string(record->owner_uid) + ", not to the caller (uid " + std::to_string(caller) + ")");
                        } else {
                            const pid_t holder = *folder_pid(folder);
                            auto identity = folder_proc_identity(holder);
                            if (!identity) code = command_usage_error("folder", "folder lease " + id->second + " refused: holder pid " + std::to_string(holder) + " does not exist");
                            else if (caller != static_cast<int>(::geteuid()) && identity->second != static_cast<uid_t>(caller)) {
                                code = command_usage_error("folder", "folder lease " + id->second + " refused: holder pid " + std::to_string(holder) + " belongs to uid " + std::to_string(identity->second) + ", not to the caller (uid " + std::to_string(caller) + ")");
                            } else {
                                const int64_t renewed = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
                                LifecycleWorld lease_world;
                                lease_world.layout = layout;
                                if (auto project = ws::load_project(project_config_of(*cfg), record->project); project && project->file.folder.lease_idle_seconds) {
                                    lease_world.lease_idle_seconds = *project->file.folder.lease_idle_seconds;
                                }
                                const std::string live = record->lease ? live_lease_holder(lease_world, *record) : "";
                                if (!live.empty() && (record->lease->pid != holder || record->lease->start != static_cast<int64_t>(identity->first))) {
                                    code = command_usage_error("folder", "folder lease " + id->second + " refused: it is leased by " + folder_lease_holder(*record->lease));
                                } else {
                                    const bool renewing = !live.empty();
                                    if (renewing) {
                                        record->lease->renewed = renewed;
                                        if (folder.values.contains("label") && !folder.values.at("label").empty()) record->lease->label = folder.values.at("label");
                                    } else {
                                        if (record->lease) {
                                            log_info("folder lease: previous lease is free", {{"folder", id->second},
                                                                                               {"holder_pid", std::to_string(record->lease->pid)},
                                                                                               {"reason", "holder pid " + std::to_string(record->lease->pid) + " no longer exists"}});
                                        }
                                        record->lease = FolderLease{holder, static_cast<int64_t>(identity->first), static_cast<int64_t>(identity->second), folder.values.contains("label") ? folder.values.at("label") : "", folder_now_rfc3339(), renewed};
                                        log_info("folder leased", {{"folder", id->second}, {"holder_pid", std::to_string(holder)},
                                                                   {"holder_uid", std::to_string(identity->second)},
                                                                   {"label", record->lease->label}});
                                    }
                                    auto saved = save_folder(layout, *record);
                                    if (!saved) code = fail_with("folder: " + saved.error().text);
                                    else {
                                        if (folder.bools.contains("json") && folder.bools.at("json")) {
                                            std::vector<std::pair<std::string, json::Value>> lease_fields;
                                            lease_fields.emplace_back("at", json::Value::string(record->lease->at));
                                            lease_fields.emplace_back("idle_seconds", json::Value::number(json_float_text(lease_world.lease_idle_seconds)));
                                            lease_fields.emplace_back("label", json::Value::string(record->lease->label));
                                            lease_fields.emplace_back("live", json::Value::boolean(true));
                                            lease_fields.emplace_back("pid", json::Value::integer(record->lease->pid));
                                            lease_fields.emplace_back("renewed", json::Value::string(folder_rfc3339(std::chrono::system_clock::time_point{std::chrono::nanoseconds{record->lease->renewed}}, true)));
                                            lease_fields.emplace_back("start", json::Value::integer(record->lease->start));
                                            lease_fields.emplace_back("uid", json::Value::integer(record->lease->uid));
                                            std::vector<std::pair<std::string, json::Value>> fields;
                                            fields.emplace_back("id", json::Value::string(id->second));
                                            fields.emplace_back("lease", json::Value::object(std::move(lease_fields)));
                                            write_fd(STDOUT_FILENO, json::Value::object(std::move(fields)).dump() + "\n");
                                        } else {
                                            write_fd(STDOUT_FILENO, "leased " + id->second + " by " + folder_lease_holder(*record->lease) + "\n");
                                        }
                                        code = 0;
                                    }
                                }
                            }
                        }
                    }
                }
            } else if (op->second == "rechain") {
                // folderRechain (folder.go:1176-1298): lock, load, kind, owner,
                // project, dial, base checks, journal, chain, units, job,
                // rollback and finish.
                const bool as_json = folder.bools.contains("json") && folder.bools.at("json");
                const Layout layout{cfg->root, cfg->state, cfg->projects, cfg->control};
                auto held = lock_folder(layout, id->second, std::chrono::seconds{cfg->lock_timeout_seconds});
                if (!held) code = folder_lock_failure(held.error());
                else {
                    auto record = ws::load_folder(layout, id->second);
                    if (!record && record.error().errno_value == ENOENT) code = command_usage_error("folder", "folder " + id->second + " does not exist");
                    else if (!record) code = fail_with(record.error().text);
                    else if (record->kind != "" && record->kind != "git" && record->kind != kOverlayKind) {
                        // folderKindOf (folder_kind.go:42-50).
                        code = fail_with("folder " + record->id + ": its record names kind " +
                                         go_quote(clip_client(record->kind)) +
                                         ", and this release knows only \"git\" and \"overlay\"");
                    } else {
                        const int caller = folder_caller();
                        if (caller != static_cast<int>(::geteuid()) && caller != record->owner_uid) {
                            code = command_usage_error("folder", "folder " + record->id + " belongs to uid " + std::to_string(record->owner_uid) + ", not to the caller (uid " + std::to_string(caller) + ")");
                        } else {
                            auto project = ws::load_project(project_config_of(*cfg), record->project);
                            if (!project) {
                                // loadProject's error chain carries usageError
                                // (name rule, parseProjectFile refusals;
                                // project.go:424-426,438): Go exits 2.
                                if (project.error().classification == IoError::Classification::Usage) {
                                    code = command_usage_error("folder", project.error().text);
                                } else {
                                    code = fail_with(project.error().text);
                                }
                            } else {
                                // dial (main.go:596-617): the plugin's socket
                                // and readiness probe, then the store.
                                const int64_t plugin_timeout = readonly_plugin_timeout(*cfg);
                                auto plugin = dial_snapshot_plugin(cfg->socket, plugin_timeout);
                                if (!plugin) code = fail_with(plugin.error());
                                else {
                                    auto store = SnapshotStore::open_shared(cfg->root);
                                    if (!store) {
                                        const std::string detail = store.error().text.empty() ? IoError{store.error().errno_value}.to_string() : store.error().text;
                                        code = fail_with("open snapshot store " + cfg->root + ": " + detail);
                                    } else {
                                        // walkRecords (project.go:999-1003).
                                        std::vector<std::pair<std::string, SnapKind>> git_records;
                                        SnapshotRecords overlay_records;
                                        auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
                                            git_records.emplace_back(info.name, info.kind);
                                            overlay_records.emplace(info.name, std::string(snap_kind_label(info.kind)));
                                            return {};
                                        });
                                        if (!walked) {
                                            code = fail_with(walked.error().text.empty() ? IoError{walked.error().errno_value}.to_string() : walked.error().text);
                                        } else {
                                            std::string base = folder.values.count("base") != 0 ? folder.values.at("base") : "";
                                            bool ready = true;
                                            std::string failure;
                                            int failure_code = 1;
                                            if (base.empty()) {
                                                // base from kindOf(p).Generation (folder.go:1205-1218).
                                                std::expected<std::string, std::string> generated =
                                                    std::unexpected(std::string("folder: project " + project->name +
                                                                                " has no generation on its published line"));
                                                if (!project->kind.empty() && project->kind != "git" &&
                                                    project->kind != "overlay") {
                                                    generated = std::unexpected(
                                                        "project " + project->name + ": its record names kind " +
                                                        go_quote(clip_client(project->kind)) +
                                                        ", and this release knows \"git\" and \"overlay\"");
                                                } else if (project->kind == "overlay") {
                                                    OverlayConfig overlay;
                                                    overlay.layout = layout;
                                                    overlay.project_paths = cfg->project_paths;
                                                    overlay.lock_timeout = std::chrono::seconds{cfg->lock_timeout_seconds};
                                                    OverlayProject base_project;
                                                    base_project.name = project->name;
                                                    base_project.epoch = project->epoch;
                                                    auto computed = overlay_generation(overlay, base_project, overlay_records);
                                                    if (!computed) {
                                                        generated = std::unexpected(computed.error().text.empty() ? computed.error().to_string() : computed.error().text);
                                                    } else {
                                                        generated = *computed;
                                                    }
                                                } else {
                                                    auto computed = generation_of(project->repo, project->name, project->epoch, git_records);
                                                    if (!computed) generated = std::unexpected(computed.error());
                                                    else generated = *computed;
                                                }
                                                if (!generated) {
                                                    ready = false;
                                                    failure = generated.error();
                                                } else if (generated->empty()) {
                                                    ready = false;
                                                    failure = "folder: project " + project->name +
                                                              " has no generation on its published line";
                                                } else {
                                                    const std::string prefix =
                                                        project->name + "." + std::to_string(project->epoch) + ".git-";
                                                    base = generated->starts_with(prefix) ? generated->substr(prefix.size()) : *generated;
                                                }
                                            }
                                            // The base is on the published line, descends from the
                                            // folder's base and has a snapshot (folder.go:1221-1232).
                                            if (ready) {
                                                const GitCaptured on_line =
                                                    git_capture({"-C", project->repo, "merge-base", "--is-ancestor", base,
                                                                 std::string(kPublishedRef)});
                                                if (on_line.code != 0) {
                                                    ready = false;
                                                    failure_code = 2;
                                                    failure = "folder rechain: " + base + " is not on the published line of " + project->name;
                                                }
                                            }
                                            if (ready) {
                                                if (!record->git) {
                                                    // Ruling R22: Go dereferences the missing
                                                    // git part here and panics; refuse with exit 2.
                                                    ready = false;
                                                    failure_code = 2;
                                                    failure = "folder rechain: folder " + record->id + " has no git record";
                                                } else {
                                                    const GitCaptured descends =
                                                        git_capture({"-C", project->repo, "merge-base", "--is-ancestor",
                                                                     record->git->base, base});
                                                    if (descends.code != 0 && record->git->sent_objects.empty()) {
                                                        ready = false;
                                                        failure_code = 2;
                                                        failure = "folder rechain: " + base +
                                                                  " does not descend from the folder's base " + record->git->base;
                                                    }
                                                }
                                            }
                                            const std::string gen =
                                                project->name + "." + std::to_string(project->epoch) + ".git-" + base;
                                            if (ready) {
                                                const auto committed = [&](const std::string &name) {
                                                    const auto found = overlay_records.find(name);
                                                    return found != overlay_records.end() && found->second == "Committed";
                                                };
                                                if (!committed(gen) && !committed("flat-" + gen)) {
                                                    ready = false;
                                                    failure_code = 2;
                                                    failure = "folder rechain: " + base + " has no snapshot " + gen;
                                                }
                                            }
                                            if (!ready) {
                                                code = failure_code == 2 ? command_usage_error("folder", failure) : fail_with(failure);
                                            } else if (record->git && base == record->git->base) {
                                                // printFolder (folder.go:1233-1235, 1599-1645).
                                                if (as_json) {
                                                    write_fd(STDOUT_FILENO, folder_view_json(*cfg, layout, *record).dump() + "\n");
                                                } else {
                                                    folder_print_text(*cfg, layout, *record);
                                                }
                                                code = 0;
                                            } else {
                                                // The journal names the new view before it exists
                                                // (folder.go:1236-1243).
                                                FolderRechainJournal journal;
                                                journal.base = base;
                                                journal.old_base = record->git ? record->git->base : std::string();
                                                journal.generation = gen;
                                                journal.view = "folder-" + record->id + "-" + std::to_string(record->views + 1);
                                                journal.old_view = record->view;
                                                journal.started = folder_now_rfc3339();
                                                auto wrote = write_folder_rechain_journal(layout, record->id, journal);
                                                if (!wrote) {
                                                    code = fail_with(wrote.error().text.empty() ? wrote.error().to_string() : wrote.error().text);
                                                } else {
                                                    WS_KILL_POINT("folder-journaled");
                                                    FolderRecord r = *record;
                                                    LifecycleWorld world;
                                                    world.record_log = log_record_attrs;
                                                    world.layout = layout;
                                                    world.lock_timeout = std::chrono::seconds{cfg->lock_timeout_seconds};
                                                    world.folder_job_wait = world.lock_timeout;
                                                    world.config_path = cfg->path;
                                                    world.folders_dir = cfg->folders;
                                                    world.shadow_root = cfg->shadow_root;
                                                    world.cancel = folder_cancel.get();
                                                    {
                                                        std::error_code self_ec;
                                                        world.self_path = std::filesystem::canonical("/proc/self/exe", self_ec).string();
                                                    }
                                                    world.project_paths = cfg->project_paths;
                                                    world.fuse_bin = WS_FUSE_BIN;
                                                    world.audit = g_audit_session.get();
                                                    world.plugin_socket = cfg->socket;
                                                    world.plugin_timeout_seconds = readonly_plugin_timeout(*cfg);
                                                    world.snaps = &*store;
                                                    world.info_log = [](std::string_view message,
                                                                        const std::vector<std::pair<std::string, std::string>> &attrs) {
                                                        log_info(message, attrs);
                                                    };
                                                    world.warn_log = [](std::string_view message,
                                                                        const std::vector<std::pair<std::string, std::string>> &attrs) {
                                                        log_info(message, attrs, "WARN");
                                                    };
                                                    const auto err_text = [](const IoError &error) {
                                                        return error.text.empty() ? error.to_string() : error.text;
                                                    };
                                                    const auto write_view_with_report = [&](const json::Value &report) {
                                                        std::vector<std::pair<std::string, json::Value>> fields =
                                                            folder_view_json(*cfg, layout, r).object();
                                                        const auto at = std::lower_bound(
                                                            fields.begin(), fields.end(), std::string_view("rechain"),
                                                            [](const std::pair<std::string, json::Value> &field,
                                                               std::string_view key) { return field.first < key; });
                                                        fields.insert(at, {"rechain", report});
                                                        write_fd(STDOUT_FILENO, json::Value::object(std::move(fields)).dump() + "\n");
                                                    };
                                                    auto lowers = folder_chain_lowers(world, gen, journal.view);
                                                    if (!lowers) {
                                                        (void)remove_folder_rechain_journal(layout, r.id);
                                                        code = fail_with(err_text(lowers.error()));
                                                    } else {
                                                        journal.lowers = *lowers;
                                                        auto wrote_lowers = write_folder_rechain_journal(layout, r.id, journal);
                                                        if (!wrote_lowers) {
                                                            code = fail_with(err_text(wrote_lowers.error()));
                                                        } else {
                                                            WS_KILL_POINT("folder-view");
                                                            auto stopped = stop_folder_mount_units(layout, r);
                                                            if (!stopped) {
                                                                auto back = folder_rechain_rollback(world, r, journal, err_text(stopped.error()));
                                                                code = fail_with(back ? err_text(stopped.error()) : err_text(back.error()));
                                                            } else {
                                                                WS_KILL_POINT("folder-stopped");
                                                                FolderPending pending;
                                                                pending.op = "rechain";
                                                                pending.base = journal.base;
                                                                pending.old_base = journal.old_base;
                                                                pending.new_lowers = journal.lowers;
                                                                auto report = folder_job_report(world, r, pending);
                                                                if (!report) {
                                                                    const std::string plan = join_path(join_path(r.store, "rechain-plan"), "plan.json");
                                                                    struct stat plan_st {};
                                                                    if (::stat(plan.c_str(), &plan_st) == 0) {
                                                                        code = fail_with(err_text(report.error()) +
                                                                                         "; the rechain's plan exists, so the next recovery pass finishes it");
                                                                    } else {
                                                                        const std::string cause = err_text(report.error());
                                                                        auto back = folder_rechain_rollback(world, r, journal, cause);
                                                                        code = fail_with(back ? cause : err_text(back.error()));
                                                                    }
                                                                } else {
                                                                        std::string waiting;
                                                                        if (const json::Value *w = report->field("waiting");
                                                                            w != nullptr && w->kind() == json::Value::Kind::String) {
                                                                            waiting = w->str();
                                                                        }
                                                                        if (!waiting.empty()) {
                                                                            // Ruling F8 (folder.go:1257-1276).
                                                                            auto back = folder_rechain_rollback(world, r, journal, "");
                                                                            if (!back) {
                                                                                code = fail_with(err_text(back.error()));
                                                                            } else {
                                                                                FolderWaiting deferred;
                                                                                deferred.at = folder_now_rfc3339();
                                                                                deferred.reason = waiting;
                                                                                deferred.base = base;
                                                                                if (!r.git) r.git = FolderGit{};
                                                                                r.git->waiting_rechain = deferred;
                                                                                auto saved = save_folder(layout, r);
                                                                                if (!saved) {
                                                                                    code = fail_with(err_text(saved.error()));
                                                                                } else {
                                                                                    log_info("folder rechain deferred to the folder's next request",
                                                                                             {{"folder", r.id}, {"base", base}, {"reason", waiting}},
                                                                                             "WARN");
                                                                                    if (as_json) {
                                                                                        write_view_with_report(*report);
                                                                                    } else {
                                                                                        folder_print_text(*cfg, layout, r);
                                                                                    }
                                                                                    code = 0;
                                                                                }
                                                                            }
                                                                        } else {
                                                                            if (!r.git) r.git = FolderGit{};
                                                                            r.git->waiting_rechain.reset();
                                                                            auto finished = folder_rechain_finish(world, r, journal, &*report);
                                                                            if (!finished) {
                                                                                code = fail_with(err_text(finished.error()));
                                                                            } else {
                                                                                log_info("folder rechained",
                                                                                         {{"folder", r.id},
                                                                                          {"base", base},
                                                                                          {"head", r.git->head},
                                                                                          {"conflicts", std::to_string(r.git->conflicts.size())},
                                                                                          {"written",
                                                                                           std::to_string(report_string_count(*report, "written"))},
                                                                                          {"deleted_build_outputs",
                                                                                           std::to_string(report_string_count(*report, "deleted_build_outputs"))},
                                                                                          {"dropped_same",
                                                                                           std::to_string(report_string_count(*report, "dropped_same_as_new_lower"))}});
                                                                                if (as_json) {
                                                                                    write_view_with_report(*report);
                                                                                } else {
                                                                                    folder_print_text(*cfg, layout, r);
                                                                                }
                                                                                code = 0;
                                                                            }
                                                                        }
                                                                    }
                                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            } else if (op->second == "undelete") {
                const std::string path_error = control::folder_paths(folder.positional);
                if (!path_error.empty()) {
                    code = command_usage_error("folder", "folder undelete: " + path_error);
                } else {
                    const Layout layout{cfg->root, cfg->state, cfg->projects, cfg->control};
                    LifecycleWorld world;
                    world.record_log = log_record_attrs;
                    world.layout = layout;
                    world.lock_timeout = std::chrono::seconds{cfg->lock_timeout_seconds};
                    world.folder_job_wait = std::chrono::seconds{cfg->lock_timeout_seconds};
                    world.config_path = cfg->path;
                    world.folders_dir = cfg->folders;
                    world.shadow_root = cfg->shadow_root;
                    world.cancel = folder_cancel.get();
                    {
                        std::error_code self_ec;
                        world.self_path = std::filesystem::canonical("/proc/self/exe", self_ec).string();
                    }
                    world.project_paths = cfg->project_paths;
                    world.fuse_bin = WS_FUSE_BIN;
                    world.audit = g_audit_session.get();
                    world.info_log = [](std::string_view message,
                                        const std::vector<std::pair<std::string, std::string>> &attrs) {
                        log_info(message, attrs);
                    };
                    world.warn_log = [](std::string_view message,
                                        const std::vector<std::pair<std::string, std::string>> &attrs) {
                        log_info(message, attrs, "WARN");
                    };
                    auto done = folder_undelete_command(world, folder_caller(), id->second, folder.positional);
                    if (!done) {
                        const IoError &error = done.error();
                        if (error.classification == IoError::Classification::Usage) {
                            code = command_usage_error("folder", error.text.empty() ? error.to_string() : error.text);
                        } else if (error.errno_value == ETIMEDOUT) {
                            code = folder_lock_failure(error);
                        } else {
                            code = fail_with(error.text.empty() ? error.to_string() : error.text);
                        }
                    } else {
                        auto parsed = json::parse(*done);
                        if (!parsed || !parsed->is_object()) {
                            code = fail_with("folder undelete: parse the job report: " +
                                             (parsed ? std::string("not an object") : parsed.error()));
                        } else {
                            log_folder_undelete_report(id->second, *parsed);
                            write_fd(STDOUT_FILENO, parsed->dump() + "\n");
                            code = 0;
                        }
                    }
                }
            } else if (op->second == "recover" || op->second == "shadow" || op->second == "tick") {
                if (!sysx::get_env("BUILD_SNAPSHOTTER_PEER_UID").empty()) {
                    code = command_usage_error("folder", "folder -op create|release|ls|rechain|status|undelete|recover|shadow|tick [-project P] [-id ID] [-base OID] [-objects-fd 3] [-json] [PATH... (undelete)]");
                } else if (op->second == "recover") {
                    const Layout layout{cfg->root, cfg->state, cfg->projects, cfg->control};
                    LifecycleWorld world;
                    world.record_log = log_record_attrs;
                    world.layout = layout;
                    world.lock_timeout = std::chrono::seconds{cfg->lock_timeout_seconds};
                    world.config_path = cfg->path;
                    world.folders_dir = cfg->folders;
                    world.shadow_root = cfg->shadow_root;
                    world.cancel = folder_cancel.get();
                    {
                        std::error_code self_ec;
                        world.self_path = std::filesystem::canonical("/proc/self/exe", self_ec).string();
                    }
                    world.project_paths = cfg->project_paths;
                    world.fuse_bin = WS_FUSE_BIN;
                    world.audit = g_audit_session.get();
                    world.plugin_socket = cfg->socket;
                    world.plugin_timeout_seconds =
                        readonly_plugin_timeout(*cfg);
                    world.info_log = [](std::string_view message,
                                        const std::vector<std::pair<std::string, std::string>> &attrs) {
                        log_info(message, attrs);
                    };
                    world.warn_log = [](std::string_view message,
                                        const std::vector<std::pair<std::string, std::string>> &attrs) {
                        log_info(message, attrs, "WARN");
                    };
                    world.error_log = [](std::string_view message,
                                         const std::vector<std::pair<std::string, std::string>> &attrs) {
                        log_info(message, attrs, "ERROR");
                    };
                    world.recover_rechain = [&](std::string_view recover_id,
                                                const FolderRechainJournal &journal) -> std::expected<void, IoError> {
                        // recoverOne (folder.go:1470-1514): loadFolder, dial, then
                        // the record, plan or rollback arm.
                        auto record = ws::load_folder(layout, recover_id);
                        if (!record) return std::unexpected(record.error());
                        auto store = RecoveryStore::open(world);
                        if (!store) return std::unexpected(store.error());
                        FolderRecord r = *record;
                        const auto log_recovered = [&](std::string_view message) {
                            log_info(message, {{"folder", r.id}, {"base", journal.base}});
                        };
                        if (r.view == journal.view) {
                            log_recovered("folder rechain recovered: rolled forward from the record");
                            return folder_rechain_finish(world, r, journal, nullptr);
                        }
                        const std::string plan = join_path(join_path(r.store, "rechain-plan"), "plan.json");
                        struct stat plan_st {};
                        if (!journal.lowers.empty() && ::stat(plan.c_str(), &plan_st) == 0) {
                            auto stopped = stop_folder_mount_units(layout, r);
                            if (!stopped) return stopped;
                            FolderPending pending;
                            pending.op = "rechain";
                            pending.base = journal.base;
                            pending.old_base = journal.old_base;
                            pending.new_lowers = journal.lowers;
                            auto report = folder_job_report(world, r, pending);
                            if (!report) return std::unexpected(report.error());
                            log_recovered("folder rechain recovered: rolled forward from its plan");
                            return folder_rechain_finish(world, r, journal, &*report);
                        }
                        const std::string cause =
                            "folder " + r.id + ": rechain onto " + journal.base + " interrupted before its plan";
                        auto back = folder_rechain_rollback(world, r, journal, cause);
                        if (!back) return back;
                        log_recovered("folder rechain recovered: rolled back");
                        return {};
                    };
                    auto recovered = recover_folder_journals(world, id->second);
                    if (!recovered) {
                        const IoError &error = recovered.error();
                        if (error.classification == IoError::Classification::Usage) {
                            code = command_usage_error("folder", error.to_string());
                        } else if (error.errno_value == ETIMEDOUT) {
                            code = folder_lock_failure(error);
                        } else {
                            code = fail_with(error.to_string());
                        }
                    } else {
                        code = 0;
                    }
                } else if (op->second == "tick") {
                    const Layout layout{cfg->root, cfg->state, cfg->projects, cfg->control};
                    LifecycleWorld world;
                    world.record_log = log_record_attrs;
                    world.layout = layout;
                    world.lock_timeout = std::chrono::seconds{cfg->lock_timeout_seconds};
                    // Go's folderCommand leaves folderJobWait at its zero for a
                    // tick: a running job is deferred to the next round.
                    world.folder_job_wait = std::chrono::milliseconds{0};
                    world.config_path = cfg->path;
                    world.folders_dir = cfg->folders;
                    world.shadow_root = cfg->shadow_root;
                    world.cancel = folder_cancel.get();
                    {
                        std::error_code self_ec;
                        world.self_path = std::filesystem::canonical("/proc/self/exe", self_ec).string();
                    }
                    world.project_paths = cfg->project_paths;
                    world.fuse_bin = WS_FUSE_BIN;
                    world.audit = g_audit_session.get();
                    world.plugin_socket = cfg->socket;
                    world.plugin_timeout_seconds = readonly_plugin_timeout(*cfg);
                    world.info_log = [](std::string_view message,
                                        const std::vector<std::pair<std::string, std::string>> &attrs) {
                        log_info(message, attrs);
                    };
                    world.warn_log = [](std::string_view message,
                                        const std::vector<std::pair<std::string, std::string>> &attrs) {
                        log_info(message, attrs, "WARN");
                    };
                    world.error_log = [](std::string_view message,
                                         const std::vector<std::pair<std::string, std::string>> &attrs) {
                        log_info(message, attrs, "ERROR");
                    };
                    world.take_shadow = [&world](FolderRecord &record) -> std::expected<void, IoError> {
                        auto took = take_folder_shadow(world, record);
                        if (!took) return std::unexpected(took.error());
                        return {};
                    };
                    const ws::ProjectConfig pcfg = project_config_of(*cfg);
                    world.idle_hours = [pcfg](std::string_view project) -> std::expected<double, IoError> {
                        auto loaded = ws::load_project(pcfg, project);
                        if (!loaded) return std::unexpected(loaded.error());
                        return ws::idle_reap_hours(loaded->file.folder.idle_reap_hours);
                    };
                    const bool as_json = folder.bools.contains("json") && folder.bools.at("json");
                    const TickReport report = folder_tick(world, id->second, as_json, ws::idle_reap_hours(std::nullopt), 0);
                    write_fd(STDOUT_FILENO, report.printed);
                    if (!report.error.empty()) {
                        if (report.error_usage) {
                            code = command_usage_error("folder", report.error);
                        } else if (report.error_tempfail) {
                            code = folder_lock_failure(IoError(ETIMEDOUT, report.error));
                        } else {
                            code = fail_with(report.error);
                        }
                    } else {
                        code = 0;
                    }
                } else {
                    const Layout layout{cfg->root, cfg->state, cfg->projects, cfg->control};
                    auto held = lock_folder(layout, id->second, std::chrono::seconds{cfg->lock_timeout_seconds});
                    if (!held) {
                        code = folder_lock_failure(held.error());
                    } else {
                        auto record = load_folder(layout, id->second);
                        if (!record) {
                            if (record.error().classification == IoError::Classification::Usage) {
                                code = command_usage_error("folder", record.error().to_string());
                            } else {
                                code = fail_with(record.error().to_string());
                            }
                        } else if (record->lost) {
                            code = fail_with("folder " + id->second + " is lost (" + record->lost->reason + "); no shadow");
                        } else {
                            const std::string why = folder_lost_reason(*record);
                            if (!why.empty()) {
                                code = fail_with("folder " + id->second + ": " + why + "; the folder pass restores it from its shadow");
                            } else {
                                LifecycleWorld world;
                                world.record_log = log_record_attrs;
                                world.layout = layout;
                                world.lock_timeout = std::chrono::seconds{cfg->lock_timeout_seconds};
                                // Go's folderCommand sets folderJobWait = lockTimeout for
                                // every op except recover and tick (folder.go:429-430).
                                world.folder_job_wait = std::chrono::seconds{cfg->lock_timeout_seconds};
                                world.config_path = cfg->path;
                                world.folders_dir = cfg->folders;
                                world.shadow_root = cfg->shadow_root;
                                world.cancel = folder_cancel.get();
                                {
                                    std::error_code self_ec;
                                    world.self_path = std::filesystem::canonical("/proc/self/exe", self_ec).string();
                                }
                                world.project_paths = cfg->project_paths;
                                world.fuse_bin = WS_FUSE_BIN;
                                world.audit = g_audit_session.get();
                                world.plugin_socket = cfg->socket;
                                world.plugin_timeout_seconds = readonly_plugin_timeout(*cfg);
                                world.info_log = [](std::string_view message,
                                                    const std::vector<std::pair<std::string, std::string>> &attrs) {
                                    log_info(message, attrs);
                                };
                                world.warn_log = [](std::string_view message,
                                                    const std::vector<std::pair<std::string, std::string>> &attrs) {
                                    log_info(message, attrs, "WARN");
                                };
                                world.error_log = [](std::string_view message,
                                                     const std::vector<std::pair<std::string, std::string>> &attrs) {
                                    log_info(message, attrs, "ERROR");
                                };
                                auto took = take_folder_shadow(world, *record);
                                if (!took) {
                                    const IoError &error = took.error();
                                    if (error.errno_value == ETIMEDOUT) {
                                        code = folder_lock_failure(error);
                                    } else {
                                        code = fail_with(error.to_string());
                                    }
                                } else {
                                    const bool as_json = folder.bools.contains("json") && folder.bools.at("json");
                                    if (as_json) {
                                        write_fd(STDOUT_FILENO, *took);
                                    } else if (record->git && record->git->waiting) {
                                        write_fd(STDOUT_FILENO, id->second + "\twaiting\t" + record->git->waiting->reason + "\n");
                                    } else if (record->git && record->git->shadow) {
                                        write_fd(STDOUT_FILENO, id->second + "\tshadow=" + record->git->shadow->commit + "\tclean=" +
                                                                    (record->git->shadow->clean ? "true" : "false") + "\tignored_work=" +
                                                                    std::to_string(record->git->shadow->ignored_work.size()) + "\n");
                                    }
                                    code = 0;
                                }
                            }
                        }
                    }
                }
            } else if (op->second == "release") {
                const Layout layout{cfg->root, cfg->state, cfg->projects, cfg->control};
                const int caller = folder_caller();
                LifecycleWorld world;
                world.record_log = log_record_attrs;
                world.layout = layout;
                world.lock_timeout = std::chrono::seconds{cfg->lock_timeout_seconds};
                world.folder_job_wait = std::chrono::seconds{cfg->lock_timeout_seconds};
                world.config_path = cfg->path;
                world.folders_dir = cfg->folders;
                world.shadow_root = cfg->shadow_root;
                world.cancel = folder_cancel.get();
                {
                    std::error_code self_ec;
                    world.self_path = std::filesystem::canonical("/proc/self/exe", self_ec).string();
                }
                world.plugin_socket = cfg->socket;
                world.plugin_timeout_seconds =
                    readonly_plugin_timeout(*cfg);
                world.warn_log = [](std::string_view message,
                                    const std::vector<std::pair<std::string, std::string>> &attrs) {
                    log_info(message, attrs, "WARN");
                };
                world.info_log = [](std::string_view message,
                                    const std::vector<std::pair<std::string, std::string>> &attrs) {
                    log_info(message, attrs);
                };
                auto released = folder_release(world, caller, id->second);
                if (!released) {
                    const IoError &error = released.error();
                    if (error.classification == IoError::Classification::Usage) {
                        code = command_usage_error("folder", error.text);
                    } else if (error.errno_value == ETIMEDOUT) {
                        code = folder_lock_failure(error);
                    } else {
                        code = fail_with(error.text.empty() ? error.to_string() : error.text);
                    }
                } else {
                    write_fd(STDOUT_FILENO, *released);
                    code = 0;
                }
            } else if (op->second == "unlease") {
                const Layout layout{cfg->root, cfg->state, cfg->projects, cfg->control};
                auto held = lock_folder(layout, id->second, std::chrono::seconds{cfg->lock_timeout_seconds});
                if (!held) code = folder_lock_failure(held.error());
                else {
                    auto record = load_folder_record(layout, id->second);
                    if (!record && record.error().errno_value == ENOENT) code = command_usage_error("folder", "folder " + id->second + " does not exist");
                    else if (!record) code = fail_with("folder: " + record.error().text);
                    else {
                        const int caller = folder_caller();
                        const pid_t holder = folder_pid(folder).value_or(0);
                        if (caller != static_cast<int>(::geteuid()) && caller != record->owner_uid) {
                            code = command_usage_error("folder", "folder " + record->id + " belongs to uid " + std::to_string(record->owner_uid) + ", not to the caller (uid " + std::to_string(caller) + ")");
                        } else if (!record->lease) {
                            write_fd(STDOUT_FILENO, id->second + " has no lease\n");
                            code = 0;
                        } else {
                            LifecycleWorld world;
                            world.record_log = log_record_attrs;
                            world.layout = layout;
                            world.lock_timeout = std::chrono::seconds{cfg->lock_timeout_seconds};
                            const std::string live = live_lease_holder(world, *record);
                            if (!live.empty() && holder != record->lease->pid && caller != static_cast<int>(::geteuid())) {
                                code = command_usage_error("folder", "folder unlease " + id->second + " refused: it is leased by " + live + ", not by pid " + std::to_string(holder));
                            } else {
                                const int64_t leased_pid = record->lease->pid;
                                log_info("folder unleased", {{"folder", id->second}, {"holder_pid", std::to_string(leased_pid)}, {"by_pid", std::to_string(holder)}});
                                record->lease.reset();
                                auto saved = save_folder(layout, *record);
                                if (!saved) code = fail_with("folder: " + saved.error().text);
                                else {
                                    write_fd(STDOUT_FILENO, "unleased " + id->second + "\n");
                                    code = 0;
                                }
                            }
                        }
                    }
                }
            } else if (op->second == "ls") {
                const Layout layout{cfg->root, cfg->state, cfg->projects, cfg->control};
                const bool as_json = folder.bools.contains("json") && folder.bools.at("json");
                auto listed = folder_list_cmd(*cfg, layout, folder_caller(), id->second, as_json);
                if (!listed) {
                    const IoError &error = listed.error();
                    if (error.classification == IoError::Classification::Usage) {
                        code = command_usage_error("folder", error.text);
                    } else {
                        code = fail_with(error.text.empty() ? error.to_string() : error.text);
                    }
                } else {
                    code = 0;
                }
            } else if (op->second == "status") {
                const Layout layout{cfg->root, cfg->state, cfg->projects, cfg->control};
                auto record = ws::load_folder(layout, id->second);
                if (!record) {
                    const IoError &error = record.error();
                    if (error.classification == IoError::Classification::Usage) {
                        code = command_usage_error("folder", error.text);
                    } else {
                        code = fail_with(error.text.empty() ? error.to_string() : error.text);
                    }
                } else {
                    const int caller = folder_caller();
                    if (caller != static_cast<int>(::geteuid()) && caller != static_cast<int>(record->owner_uid)) {
                        code = command_usage_error("folder", "folder " + record->id + " belongs to uid " +
                                                                std::to_string(record->owner_uid) +
                                                                ", not to the caller (uid " + std::to_string(caller) + ")");
                    } else {
                        auto printed = folder_status_cmd(*cfg, layout, *record);
                        if (!printed) {
                            const IoError &error = printed.error();
                            code = fail_with(error.text.empty() ? error.to_string() : error.text);
                        } else {
                            code = 0;
                        }
                    }
                }
            } else {
                code = fail_with("folder " + op->second + " not implemented");
            }
        }
    } else if (command == "sweep") {
        code = cmd_sweep(*cfg, early_flags);
    } else if (ws::request::handles(command)) {
        request::UpDownFlags flags;
        flags.command = command;
        flags.positional = early_flags.positional;
        flags.file_fd = std::stoll(early_flags.values["file-fd"]);
        flags.kind = early_flags.values["kind"];
        flags.tar_fd = std::stoll(early_flags.values["tar-fd"]);
        flags.tar_bytes = std::stoll(early_flags.values["tar-bytes"]);
        flags.tar_sha256 = early_flags.values["tar-sha256"];
        flags.objects_fd = std::stoll(early_flags.values["objects-fd"]);
        flags.tip = early_flags.values["tip"];
        flags.modules_fd = std::stoll(early_flags.values["modules-fd"]);
        flags.project = early_flags.values["project"];
        flags.purge = early_flags.bools["purge"];
        return ws::request::run_updown(flags, *cfg, static_cast<int>(cfg->line_max_bytes));
    } else if (command == "remove") {
        code = cmd_remove(*cfg, remove_flags);
    } else if (command == "archive") {
        code = cmd_archive(*cfg, early_flags);
    } else if (command == "restore") {
        code = cmd_restore(*cfg, early_flags);
    } else if (command == "pause") {
        code = run_pause_resume(true, *cfg, early_flags.positional, early_flags.values["reason"]);
    } else if (command == "resume") {
        code = run_pause_resume(false, *cfg, early_flags.positional, "");
    } else if (command == "project") {
        code = run_project(*cfg, early_flags.positional, early_flags.values["project"]);
    } else if (command == "generation") {
        code = run_generation(*cfg, early_flags.positional, early_flags.values["project"]);
    } else if (command == "check-state") {
        code = run_check_state(*cfg, early_flags.positional);
    } else if (command == "restore-runtime") {
        if (!early_flags.positional.empty()) {
            code = command_usage_error(command, "restore-runtime takes no positional arguments");
        } else if (early_flags.values["project"].empty()) {
            code = command_usage_error(command, "restore-runtime: -project is required");
        } else {
            code = cmd_restore_runtime(*cfg, early_flags.values["project"]);
        }
    } else if (command == "run") {
        code = cmd_run(*cfg, args);
    }
    // Flag-parser refusals returned before setupLogging; command argument
    // refusals reach main.go's deferred logger through log_error below.
    if (code != 0 && !g_recorded) {
        if (g_pin_cancelled != 0 || g_run_cancelled != 0) {
            log_cancelled(code);
            g_audit_session.reset();
            g_recorded = true;
            return code;
        }
        // A command that failed without naming its error leaves main.go's
        // dispatch no error of its own, so the deferred func's record carries
        // the exit status (logger.Error(err, "exit", code)). A command that
        // set its own message through fail_with keeps it: that text is the
        // error Go's command returned, which the record's msg holds.
        if (g_last_error.empty()) {
            g_last_error = "exit status " + std::to_string(code);
        }
        log_error(code);
        // folderCommand's deferred logger emits its error while the audit sink
        // is open. Main logs the returned error after that defer closed it, so
        // Go writes a second stderr record but no second audit record.
        if (command == "folder") {
            if (folder_cancel && folder_cancel->signal() != 0) {
                // Main's ctx.Err() != nil arm: the error record above already
                // went to stderr and the audit log while folderCommand's
                // deferred logger held the sink; this cancelled record reaches
                // stderr only, after the sink closed.
                write_fd(STDERR_FILENO, slog_text_line("cancelled",
                                                       {{"component", std::string(kProgramName)}, {"op", g_op},
                                                        {"request", g_request_id}, {"invocation", g_invocation},
                                                        {"pid", std::to_string(sysx::get_pid())},
                                                        {"after", g_last_error},
                                                        {"exit", std::to_string(code)}},
                                                       "INFO"));
            } else {
                write_fd(STDERR_FILENO, slog_text_line(g_last_error,
                                                       {{"component", std::string(kProgramName)}, {"op", g_op},
                                                        {"request", g_request_id}, {"invocation", g_invocation},
                                                        {"pid", std::to_string(sysx::get_pid())},
                                                        {"exit", std::to_string(code)}}));
            }
        }
    }
    return code;
}

namespace {

constexpr auto kFolderJobGrace = std::chrono::seconds{3};
constexpr auto kFolderJobKillWait = std::chrono::seconds{2};

std::vector<std::string> strings_fields(const std::string &text);

std::vector<pid_t> folder_job_children(const ControlConfig &cfg, std::string_view id) {
    const pid_t self = ::getpid();
    const std::string own = self_cgroup(EnginePaths{});
    const std::string service = std::filesystem::path(cfg.control).parent_path().filename().string();
    const std::string unit = std::filesystem::path(own).filename().string();
    const std::string prefix = service + "-folder-job@" + std::string(id) + ".";
    if (!own.empty() && unit.starts_with(prefix) && unit.ends_with(".service")) {
        std::vector<pid_t> pids;
        if (const auto data = ovl::sys::stdfs::read(own + "/cgroup.procs")) {
            for (const std::string &word : strings_fields(std::string(data->begin(), data->end()))) {
                int pid = 0;
                const auto [at, error] = std::from_chars(word.data(), word.data() + word.size(), pid);
                if (error == std::errc{} && at == word.data() + word.size() && pid > 0 && pid != self) {
                    pids.push_back(static_cast<pid_t>(pid));
                }
            }
        }
        return pids;
    }

    std::map<pid_t, pid_t> parents;
    if (DIR *proc = ::opendir("/proc")) {
        while (dirent *entry = ::readdir(proc)) {
            int pid = 0;
            const std::string name(entry->d_name);
            const auto [at, error] = std::from_chars(name.data(), name.data() + name.size(), pid);
            if (error != std::errc{} || at != name.data() + name.size() || pid <= 0) continue;
            if (const auto stat = ovl::sys::stdfs::read("/proc/" + name + "/stat")) {
                const std::string text(stat->begin(), stat->end());
                const std::size_t close = text.rfind(')');
                if (close == std::string::npos) continue;
                const std::vector<std::string> fields = strings_fields(text.substr(close + 1));
                int parent = 0;
                if (fields.size() >= 2 && fields[0] != "Z") {
                    const auto [parent_at, parent_error] = std::from_chars(fields[1].data(), fields[1].data() + fields[1].size(), parent);
                    if (parent_error == std::errc{} && parent_at == fields[1].data() + fields[1].size() && parent > 0) {
                        parents.emplace(static_cast<pid_t>(pid), static_cast<pid_t>(parent));
                    }
                }
            }
        }
        ::closedir(proc);
    }
    std::vector<pid_t> pids;
    for (const auto &[pid, parent] : parents) {
        for (pid_t ancestor = parent; ancestor > 1;) {
            if (ancestor == self) { pids.push_back(pid); break; }
            const auto it = parents.find(ancestor);
            if (it == parents.end()) break;
            ancestor = it->second;
        }
    }
    return pids;
}

std::mutex g_folder_job_cancel_mu;
std::condition_variable g_folder_job_cancel_cv;
// Set by the canceller once end_folder_job_children found no child left (its
// signalled pids reaped out of /proc); the job's own path waits for it so the
// process never exits under its children.
bool g_folder_job_children_ended = false;
// Set by the job's own path once it owns the cancelled record and its exit;
// the canceller then leaves the exit to it instead of exiting with 128+signal.
bool g_folder_job_exiting_cancelled = false;

// starttime of PID from /proc/PID/stat, to tell a signalled child from a later
// process that reuses its number. A zombie still has its stat, so a pid that
// died but is not reaped yet is still found.
std::optional<std::string> process_start_time(pid_t pid) {
    const auto data = ovl::sys::stdfs::read("/proc/" + std::to_string(pid) + "/stat");
    if (!data) return std::nullopt;
    const std::string text(data->begin(), data->end());
    const std::size_t close = text.rfind(')');
    if (close == std::string::npos) return std::nullopt;
    const std::vector<std::string> fields = strings_fields(text.substr(close + 1));
    // fields[0] is state (field 3); starttime is field 22.
    if (fields.size() < 20) return std::nullopt;
    return fields[19];
}

std::vector<pid_t> end_folder_job_children(const ControlConfig &cfg, std::string_view id) {
    int signal = SIGTERM;
    auto deadline = std::chrono::steady_clock::now() + kFolderJobGrace;
    // Pids already signalled, with their start times. A killed child that is
    // reparented leaves folder_job_children's descendant walk, and a killed
    // child stays in /proc while it is a zombie; both are still this job's to
    // end, so they stay in the list until their /proc entry is gone.
    std::map<pid_t, std::string> known;
    for (;;) {
        std::vector<pid_t> pids = folder_job_children(cfg, id);
        for (auto it = known.begin(); it != known.end();) {
            const auto now_start = process_start_time(it->first);
            if (!now_start || *now_start != it->second) {
                // Gone, or its number now names another process: forget it.
                it = known.erase(it);
                continue;
            }
            if (std::find(pids.begin(), pids.end(), it->first) == pids.end()) {
                pids.push_back(it->first);
            }
            ++it;
        }
        if (pids.empty()) return {};
        if (std::chrono::steady_clock::now() > deadline) {
            if (signal == SIGKILL) return pids;
            signal = SIGKILL;
            deadline = std::chrono::steady_clock::now() + kFolderJobKillWait;
        }
        for (pid_t pid : pids) {
            if (known.find(pid) == known.end()) {
                if (const auto start = process_start_time(pid)) known.emplace(pid, *start);
            }
            (void)::kill(pid, signal);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{50});
    }
}

void cancel_folder_job(const ControlConfig &cfg, std::string_view id, int signal) {
    // Go's cancelFolderJobOnSignal does not return to the interrupted job. It
    // ends the children then exits, preserving the job's on-disk interruption.
    // The main path sees the cancelled context through this flag and owns the
    // cancelled slog record when it finishes first.
    g_folder_job_cancel_signal = signal;
    const std::vector<pid_t> left = end_folder_job_children(cfg, id);
    {
        std::lock_guard lock(g_folder_job_cancel_mu);
        g_folder_job_children_ended = true;
    }
    g_folder_job_cancel_cv.notify_all();
    // A job whose own path is on its way out with the cancelled record (Go's
    // "when it finishes first") writes that record and exits itself; exiting
    // here would cut that record short. A job whose path never reaches
    // job_failure (stuck where the signal found it) exits here with
    // 128+signal as Go's cancelFolderJobOnSignal does.
    {
        std::unique_lock lock(g_folder_job_cancel_mu);
        g_folder_job_cancel_cv.wait_for(lock, std::chrono::milliseconds{200},
                                        [] { return g_folder_job_exiting_cancelled; });
        if (g_folder_job_exiting_cancelled) return;
    }
    std::string message = "folder-job " + std::string(id) + ": cancelled by " +
                          std::string(signal == SIGTERM ? "SIGTERM" : "SIGINT");
    if (!left.empty()) {
        message += "; children still alive after SIGKILL (left to the kernel):";
        for (pid_t pid : left) message += " " + std::to_string(pid);
    }
    write_fd(STDERR_FILENO, message + "\n");
    ::_exit(128 + signal);
}

void cancel_folder_job_on_signal(const ControlConfig &cfg, std::string id) {
    sigset_t signals;
    ::sigemptyset(&signals);
    ::sigaddset(&signals, SIGTERM);
    ::sigaddset(&signals, SIGINT);
    (void)::pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    std::thread([cfg, id = std::move(id), signals] mutable {
        int signal = 0;
        if (::sigwait(&signals, &signal) == 0) cancel_folder_job(cfg, std::move(id), signal);
    }).detach();
}

} // namespace

int run_folder_unit(std::string_view command, const std::vector<std::string> &args, std::string_view self_path) {
    const auto refuse = [](const std::string &message, int code) {
        write_fd(STDERR_FILENO, slog_text_line(message,
                                               {{"component", std::string(kProgramName)}, {"exit", std::to_string(code)}}));
        return code;
    };
    const RequestFlagSet flags = parse_flags(args, {"config", "id", "git"}, {"git"});
    if (flags.help) {
        write_fd(STDERR_FILENO, "Usage of " + std::string(command) + ":\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n  -git\n    \tfolder-mount: the folder's repository, not its tree\n  -id string\n    \tfolder id\n");
        return refuse("flag: help requested", kExitUsage);
    }
    if (!flags.error.empty()) {
        write_fd(STDERR_FILENO, flags.error + "\nUsage of " + std::string(command) + ":\n  -config string\n    \tpipeline config file (default $BUILD_SNAPSHOTTER_CONFIG)\n  -git\n    \tfolder-mount: the folder's repository, not its tree\n  -id string\n    \tfolder id\n");
        return refuse(flags.error, kExitUsage);
    }
    const std::string id = flags.values.count("id") != 0 ? flags.values.at("id") : std::string();
    if (!folder_id_ok(id)) {
        return refuse(std::string(command) + ": -id " + go_quote(id) + " must match " +
                      std::string(kFolderIdPattern), kExitUsage);
    }
    const std::string config_path = flags.values.count("config") != 0 ? flags.values.at("config") : std::string();
    auto cfg = load_control_config(config_path);
    if (!cfg) {
        return refuse(cfg.error(), cfg.error().starts_with("no config:") ? kExitUsage : kExitFailure);
    }
    Layout layout;
    layout.state = cfg->state;
    std::expected<FolderLock, IoError> held = std::unexpected(IoError(0));
    if (command == "folder-job") {
        cancel_folder_job_on_signal(*cfg, id);
        held = lock_folder_job(layout, id, std::chrono::milliseconds{0});
        if (!held) {
            return refuse("folder-job: " + held.error().to_string(), kExitFailure);
        }
    }
    auto record = load_folder(layout, id);
    if (!record) {
        return refuse(record.error().to_string(), record.error().errno_value == ENOENT ? kExitUsage : kExitFailure);
    }
    std::string fuse = cfg->fuse_overlayfs;
    if (fuse.empty()) {
        fuse = (std::filesystem::path(self_path).parent_path() / "bin/fuse-overlayfs").string();
        struct stat st {};
        if (::stat(fuse.c_str(), &st) != 0) {
            return refuse("folder: the fork's fuse-overlayfs is neither configured (fuse_overlayfs) nor installed in the release as bin/fuse-overlayfs: stat " + fuse + ": " + ws::go_errno_text(errno), kExitFailure);
        }
    }
    if (command == "folder-mount") {
        const bool git_mount = flags.bools.count("git") != 0 && flags.bools.at("git");
        if (record->pending && ((!git_mount && record->pending->op != "shadow" && record->pending->op != "snapshot") ||
                                (git_mount && record->pending->op != "undelete" && record->pending->op != "shadow"))) {
            return refuse("folder-mount: folder " + record->id + " has an unfinished " + record->pending->op +
                          "; not mounting", kExitFailure);
        }
        if (auto dirs = folder_dirs(*record); !dirs) {
            return refuse(dirs.error().to_string(), kExitFailure);
        }
        std::vector<std::string> argv;
        if (git_mount) {
            if (!record->git) {
                return refuse("folder-mount: folder " + record->id + " has no git record", kExitUsage);
            }
            if (auto sanitized = sanitize_folder_repo(record->git->repo, record->git->empty_hooks); !sanitized) {
                return refuse(sanitized.error().to_string(), kExitFailure);
            }
            const std::string work = record->store + "/git-work";
            if (auto emptied = empty_dir(work); !emptied) {
                return refuse(emptied.error().to_string(), kExitFailure);
            }
            std::string options = "lowerdir=" + record->store + "/git-lower,upperdir=" + record->git->repo + ",workdir=" + work;
            options += ",allow_other,squash_to_uid=" + std::to_string(record->owner_uid);
            options += ",squash_to_gid=" + std::to_string(record->owner_gid);
            options += ",lockfile=" + record->store + "/git-lock,protect=";
            const auto protect = folder_git_protect();
            for (std::size_t i = 0; i < protect.size(); ++i) options += (i == 0 ? "" : ":") + protect[i];
            options += ",max_upper_bytes=" + std::to_string(record->max_upper_bytes);
            argv = {fuse, "-o", std::move(options), record->git->repo_mount};
        } else {
            if (auto emptied = empty_dir(record->store + "/work"); !emptied) {
                return refuse(emptied.error().to_string(), kExitFailure);
            }
            argv = folder_mount_argv(fuse, folder_mount_request(*record));
        }
        std::vector<std::string> environment;
        if (environ != nullptr) {
            for (char **entry = environ; *entry != nullptr; ++entry) environment.emplace_back(*entry);
        }
        // folderMount passes scrubEnv(os.Environ()), while folderGitMount passes
        // os.Environ() directly. The two paths deliberately differ in Go.
        if (!git_mount) environment = scrub_env(environment);
        std::vector<char *> raw; raw.reserve(argv.size() + 1);
        std::vector<char *> envp; envp.reserve(environment.size() + 1);
        for (const std::string &word : argv) raw.push_back(const_cast<char *>(word.c_str()));
        for (const std::string &entry : environment) envp.push_back(const_cast<char *>(entry.c_str()));
        raw.push_back(nullptr);
        envp.push_back(nullptr);
        ::execve(fuse.c_str(), raw.data(), envp.data());
        return refuse(ws::go_errno_text(errno), kExitFailure);
    }
    if (!record->pending) {
        return refuse("folder-job: folder " + record->id + " has no pending operation", kExitFailure);
    }
    const std::string &op = record->pending->op;
    const testhook::JobTrace trace(cfg->path, record->id, op);
    testhook::job_gate(cfg->path, op);
    const auto job_failure = [&](const IoError &error, int code = kExitFailure) {
        if (error.exit_code > 0) {
            code = error.exit_code;
        }
        const std::string after = error.to_string();
        if (g_folder_job_cancel_signal != 0) {
            {
                std::unique_lock lock(g_folder_job_cancel_mu);
                g_folder_job_exiting_cancelled = true;
                g_folder_job_cancel_cv.notify_all();
                // The SIGTERM/SIGINT canceller may still be ending the job's
                // children: the job's process must not exit under it, or a
                // killed child is still in /proc as a zombie (and one not yet
                // signalled would outlive the job). Go's cancelled job has
                // ended its children before the record is written.
                g_folder_job_cancel_cv.wait(lock, [] { return g_folder_job_children_ended; });
            }
            write_fd(STDERR_FILENO, slog_text_line("cancelled",
                                                   {{"component", std::string(kProgramName)}, {"after", after},
                                                    {"exit", std::to_string(code)}}, "INFO"));
        } else {
            return refuse(after, code);
        }
        return code;
    };
    if (op == "prepare") {
        std::string object_store;
        if (record->kind == "git") {
            ProjectConfig project_cfg;
            project_cfg.layout.root = cfg->root;
            project_cfg.layout.state = cfg->state;
            project_cfg.layout.projects = cfg->projects;
            project_cfg.project_paths = cfg->project_paths;
            project_cfg.config_path = cfg->path;
            auto project = load_project(project_cfg, record->project);
            if (!project) {
                return refuse(project.error().to_string(), kExitFailure);
            }
            object_store = project->repo + "/objects";
        }
        auto done = folder_prepare_job(*record, fuse, object_store);
        if (!done) {
            return refuse(done.error().to_string(), kExitFailure);
        }
        write_fd(STDOUT_FILENO, *done);
        return 0;
    }
    if (op == "rechain") {
        ProjectConfig project_cfg;
        project_cfg.layout.root = cfg->root;
        project_cfg.layout.state = cfg->state;
        project_cfg.layout.projects = cfg->projects;
        project_cfg.project_paths = cfg->project_paths;
        project_cfg.config_path = cfg->path;
        auto project = load_project(project_cfg, record->project);
        if (!project) {
            return refuse(project.error().to_string(), kExitFailure);
        }
        if (record->git && !record->git->repo.empty()) {
            auto sanitized = sanitize_folder_repo(record->git->repo, record->git->empty_hooks);
            if (!sanitized) {
                return refuse(sanitized.error().to_string(), kExitFailure);
            }
        }
        auto ran = run_rechain(*record, fuse, "rechain", project->repo + "/objects", record->lowers,
                               record->pending->new_lowers, record->pending->base);
        if (!ran) {
            return job_failure(ran.error());
        }
        write_fd(STDOUT_FILENO, ran->json);
        return 0;
    }
    if (op == "shadow") {
        if (!record->git) {
            return refuse("folder-job: folder " + record->id + " has no git record", kExitUsage);
        }
        ShadowRun run;
        run.folder = *record;
        run.fuse_bin = fuse;
        run.store = record->git->canonical + "/objects";
        run.base = record->git->base;
        run.published = record->pending->base;
        auto done = folder_shadow_job(run);
        if (!done) {
            return job_failure(done.error());
        }
        write_fd(STDOUT_FILENO, folder_shadow_job_json(*done));
        return 0;
    }
    if (op == "remove") {
        auto done = folder_remove_job(*record);
        if (!done) return refuse(done.error().to_string(), kExitFailure);
        return 0;
    }
    if (op == "snapshot") {
        auto done = overlay_snapshot_job(*record, fuse, static_cast<std::uint64_t>(cfg->min_free_bytes));
        if (!done) {
            done.error().text = go_error_text(done.error());
            return job_failure(done.error());
        }
        write_fd(STDOUT_FILENO, *done);
        return 0;
    }
    if (op == "restore" && record->kind == "overlay") {
        if (auto done = overlay_restore_job(*record, fuse); !done) {
            done.error().text = go_error_text(done.error());
            return job_failure(done.error());
        }
        return 0;
    }
    if (op == "restore") {
        if (!record->git) {
            return refuse("folder-job: folder " + record->id + " has no git record", kExitUsage);
        }
        auto done = run_restore_job(*record, record->pending->old_base);
        if (!done) return refuse(done.error().text, done.error().status);
        write_fd(STDOUT_FILENO, *done); return 0;
    }
    if (op == "undelete") {
        auto done = folder_undelete(*record);
        if (!done) {
            return refuse(done.error().to_string(), kExitFailure);
        }
        write_fd(STDOUT_FILENO, *done);
        return 0;
    }
    if (op == "settle") {
        const std::string scratch = record->store + "/scratch";
        (void)unmount_quiet(scratch + "/view");
        (void)unmount_quiet(scratch + "/mnt");
        for (const std::string &path : {scratch, record->store + "/rechain-plan.tmp", record->store + "/rechain-plan"}) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
            if (ec) {
                return refuse("folder-job: remove " + path + ": " + ec.message(), kExitFailure);
            }
        }
        return 0;
    }
    return refuse("folder-job: unknown operation " + go_quote(op), kExitFailure);
}

bool domain_command(std::string_view name) {
    // sweep is W8A's domain (control_sweep.hpp) and runs here, through
    // request_main's sweep branch: the server spawns the child as --request
    // once this says yes, and the stub's own sweep branch is then unreachable.
    return name == "status" || name == "ps" || name == "list" || name == "head" || name == "config" ||
           name == "logs" || name == "explain" || name == "sweep" || name == "remove" || name == "archive" ||
           name == "restore" || name == "pin" || name == "run";
}

EngineConfig engine_config(const ControlConfig &source) {
    EngineConfig cfg;
    cfg.path = source.path;
    cfg.config_json = source.config_json;
    cfg.root = source.root;
    cfg.socket = source.socket;
    cfg.state = source.state;
    cfg.view = source.view;
    cfg.projects = source.projects;
    cfg.log_file = source.log_file;
    cfg.folders = source.folders;
    cfg.shadow_root = source.shadow_root;
    cfg.fuse_overlayfs = source.fuse_overlayfs;
    cfg.previous_log_file = source.previous_log_file;
    cfg.user_quota = source.user_quota;
    cfg.min_free_bytes = source.min_free_bytes;
    cfg.default_reservation_bytes = source.default_reservation_bytes;
    cfg.default_worktree_reservation_bytes = source.default_worktree_reservation_bytes;
    cfg.max_backend_bytes = source.max_backend_bytes;
    cfg.quota_bytes = source.quota_bytes;
    cfg.log_max_bytes = static_cast<uint64_t>(source.log_max_bytes);
    cfg.log_keep = static_cast<uint64_t>(source.log_keep);
    cfg.service_memory_max_bytes = source.service_memory_max_bytes == 0 ? (uint64_t{16} << 30)
                                                                        : static_cast<uint64_t>(source.service_memory_max_bytes);
    cfg.reap_interval_seconds = static_cast<int>(source.reap_interval_seconds);
    cfg.lock_timeout_seconds = static_cast<int>(source.lock_timeout_seconds);
    cfg.cleanup_timeout_seconds = static_cast<int>(source.cleanup_timeout_seconds);
    cfg.checkpoint_depth = static_cast<int>(source.checkpoint_depth);
    cfg.maintenance_every = static_cast<int>(source.maintenance_every);
    cfg.maintenance_min_interval_seconds = static_cast<int>(source.maintenance_min_interval_seconds);
    cfg.readonly_plugin_timeout_seconds = source.readonly_plugin_timeout_seconds;
    cfg.maintenance_interval_seconds = static_cast<int>(source.maintenance_interval_seconds);
    cfg.sweep_timeout_seconds = static_cast<int>(source.sweep_timeout_seconds);
    cfg.restore_timeout_seconds = source.restore_timeout_seconds;
    cfg.protect = source.protect;
    cfg.project_paths = source.project_paths;
    cfg.control = source.control;
    cfg.line_max_bytes = source.line_max_bytes;
    cfg.request_timeout_seconds = source.request_timeout_seconds;
    cfg.max_clients = static_cast<int>(source.max_clients);
    cfg.max_clients_per_uid = static_cast<int>(source.max_clients_per_uid);
    cfg.read_only_clients = static_cast<int>(source.read_only_clients);
    return cfg;
}

std::expected<EngineConfig, std::string> load_config(std::string path) {
    auto loaded = load_control_config(path);
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    return engine_config(*loaded);
}

std::expected<EngineConfig, std::string> load_serving_config(const std::string &path) {
    // Go's dispatch runs loadConfig (validate included) before daemon(), so any
    // refusal stops the start; serve() exits 1 on this error. A request child
    // uses this same loader again when it reads a changed document.
    return load_config(path);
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

/// Under what service Cgroups.service would be after setupJobCgroups
/// (jobcgroup.go): OWN, or its parent when OWN is already the leaf.
std::string service_cgroup_of(const std::string &own) {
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

/// warmSize/warmSizeOf (spaceloop.go:1083-1110): the base's warm tree, the
/// generation's stored snapshot usage, through kindOf(p).WarmSize. Every
/// failure (project load, dial, walk, unknown kind, no generation, usage)
/// answers 0, as Go's warmSize does.
uint64_t warm_size(const EngineConfig &cfg, const ProjectConfig &project_cfg, const std::string &project) {
    auto loaded = ws::load_project(project_cfg, project);
    if (!loaded) {
        return 0;
    }
    const int64_t timeout = readonly_plugin_timeout(cfg);
    if (!dial_snapshot_plugin(cfg.socket, timeout)) {
        return 0;
    }
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        return 0;
    }
    std::map<std::string, SnapKind> records;
    auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        records.emplace(info.name, info.kind);
        return {};
    });
    if (!walked) {
        return 0;
    }
    // kindOf (base_kind.go:41): "" and "git" are the git kind, "overlay" the
    // overlay kind; an unknown kind makes warmSizeOf answer 0.
    const std::string &kind = loaded->kind;
    if (!kind.empty() && kind != "git" && kind != "overlay") {
        return 0;
    }
    // kind.WarmSize dials again (git_base.go:44, overlay_base.go:474).
    if (!dial_snapshot_plugin(cfg.socket, timeout)) {
        return 0;
    }
    auto usage_store = SnapshotStore::open_shared(cfg.root);
    if (!usage_store) {
        return 0;
    }
    // rctx: context.WithTimeout(ctx, cfg.readonlyPluginTimeout()).
    CancelContext rctx;
    rctx.has_deadline = true;
    rctx.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout);
    std::string generation;
    if (kind == "overlay") {
        OverlayConfig overlay;
        overlay.layout.root = cfg.root;
        overlay.layout.state = cfg.state;
        overlay.layout.projects = cfg.projects;
        overlay.layout.control = cfg.control;
        overlay.project_paths = cfg.project_paths;
        overlay.lock_timeout = std::chrono::seconds{cfg.lock_timeout_seconds};
        OverlayProject base;
        base.name = loaded->name;
        base.epoch = loaded->epoch;
        base.owner = loaded->owner;
        base.kind = loaded->kind;
        base.down = loaded->down;
        base.file = loaded->file_text;
        base.path = loaded->file.path;
        SnapshotRecords snapshots;
        for (const auto &[name, snap_kind] : records) {
            snapshots.emplace(name, std::string(snap_kind_label(snap_kind)));
        }
        auto computed = overlay_generation(overlay, base, snapshots);
        if (!computed || computed->empty()) {
            return 0;
        }
        generation = *computed;
    } else {
        std::vector<std::pair<std::string, SnapKind>> list(records.begin(), records.end());
        auto computed = generation_of(loaded->repo, loaded->name, loaded->epoch, list, &rctx);
        if (!computed || computed->empty()) {
            return 0;
        }
        generation = *computed;
    }
    for (const std::string &name : {generation, "flat-" + generation}) {
        if (records.find(name) == records.end()) {
            continue;
        }
        // Go passes the same rctx to sn.Usage (git_base.go:57,
        // overlay_base.go:486), so the bound covers the call itself.
        auto usage = usage_store->usage(name, &rctx);
        if (usage) {
            return usage->size > 0 ? static_cast<uint64_t>(usage->size) : 0;
        }
    }
    return 0;
}

} // namespace

/// startSpaceLoop's inputs (spaceloop.go:1039-1092): what it reads from the
/// Config and the package variables before the ledger exists.
SpaceLoopInputs space_loop_inputs(const EngineConfig &cfg, const JobCgroups &cgroups) {
    SpaceLoopInputs inputs;
    inputs.engine_paths = engine_paths(cfg.root, cfg.state, cfg.projects, engine_project_paths(cfg));
    inputs.root = cfg.root;
    inputs.quota.user_quota = cfg.user_quota;
    inputs.folder_state_dir = join_path(cfg.state, "folders");
    inputs.service_cgroup = cgroups.service;
    inputs.delegation_error = cgroups.error;
    inputs.default_reserve = cfg.default_reservation_bytes == 0 ? (uint64_t{1} << 30)
                                                                : cfg.default_reservation_bytes;
    const uint64_t worktree_floor = cfg.default_worktree_reservation_bytes == 0
                                        ? (uint64_t{256} << 20)
                                        : cfg.default_worktree_reservation_bytes;
    const ProjectConfig project_cfg = project_config_of(cfg);
    inputs.folder_cap = [project_cfg, worktree_floor](const std::string &project) -> uint64_t {
        auto loaded = ws::load_project(project_cfg, project);
        if (!loaded) {
            return 0;
        }
        uint64_t max_upper = 2 * worktree_floor; // reservationFactor Q = 2
        if (!loaded->file.folder.max_upper_bytes.empty()) {
            // Go's folderCaps discards parseSize's error, leaving 0 (folder.go:625).
            auto parsed = parse_size(loaded->file.folder.max_upper_bytes);
            max_upper = parsed ? *parsed : 0;
        }
        return max_upper;
    };
    // Go's startSpaceLoop sets l.warm to warmSize(ctx, cfg, project)
    // (spaceloop.go:1048), ignoring the job kind.
    inputs.warm = [cfg, project_cfg](std::string_view, const std::string &project) -> uint64_t {
        return warm_size(cfg, project_cfg, project);
    };
    SpaceReclaimConfig reclaim;
    reclaim.socket = cfg.socket;
    reclaim.root = cfg.root;
    reclaim.state = cfg.state;
    reclaim.projects = cfg.projects;
    reclaim.protect = cfg.protect;
    reclaim.readonly_plugin_timeout_seconds = cfg.readonly_plugin_timeout_seconds;
    reclaim.sweep_timeout_seconds = cfg.sweep_timeout_seconds;
    reclaim.lock_timeout_seconds = cfg.lock_timeout_seconds;
    inputs.steps = space_steps(reclaim);
    inputs.consumers = [](const FsView &view, bool by_inodes) -> std::string {
        return largest_consumers(view, by_inodes);
    };
    inputs.log = [](std::string_view level, std::string_view message,
                    const std::vector<std::pair<std::string, std::string>> &attrs) {
        const char *text = level == "WARN" ? "WARN" : level == "ERROR" ? "ERROR" : "INFO";
        note_from(kProgramName, text, message, attrs);
    };
    return inputs;
}

/// setupJobCgroups (jobcgroup.go:35-88). Go names these host paths directly;
/// this port deliberately does the same, rather than accepting test paths.
JobCgroups setup_job_cgroups() {
    const std::string own = self_cgroup(EnginePaths{});
    if (own.empty()) {
        return {{}, "the daemon's cgroup v2 is unknown (/proc/self/cgroup)"};
    }
    const std::string service = service_cgroup_of(own);
    const auto failing = [&](const std::string &why) {
        return JobCgroups{service, "per-job cgroups unavailable under " + service + ": " + why +
                                       "; run the daemon in a delegated cgroup of its own (systemd Delegate=yes)"};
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
        // os.WriteFile(path, data, 0): O_WRONLY|O_CREAT|O_TRUNC with mode 0, so
        // a missing cgroup knob fails EACCES as in Go (cgroupfs refuses create).
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0);
        if (fd < 0) {
            return std::unexpected(path_error("open", path, errno));
        }
        const ssize_t wrote = ::write(fd, bytes.data(), bytes.size());
        const int error = errno;
        ::close(fd);
        if (wrote != static_cast<ssize_t>(bytes.size())) {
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
    if (service == own) {
        const std::string leaf = join_path(service, "daemon");
        if (::mkdir(leaf.c_str(), 0755) != 0 && errno != EEXIST) {
            return failing(path_error("mkdir", leaf, errno));
        }
        auto moved = write(join_path(leaf, "cgroup.procs"), std::to_string(::getpid()));
        if (!moved) {
            return failing("move the daemon to " + leaf + ": " + moved.error());
        }
    }
    const std::string subtree_path = join_path(service, "cgroup.subtree_control");
    auto wrote = write(subtree_path, "+memory");
    if (!wrote) {
        return failing("enable +memory in cgroup.subtree_control: " + wrote.error());
    }
    std::error_code listing_error;
    std::filesystem::directory_iterator at(service, listing_error);
    for (; !listing_error && at != std::filesystem::directory_iterator{}; at.increment(listing_error)) {
        std::error_code type_error;
        if (at->is_directory(type_error) && !type_error && at->path().filename().string().starts_with("job-")) {
            std::error_code ignored;
            std::filesystem::remove(at->path(), ignored);
        }
    }
    return {service, {}};
}

std::expected<void, std::string> limit_daemon_leaf(const std::string &service, uint64_t limit) {
    const std::string leaf = join_path(service, "daemon");
    for (const auto &[name, value] : std::array<std::pair<std::string, std::string>, 2>{{
             {"memory.max", std::to_string(limit)}, {"memory.swap.max", "0"}}}) {
        const std::string path = join_path(leaf, name);
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0);
        if (fd < 0) {
            return std::unexpected(path + ": open " + path + ": " + go_errno_text(errno));
        }
        const ssize_t written = ::write(fd, value.data(), value.size());
        const int error = errno;
        ::close(fd);
        if (written != static_cast<ssize_t>(value.size())) {
            return std::unexpected(path + ": write " + path + ": " + go_errno_text(error));
        }
    }
    return {};
}

std::unique_ptr<SpaceLoopRunner> start_space_loop(const EngineConfig &cfg, const JobCgroups &cgroups) {
    SpaceLoopInputs inputs = space_loop_inputs(cfg, cgroups);
    const Sampler sampler = Sampler::on_this_host();
    SpaceLoopState state = space_loop_start(inputs, sampler);
    const std::string state_path = join_path(cfg.state, "space.json");
    auto once = space_loop_once(state, inputs, sampler, state_path);
    if (!once && inputs.log) {
        // Go's startSpaceLoop l.publish() logs its write failure here
        // (spaceloop.go:626: logger.Warn with path and error).
        inputs.log("WARN", "space ledger: write status view",
                   {{"path", state_path}, {"error", once.error().to_string()}});
    }
    auto runner = std::make_unique<SpaceLoopRunner>(std::move(state), std::move(inputs), sampler, state_path);
    runner->start();
    return runner;
}

std::expected<void, std::string> prepare_daemon_record(const EngineConfig &cfg) {
    if (auto made = mkdir_all_0700(cfg.state); !made) {
        return std::unexpected("commands: create state: " + made.error().to_string());
    }
    Layout layout;
    layout.root = cfg.root;
    layout.state = cfg.state;
    layout.projects = cfg.projects;
    layout.control = cfg.socket;
    DaemonRecord record;
    record.pid = sysx::get_pid();
    record.started = utc_rfc3339(sysx::realtime_clock().sec);
    record.release = release_id(WS_RELEASE_COMMIT, WS_RELEASE_DIRTY != 0);
    if (auto wrote = write_daemon_record(layout, record); !wrote) {
        return std::unexpected("commands: write daemon.json: " + wrote.error().to_string());
    }
    (void)AuditDrops::fill(cfg.state, std::chrono::milliseconds{5000});
    fill_spares(join_path(cfg.state, std::string(kReserveDirName)));
    return {};
}

void fill_reserve(const EngineConfig &cfg) {
    (void)AuditDrops::fill(cfg.state, std::chrono::milliseconds{5000});
    fill_spares(join_path(cfg.state, std::string(kReserveDirName)));
}

std::expected<void, std::string> prepare_serving(const EngineConfig &cfg) {
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        return std::unexpected("commands: open snapshot store: " + store.error().text);
    }
    store->close();
    (void)AuditDrops::fill(cfg.state, std::chrono::milliseconds{5000});
    fill_spares(join_path(cfg.state, std::string(kReserveDirName)));
    return {};
}

std::string config_refusal_text(const std::string &error, int code) {
    // Configuration parsing is before dispatch, so the package logger carries
    // no op/request/invocation/pid. Go classifies absent configuration as a
    // usage error; malformed or unreadable configuration remains exit 1.
    if (error.starts_with("commands:")) {
        return error + "\n";
    }
    return slog_text(error, {{"exit", std::to_string(code)}});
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
        // durable.go's setGitFsync uses exec.Cmd.CombinedOutput: stdout and
        // stderr share one pipe, preserving their write order in the error.
        const GitCaptured set = git_capture({"config", "--file", repo + "/config", "core.fsync", std::string(kGitFsync)}, {}, {}, true);
        if (set.code != 0) {
            const std::string error = "set core.fsync=" + std::string(kGitFsync) + " in " + repo + ": exit status " +
                                      std::to_string(set.code) + ": " + trim_space(set.out);
            std::fputs(slog_text("durability: repository without core.fsync not repaired; retried next period",
                                 {{"repo", repo}, {"error", error}}, "ERROR")
                           .c_str(),
                       stderr);
            continue;
        }
        std::fputs(slog_text("durability: core.fsync was missing and is now set",
                             {{"repo", repo}, {"core.fsync", std::string(kGitFsync)}}, "WARN")
                       .c_str(),
                   stderr);
    }
}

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
            std::fputs(slog_text("adoption check failed; retried next period",
                                 {{"error", "adoption check of " + name + ": " + missing.error().to_string()}}, "ERROR")
                           .c_str(),
                       stderr);
            return;
        }
        if (missing->generation_missing) {
            lacking.push_back(name);
        }
    }
    if (!lacking.empty()) {
        auto losses = read_losses(layout);
        if (!losses) {
            std::fputs(slog_text("adoption check failed; retried next period", {{"error", losses.error().to_string()}}, "ERROR").c_str(), stderr);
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
                std::fputs(slog_text("adoption check failed; retried next period", {{"error", appended.error().to_string()}}, "ERROR").c_str(), stderr);
                return;
            }
            std::string projects_text = "[";
            for (std::size_t i = 0; i < loss.projects.size(); ++i) {
                if (i != 0) {
                    projects_text += " ";
                }
                projects_text += loss.projects[i];
            }
            projects_text += "]";
            std::fputs(slog_text("store lost: the store had no id and projects recorded up lack their generation",
                                 {{"time", when}, {"projects", projects_text}}, "ERROR")
                           .c_str(),
                       stderr);
        }
    }
    testhook::die_store("adopt-recorded");
    if (::unlink(adopt_pending_path(layout).c_str()) != 0 && errno != ENOENT) {
        std::fputs(slog_text("adoption check failed; retried next period",
                             {{"error", ovl::sys::stdfs::io_error_text(errno)}}, "ERROR")
                       .c_str(),
                   stderr);
    }
}

namespace {

const char *level_name(Level level) {
    switch (level) {
    case Level::Debug: return "DEBUG";
    case Level::Info: return "INFO";
    case Level::Warn: return "WARN";
    case Level::Error: return "ERROR";
    }
    return "ERROR";
}

/// Go's daemon logger: stderr TextHandler plus the audit logger, both with the
/// daemon's identity fields (component, op=daemon, invocation, pid) before the
/// record's own attributes.
void daemon_text_line(Level level, std::string_view message,
                      const std::vector<std::pair<std::string, std::string>> &attrs) {
    std::vector<std::pair<std::string, std::string>> fields;
    fields.reserve(attrs.size() + 4);
    fields.emplace_back("component", std::string(kProgramName));
    const std::string invocation = daemon_log_invocation();
    if (!invocation.empty()) {
        fields.emplace_back("op", "daemon");
        fields.emplace_back("invocation", invocation);
        fields.emplace_back("pid", std::to_string(sysx::get_pid()));
    }
    fields.insert(fields.end(), attrs.begin(), attrs.end());
    std::fputs(slog_text_line(message, fields, level_name(level)).c_str(), stderr);
}

void daemon_record(AuditRecordSink *audit, Level level, std::string_view message,
                   const std::vector<std::pair<std::string, std::string>> &attrs) {
    daemon_text_line(level, message, attrs);
    if (audit != nullptr) {
        std::vector<Attr> record_attrs;
        record_attrs.reserve(attrs.size());
        for (const auto &[key, value] : attrs) {
            record_attrs.push_back(Attr::str(key, value));
        }
        audit->record(level, message, std::move(record_attrs));
    }
}

/// The same with typed attributes, so an integer stays a JSON number in the
/// audit log as Go's slog attributes do.
void daemon_record_attrs(AuditRecordSink *audit, Level level, std::string_view message,
                         const std::vector<Attr> &attrs) {
    std::vector<std::pair<std::string, std::string>> text_values;
    text_values.reserve(attrs.size());
    for (const Attr &attr : attrs) {
        std::string value;
        if (attr.kind == Attr::Kind::Int || attr.kind == Attr::Kind::Duration) {
            value = std::to_string(attr.i);
        } else if (attr.kind == Attr::Kind::Time) {
            value = rfc3339_millis_at(attr.i, attr.nanos, attr.offset);
        } else {
            value = attr.text;
        }
        text_values.emplace_back(attr.key, std::move(value));
    }
    daemon_text_line(level, message, text_values);
    if (audit != nullptr) {
        audit->record(level, message, attrs);
    }
}

/// Go's showRuntime through the daemon logger; returns the time the state was
/// first seen (kept from the previous record when the state is unchanged).
std::string show_runtime_logged(const Layout &layout, std::string_view name, std::string_view state,
                                std::string_view detail, AuditRecordSink *audit,
                                std::optional<std::chrono::system_clock::time_point> at = std::nullopt) {
    const auto now = at ? *at : std::chrono::system_clock::now();
    const auto old = read_runtime_state(layout, name);
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
    // Go's showRuntime uses time.Now().UTC().Format(time.RFC3339): UTC, to
    // the second (storeloss.go:627). restore_time_rfc3339 is the persisted
    // series' RFC3339Nano-in-zone text and would carry the local offset.
    std::string since = utc_rfc3339_seconds(ns / 1000000000LL, static_cast<int32_t>(ns % 1000000000LL));
    if (old && old->state == state && !old->time.empty()) {
        since = old->time;
    }
    if (auto shown = show_runtime(layout, name, state, detail, now, old); !shown) {
        daemon_record(audit, Level::Error, "runtime state not shown: status and worktree ls read a stale one",
                      {{"project", std::string(name)},
                       {"state", std::string(state)},
                       {"path", runtime_state_path(layout, name)},
                       {"error", shown.error().to_string()}});
    }
    return since;
}

/// Go's restorer.state: persisted series are adopted once per daemon state
/// directory, then running/backoff decisions survive later maintenance ticks.
/// cancel/done are Go's context.CancelFunc and done channel of the running
/// restore (an operator's up takes both).
struct RestoreRun {
    std::mutex mu;
    std::condition_variable cv;
    std::atomic<bool> cancel{false};
    bool finished = false;
};

struct RestoreSeries {
    RestoreState state;
    bool running = false;
    std::shared_ptr<RestoreRun> run;
};

std::mutex restore_series_mutex;
std::map<std::string, std::map<std::string, RestoreSeries>> restore_series;
std::set<std::string> restore_series_loaded;
/// Go's restorer.takenOver, keyed as the series map is (state directory and
/// project).
std::set<std::string> restore_taken_over;
/// Go's restorer.self: the executable a restore is started under.
std::string restore_self_path;
std::atomic<bool> restore_daemon_stopping{false};
std::mutex restore_workers_mutex;
std::condition_variable restore_workers_cv;
int restore_workers_active = 0;

std::string restore_key(std::string_view state_dir, std::string_view name) {
    return std::string(state_dir) + "\n" + std::string(name);
}

void adopt_restore_series(const Layout &layout, AuditRecordSink *audit) {
    std::lock_guard lock(restore_series_mutex);
    if (!restore_series_loaded.insert(layout.state).second) {
        return;
    }
    for (const auto &[name, state] : load_restores(layout).series) {
        restore_series[layout.state].emplace(name, RestoreSeries{state, false, nullptr});
        daemon_record_attrs(audit, Level::Info, "restore state resumed",
                            {Attr::str("project", name), Attr::integer("attempts", state.attempts),
                             Attr::str("failed", state.failed),
                             Attr::time("next", state.next, state.next_nanos, state.next_offset)});
    }
}

std::string gate_reason_locked(const Layout &layout, std::string_view name) {
    const auto state_dir = restore_series.find(layout.state);
    if (state_dir == restore_series.end()) {
        return "";
    }
    const auto series = state_dir->second.find(std::string(name));
    if (series == state_dir->second.end()) {
        return "";
    }
    const RestoreSeries &s = series->second;
    // Go's gateReason formats s.since/s.next with .UTC().Format(time.RFC3339):
    // UTC, to the second. The persisted series carries RFC3339Nano in its
    // zone (restore_time_rfc3339), which is not this text.
    if (s.running) {
        return "project " + std::string(name) + ": restoring since " +
               utc_rfc3339_seconds(s.state.since, s.state.since_nanos) +
               " (its runtime was missing; restart policy); retry when it is done";
    }
    if (!s.state.failed.empty()) {
        return "project " + std::string(name) + ": restoring-failed since " +
               utc_rfc3339_seconds(s.state.since, s.state.since_nanos) + ": " + s.state.failed +
               "; the daemon retries from " + utc_rfc3339_seconds(s.state.next, s.state.next_nanos) +
               "; the service recorded it";
    }
    return "";
}

std::string gate_reason(const Layout &layout, std::string_view name) {
    std::lock_guard lock(restore_series_mutex);
    return gate_reason_locked(layout, name);
}

bool restore_busy(const Layout &layout, std::string_view name, int64_t now_sec, int32_t now_nanos) {
    std::lock_guard lock(restore_series_mutex);
    const auto state_dir = restore_series.find(layout.state);
    if (state_dir == restore_series.end()) {
        return false;
    }
    const auto series = state_dir->second.find(std::string(name));
    if (series == state_dir->second.end()) {
        return false;
    }
    const RestoreSeries &s = series->second;
    const bool before_next =
        s.state.next > now_sec || (s.state.next == now_sec && s.state.next_nanos > now_nanos);
    return s.running || (!s.state.failed.empty() && before_next);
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

std::vector<std::string> restore_env() {
    std::vector<std::string> out;
    for (char **entry = ::environ; entry != nullptr && *entry != nullptr; ++entry) {
        out.emplace_back(*entry);
    }
    return out;
}

std::string wait_error_text(int status) {
    if (WIFEXITED(status)) {
        return "exit status " + std::to_string(WEXITSTATUS(status));
    }
    if (WIFSIGNALED(status)) {
        std::string name = ::strsignal(WTERMSIG(status));
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return "signal: " + name;
    }
    return "exit status " + std::to_string(kExitFailure);
}

struct SpawnedRestore {
    pid_t pid = -1;
    int out_fd = -1;
    int err_fd = -1;
    std::string error;
    SpawnedRestore() = default;
    SpawnedRestore(const SpawnedRestore &) = delete;
    SpawnedRestore &operator=(const SpawnedRestore &) = delete;
    SpawnedRestore(SpawnedRestore &&other) noexcept
        : pid(other.pid), out_fd(other.out_fd), err_fd(other.err_fd), error(std::move(other.error)) {
        other.pid = -1;
        other.out_fd = -1;
        other.err_fd = -1;
    }
    SpawnedRestore &operator=(SpawnedRestore &&other) noexcept {
        if (this != &other) {
            if (out_fd >= 0) {
                ::close(out_fd);
            }
            if (err_fd >= 0) {
                ::close(err_fd);
            }
            pid = other.pid;
            out_fd = other.out_fd;
            err_fd = other.err_fd;
            error = std::move(other.error);
            other.pid = -1;
            other.out_fd = -1;
            other.err_fd = -1;
        }
        return *this;
    }
};
static_assert(!std::is_copy_constructible_v<SpawnedRestore>);
static_assert(!std::is_copy_assignable_v<SpawnedRestore>);
static_assert(std::is_move_constructible_v<SpawnedRestore>);

/// exec.Command's fork/exec for the restore's supervisor: stdout and stderr
/// are pipes, stdin is /dev/null, the child becomes a session leader and gets
/// SIGKILL when the spawning thread exits (Go's Setsid and Pdeathsig).
SpawnedRestore spawn_restore_supervisor(const std::vector<std::string> &argv,
                                        const std::vector<std::string> &env) {
    SpawnedRestore out;
    if (argv.empty() || argv[0].empty()) {
        out.error = "exec: no command";
        return out;
    }
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    int status_pipe[2] = {-1, -1};
    if (::pipe2(out_pipe, O_CLOEXEC) != 0 || ::pipe2(err_pipe, O_CLOEXEC) != 0 ||
        ::pipe2(status_pipe, O_CLOEXEC) != 0) {
        const int err = errno;
        for (int fd : {out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1], status_pipe[0], status_pipe[1]}) {
            if (fd >= 0) {
                ::close(fd);
            }
        }
        out.error = "pipe: " + go_errno_text(err);
        return out;
    }
    std::vector<char *> argv_p;
    argv_p.reserve(argv.size() + 1);
    for (const std::string &word : argv) {
        argv_p.push_back(const_cast<char *>(word.data()));
    }
    argv_p.push_back(nullptr);
    std::vector<char *> env_p;
    env_p.reserve(env.size() + 1);
    for (const std::string &word : env) {
        env_p.push_back(const_cast<char *>(word.data()));
    }
    env_p.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) {
        const int err = errno;
        for (int fd : {out_pipe[0], out_pipe[1], err_pipe[0], err_pipe[1], status_pipe[0], status_pipe[1]}) {
            ::close(fd);
        }
        out.error = "fork/exec " + argv[0] + ": " + go_errno_text(err);
        return out;
    }
    if (pid == 0) {
        const auto report = [&](int err) {
            const ssize_t written = ::write(status_pipe[1], &err, sizeof err);
            (void)written;
            ::_exit(127);
        };
        if (::setsid() < 0) {
            report(errno);
        }
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() == 1) {
            ::_exit(127);
        }
        const int devnull = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (devnull < 0) {
            report(errno);
        }
        ::dup2(devnull, STDIN_FILENO);
        ::dup2(out_pipe[1], STDOUT_FILENO);
        ::dup2(err_pipe[1], STDERR_FILENO);
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        ::close(err_pipe[0]);
        ::close(err_pipe[1]);
        ::close(status_pipe[0]);
        if (devnull > STDERR_FILENO) {
            ::close(devnull);
        }
        ::close_range(3, ~0U, 0);
        ::execve(argv_p[0], argv_p.data(), env_p.data());
        report(errno);
    }
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    ::close(status_pipe[1]);
    int child_errno = 0;
    ssize_t got = 0;
    do {
        got = ::read(status_pipe[0], &child_errno, sizeof child_errno);
    } while (got < 0 && errno == EINTR);
    ::close(status_pipe[0]);
    if (got == static_cast<ssize_t>(sizeof child_errno)) {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        ::close(out_pipe[0]);
        ::close(err_pipe[0]);
        out.error = "fork/exec " + argv[0] + ": " + go_errno_text(child_errno);
        return out;
    }
    out.pid = pid;
    out.out_fd = out_pipe[0];
    out.err_fd = err_pipe[0];
    return out;
}

struct RestoreSupervision {
    bool ok = false;
    bool busy = false;
    std::string error;
};

constexpr std::string_view kRestoreBusyLine = "restore-runtime: the project's up lock is held";

/// Go's superviseRestore: the project's restore (`restore-runtime`) under a
/// request supervisor, bounded by restore_timeout_seconds and the run's
/// cancel (an up taking over, the daemon stopping). Returns the restore's own
/// error as Go's errUpBusy / last line of stdout / generic failure.
RestoreSupervision supervise_restore(const EngineConfig &cfg, std::string_view name, const RestoreRun &run,
                                     AuditRecordSink *audit) {
    RestoreSupervision result;
    const int64_t timeout_seconds = cfg.restore_timeout_seconds == 0 ? 1800 : cfg.restore_timeout_seconds;
    const auto cleanup = std::chrono::seconds(cfg.cleanup_timeout_seconds);
    const auto wait_delay = cleanup + std::chrono::seconds(5);
    std::vector<std::string> argv = {restore_self_path,
                                     "request-supervisor",
                                     std::to_string(cfg.cleanup_timeout_seconds),
                                     "0",
                                     restore_self_path,
                                     "restore-runtime",
                                     "-config",
                                     cfg.path,
                                     "-project",
                                     std::string(name)};
    std::vector<std::string> env = scrub_env(restore_env());
    env.push_back(std::string(control::kPeerUidEnv) + "=" + std::to_string(::getuid()));
    SpawnedRestore child = spawn_restore_supervisor(argv, env);
    if (!child.error.empty()) {
        result.error = child.error;
        return result;
    }
    const auto set_nonblock = [](int fd) {
        const int flags = ::fcntl(fd, F_GETFL);
        if (flags >= 0) {
            ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
    };
    set_nonblock(child.out_fd);
    set_nonblock(child.err_fd);
    std::string out_text;
    std::string err_text;
    bool out_open = true;
    bool err_open = true;
    const auto drain = [&](int fd, bool &open, std::string &into) {
        if (!open) {
            return;
        }
        for (;;) {
            char buffer[8192];
            const ssize_t n = ::read(fd, buffer, sizeof buffer);
            if (n > 0) {
                into.append(buffer, static_cast<std::size_t>(n));
                continue;
            }
            if (n == 0) {
                ::close(fd);
                open = false;
                return;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            ::close(fd);
            open = false;
            return;
        }
    };
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::seconds(timeout_seconds);
    bool context_done = false;
    bool timed_out = false;
    bool term_sent = false;
    int status = 0;
    bool reaped = false;
    std::optional<std::chrono::steady_clock::time_point> delay_from;
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (!context_done) {
            if (run.cancel.load() || restore_daemon_stopping.load()) {
                context_done = true;
            } else if (now >= deadline) {
                context_done = true;
                timed_out = true;
            }
            if (context_done) {
                ::kill(child.pid, SIGTERM);
                term_sent = true;
                delay_from = now;
            }
        }
        if (!reaped) {
            const pid_t waited = ::waitpid(child.pid, &status, WNOHANG);
            if (waited == child.pid) {
                reaped = true;
            } else if (waited < 0 && errno != EINTR) {
                reaped = true;
                status = -1;
            }
        }
        const short out_events = out_open ? static_cast<short>(POLLIN) : static_cast<short>(0);
        const short err_events = err_open ? static_cast<short>(POLLIN) : static_cast<short>(0);
        pollfd fds[2] = {{child.out_fd, out_events, 0}, {child.err_fd, err_events, 0}};
        const int polled = ::poll(fds, 2, (reaped && !out_open && !err_open) ? 0 : 20);
        if (polled > 0) {
            if (out_open && (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                drain(child.out_fd, out_open, out_text);
            }
            if (err_open && (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                drain(child.err_fd, err_open, err_text);
            }
        }
        if (reaped && !delay_from) {
            delay_from = std::chrono::steady_clock::now();
        }
        if (!context_done && delay_from && std::chrono::steady_clock::now() - *delay_from >= wait_delay) {
            // WaitDelay applies to pipes too: a descendant holding them is cut.
            if (out_open) {
                ::close(child.out_fd);
                out_open = false;
            }
            if (err_open) {
                ::close(child.err_fd);
                err_open = false;
            }
        }
        if (context_done && !reaped && delay_from && std::chrono::steady_clock::now() - *delay_from >= wait_delay) {
            ::kill(child.pid, SIGKILL);
            while (::waitpid(child.pid, &status, 0) < 0 && errno == EINTR) {
            }
            reaped = true;
        }
        if (reaped && !out_open && !err_open) {
            break;
        }
        if (reaped && delay_from && std::chrono::steady_clock::now() - *delay_from >= wait_delay) {
            if (out_open) {
                ::close(child.out_fd);
                out_open = false;
            }
            if (err_open) {
                ::close(child.err_fd);
                err_open = false;
            }
            break;
        }
    }
    (void)term_sent;
    const std::string stderr_trimmed = trim_space(err_text);
    if (!stderr_trimmed.empty()) {
        daemon_record(audit, Level::Info, "restore output",
                      {{"project", std::string(name)}, {"stderr", tail_text(stderr_trimmed, 2000)}});
    }
    const std::string stdout_trimmed = trim_space(out_text);
    const std::size_t last_nl = stdout_trimmed.rfind('\n');
    const std::string last = last_nl == std::string::npos ? stdout_trimmed : stdout_trimmed.substr(last_nl + 1);
    if (timed_out && !run.cancel.load() && !restore_daemon_stopping.load()) {
        // Go trims the whole join (strings.TrimSpace(out+"\n"+errOut)), not
        // only stdout: a trailing newline of either stream does not reach the
        // error text, the reply, the restore state, the log or the audit.
        result.error = "the restore of " + std::string(name) + " did not end within restore_timeout_seconds=" +
                       std::to_string(timeout_seconds) + " and was killed: " +
                       tail_text(trim_space(out_text + "\n" + err_text), 400);
        return result;
    }
    const bool success = reaped && status != -1 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (success) {
        result.ok = true;
        return result;
    }
    if (last == kRestoreBusyLine) {
        result.busy = true;
        return result;
    }
    if (!last.empty()) {
        result.error = last;
        return result;
    }
    result.error = "the restore of " + std::string(name) + " failed (" +
                   (status == -1 ? std::string("wait: ") + go_errno_text(errno) : wait_error_text(status)) +
                   "): " + tail_text(stderr_trimmed, 400);
    return result;
}

/// The machine's zone offset at UNIX_SEC (Go's time.Local for a live
/// time.Now(): the offset the zone has at that instant).
int32_t local_offset_at(int64_t unix_sec) {
    const sysx::LocalTime lt = sysx::local_time(unix_sec);
    return lt.ok ? static_cast<int32_t>(lt.offset_seconds) : 0;
}

/// Go's startRestore: persists the series, shows "restoring", logs, and runs
/// the restore under its request supervisor on a thread of its own (Go's
/// goroutine, outliving the caller).
void start_restore_series(const EngineConfig &cfg, const ProjectConfig &pc, std::string_view name,
                          std::string_view missing, AuditRecordSink *audit) {
    const Layout &layout = pc.layout;
    const std::string state_key = layout.state;
    const std::string project_name(name);
    std::shared_ptr<RestoreRun> run;
    int attempt = 0;
    {
        std::lock_guard lock(restore_series_mutex);
        auto &state_dir = restore_series[state_key];
        auto it = state_dir.find(project_name);
        if (it == state_dir.end()) {
            const sysx::Realtime now = sysx::realtime_clock();
            RestoreState fresh;
            fresh.since = now.sec;
            fresh.since_nanos = now.nsec;
            // Go's time.Now() is in time.Local: the persisted RFC3339Nano
            // text carries this offset at that instant.
            fresh.since_offset = local_offset_at(now.sec);
            it = state_dir.emplace(project_name, RestoreSeries{fresh, false, nullptr}).first;
        }
        RestoreSeries &series = it->second;
        if (series.running || restore_taken_over.contains(restore_key(state_key, project_name))) {
            return;
        }
        series.running = true;
        series.run = std::make_shared<RestoreRun>();
        run = series.run;
        ++series.state.attempts;
        (void)persist_restore(layout, project_name, &series.state);
        attempt = series.state.attempts;
    }
    testhook::die_store("restore-started");
    (void)show_runtime_logged(layout, project_name, "restoring", missing, audit);
    daemon_record_attrs(audit, Level::Warn, "restoring the project's runtime (restart policy)",
                        {Attr::str("project", project_name), Attr::str("missing", std::string(missing)),
                         Attr::integer("attempt", attempt)});
    EngineConfig worker_cfg = cfg;
    ProjectConfig worker_pc = pc;
    {
        std::lock_guard lock(restore_workers_mutex);
        ++restore_workers_active;
    }
    try {
        std::thread([worker_cfg, worker_pc, project_name, missing = std::string(missing), run, audit]() {
            const Layout &worker_layout = worker_pc.layout;
            const std::string state_key = worker_layout.state;
            const RestoreSupervision outcome = supervise_restore(worker_cfg, project_name, *run, audit);
            bool failed = false;
            bool restored = false;
            bool stopping_after = restore_daemon_stopping.load();
            RestoreState failed_state;
            {
                std::lock_guard lock(restore_series_mutex);
                auto state_dir = restore_series.find(state_key);
                if (state_dir != restore_series.end()) {
                    auto it = state_dir->second.find(project_name);
                    if (it != state_dir->second.end()) {
                        RestoreSeries &series = it->second;
                        series.running = false;
                        series.run.reset();
                        if (outcome.busy || stopping_after) {
                            // Go deletes the series without persisting a removal.
                            state_dir->second.erase(it);
                        } else if (!outcome.ok) {
                            series.state.failed = outcome.error;
                            const int shift = std::min(std::max(series.state.attempts - 1, 0), 5);
                            const int64_t delta = static_cast<int64_t>(worker_cfg.reap_interval_seconds) * (1LL << shift);
                            const sysx::Realtime now = sysx::realtime_clock();
                            series.state.next = now.sec + delta;
                            series.state.next_nanos = now.nsec;
                            series.state.next_offset = local_offset_at(series.state.next);
                            (void)persist_restore(worker_layout, project_name, &series.state);
                            failed_state = series.state;
                            failed = true;
                        } else {
                            state_dir->second.erase(it);
                            (void)persist_restore(worker_layout, project_name, nullptr);
                            restored = true;
                        }
                    }
                } else {
                    restored = outcome.ok && !stopping_after;
                }
            }
            if (failed) {
                daemon_record_attrs(audit, Level::Error, "restore failed; retried later",
                                    {Attr::str("project", project_name), Attr::str("error", failed_state.failed),
                                     Attr::integer("attempt", failed_state.attempts),
                                     Attr::time("next", failed_state.next, failed_state.next_nanos,
                                                failed_state.next_offset)});
                (void)show_runtime_logged(worker_layout, project_name, "restoring-failed", failed_state.failed, audit);
            } else if (restored) {
                daemon_record(audit, Level::Info, "project runtime restored", {{"project", project_name}});
                (void)show_runtime_logged(worker_layout, project_name, "up", "restored", audit);
            }
            {
                std::lock_guard lock(run->mu);
                run->finished = true;
            }
            run->cv.notify_all();
            {
                std::lock_guard lock(restore_workers_mutex);
                --restore_workers_active;
            }
            restore_workers_cv.notify_all();
        }).detach();
    } catch (const std::exception &error) {
        // Go's goroutine has no start-failure path; a worker that cannot start
        // fails its series as a failed start does (failed, attempts kept, next
        // set by the backoff, persisted, logged and shown), never leaving next
        // at the zero time the gate would print as 1970-01-01T00:00:00Z.
        RestoreState failed_state;
        bool failed = false;
        {
            std::lock_guard lock(restore_series_mutex);
            auto state_dir = restore_series.find(state_key);
            if (state_dir != restore_series.end()) {
                auto it = state_dir->second.find(project_name);
                if (it != state_dir->second.end()) {
                    RestoreSeries &series = it->second;
                    series.running = false;
                    series.run.reset();
                    series.state.failed = error.what();
                    const int shift = std::min(std::max(series.state.attempts - 1, 0), 5);
                    const int64_t delta = static_cast<int64_t>(cfg.reap_interval_seconds) * (1LL << shift);
                    const sysx::Realtime now = sysx::realtime_clock();
                    series.state.next = now.sec + delta;
                    series.state.next_nanos = now.nsec;
                    series.state.next_offset = local_offset_at(series.state.next);
                    (void)persist_restore(layout, project_name, &series.state);
                    failed_state = series.state;
                    failed = true;
                }
            }
        }
        if (failed) {
            daemon_record_attrs(audit, Level::Error, "restore failed; retried later",
                                {Attr::str("project", project_name), Attr::str("error", failed_state.failed),
                                 Attr::integer("attempt", failed_state.attempts),
                                 Attr::time("next", failed_state.next, failed_state.next_nanos,
                                            failed_state.next_offset)});
            (void)show_runtime_logged(layout, project_name, "restoring-failed", failed_state.failed, audit);
        }
        {
            std::lock_guard lock(run->mu);
            run->finished = true;
        }
        run->cv.notify_all();
        {
            std::lock_guard lock(restore_workers_mutex);
            --restore_workers_active;
        }
        restore_workers_cv.notify_all();
    }
}

template <typename T>
struct BoundedGateResult {
    T value{};
    std::string error;
    bool unresponsive = false;
    bool ok() const { return error.empty(); }
};

/// Go's fsguard boundedFS: run FN on its own thread and wait at most TIMEOUT;
/// concurrent callers of one OP share the in-flight call, so a hung filesystem
/// operation holds one thread however many requests arrive and every caller
/// past the bound gets the fsguard refusal naming OP and the time waited.
/// The call's thread outlives the waiter (an abandoned call is not cancelled);
/// FN must therefore capture by value or through lifetime-safe handles.
template <typename T>
BoundedGateResult<T> bounded_fs(const std::string &op, std::chrono::milliseconds timeout,
                                const std::function<std::pair<T, std::string>()> &fn) {
    struct Slot {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
        T value{};
        std::string error;
    };
    static std::mutex map_mu;
    static std::map<std::string, std::shared_ptr<Slot>> in_flight;
    std::shared_ptr<Slot> slot;
    bool owner = false;
    {
        std::lock_guard lock(map_mu);
        auto it = in_flight.find(op);
        if (it != in_flight.end()) {
            slot = it->second;
        } else {
            slot = std::make_shared<Slot>();
            in_flight.emplace(op, slot);
            owner = true;
        }
    }
    if (owner) {
        std::thread([slot, op, fn]() {
            auto result = fn();
            {
                std::lock_guard lock(map_mu);
                auto it = in_flight.find(op);
                if (it != in_flight.end() && it->second == slot) {
                    in_flight.erase(it);
                }
            }
            {
                std::lock_guard lock(slot->mu);
                slot->value = std::move(result.first);
                slot->error = std::move(result.second);
                slot->done = true;
            }
            slot->cv.notify_all();
        }).detach();
    }
    BoundedGateResult<T> out;
    std::unique_lock lock(slot->mu);
    const auto deadline = slot->started + timeout;
    if (!slot->cv.wait_until(lock, deadline, [&] { return slot->done; })) {
        if (slot->done) {
            out.value = slot->value;
            out.error = slot->error;
            return out;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - slot->started)
                                 .count();
        const long long rounded = ((elapsed + 50) / 100) * 100;
        out.unresponsive = true;
        out.error = "filesystem unresponsive: " + op + " has not returned for " +
                    ws::go_duration_text(rounded * 1000000LL) + " (bound " +
                    ws::go_duration_text(timeout.count() * 1000000LL) + ")";
        return out;
    }
    out.value = slot->value;
    out.error = slot->error;
    return out;
}

} // namespace

std::string runtime_gate(const EngineConfig &cfg, std::string_view name, AuditRecordSink *audit,
                         const CancelContext *ctx) {
    const Layout layout{cfg.root, cfg.state, cfg.projects, cfg.socket};
    adopt_restore_series(layout, audit);
    if (const std::string reason = gate_reason(layout, name); !reason.empty()) {
        return reason;
    }
    const std::string project_name(name);
    const ProjectConfig pc = project_config_of(cfg);
    const auto fs_timeout = std::chrono::milliseconds(1000 * cfg.request_timeout_seconds);
    const auto hung = [&project_name](const std::string &error) {
        return "runtime gate of project " + project_name + ": " + error + "; nothing was built";
    };
    // Go's boundedFS("load project "+name+" (its record and file in "+cfg.Projects+")").
    struct LoadedProject {
        bool ok = false;
        ProjectRecord record;
    };
    const auto loaded = bounded_fs<LoadedProject>(
        "load project " + project_name + " (its record and file in " + cfg.projects + ")", fs_timeout,
        [pc, project_name]() -> std::pair<LoadedProject, std::string> {
            auto project = load_project(pc, project_name);
            if (!project) {
                return {LoadedProject{}, project.error().to_string()};
            }
            return {LoadedProject{true, std::move(*project)}, std::string()};
        });
    if (loaded.unresponsive) {
        return "runtime gate of project " + project_name + ": " + loaded.error + "; nothing was built";
    }
    if (!loaded.ok() || !loaded.value.ok || loaded.value.record.down || loaded.value.record.file.path.empty()) {
        return ""; // the request itself reports these
    }
    const ProjectRecord project = loaded.value.record;
    auto missing = missing_runtime(pc, project, ctx);
    if (!missing && ctx != nullptr && ctx->done()) {
        return "runtime gate of project " + project_name + ": " + missing.error().to_string() +
               "; it did not finish within " + std::to_string(cfg.request_timeout_seconds) +
               "s (request_timeout_seconds); nothing was built";
    }
    // Go's show closure: every state write is bounded and shares its in-flight
    // call per project.
    const auto show = [&](const std::string &state, const std::string &detail) {
        return bounded_fs<std::string>(
            "record the runtime state of project " + project_name + " in " + cfg.state, fs_timeout,
            [layout, project_name, state, detail, audit]() -> std::pair<std::string, std::string> {
                return {show_runtime_logged(layout, project_name, state, detail, audit), std::string()};
            });
    };
    if (!missing) {
        const auto shown = show("state unknown", missing.error().to_string());
        if (shown.unresponsive) {
            return hung(shown.error);
        }
        return "project " + project_name + ": its runtime cannot be checked (" + missing.error().to_string() +
               "); nothing was built";
    }
    if (missing->missing.empty()) {
        return "";
    }
    if (project.file.restart != "unless-stopped") {
        const auto shown = show("down (runtime missing)", missing->missing + "; restart policy is no");
        if (shown.unresponsive) {
            return hung(shown.error);
        }
        return "project " + project_name + " is down: " + missing->missing + " missing since " + shown.value +
               "; the service recorded it";
    }
    if (!missing->generation_missing) {
        const std::string missing_text = missing->missing;
        const std::string project_path = project.file.path;
        const auto recreated = bounded_fs<std::string>(
            "recreate the runtime directories of project " + project_name, fs_timeout,
            [layout, project_name, missing_text, project_path]() -> std::pair<std::string, std::string> {
                auto lock = take_project_up_lock(layout, project_name, "restoring");
                if (!lock) {
                    return {"project " + project_name + ": its runtime lacks " + missing_text +
                                " and its up lock is held (an up or a restore of it runs): " +
                                lock.error().to_string() + "; retry when it is done",
                            ""};
                }
                if (auto prepared = prepare_project_path(project_path); !prepared) {
                    return {"project " + project_name + ": recreating " + project_path + ": " +
                                prepared.error().to_string(),
                            ""};
                }
                return {"", ""};
            });
        if (recreated.unresponsive) {
            return hung(recreated.error);
        }
        if (!recreated.error.empty()) {
            return hung(recreated.error);
        }
        if (!recreated.value.empty()) {
            return recreated.value;
        }
        daemon_record(audit, Level::Warn, "project runtime directories recreated (restart policy)",
                      {{"project", project_name}, {"missing", missing->missing}});
        return "";
    }
    const std::string missing_text = missing->missing;
    const EngineConfig worker_cfg = cfg;
    const ProjectConfig worker_pc = pc;
    const auto started = bounded_fs<int>(
        "start the restore of project " + project_name, fs_timeout,
        [worker_cfg, worker_pc, project_name, missing_text, audit]() -> std::pair<int, std::string> {
            start_restore_series(worker_cfg, worker_pc, project_name, missing_text, audit);
            return {0, std::string()};
        });
    if (started.unresponsive) {
        return hung(started.error);
    }
    if (!started.error.empty()) {
        return hung(started.error);
    }
    return gate_reason(layout, name);
}

std::string gated_project(const std::vector<std::string> &argv) {
    if (argv.empty()) {
        return {};
    }
    const bool gated = argv[0] == "generation" || (argv[0] == "folder" && flag_value(
        std::vector<std::string>(argv.begin() + 1, argv.end()), "op") == "create");
    if (!gated) {
        return {};
    }
    return flag_value(std::vector<std::string>(argv.begin() + 1, argv.end()), "project");
}

void take_over_restore(const EngineConfig &cfg, std::string_view name, AuditRecordSink *audit) {
    std::shared_ptr<RestoreRun> run;
    const std::string state_key = cfg.state;
    {
        std::lock_guard lock(restore_series_mutex);
        restore_taken_over.insert(restore_key(state_key, name));
        auto state_dir = restore_series.find(state_key);
        if (state_dir == restore_series.end()) {
            return;
        }
        auto it = state_dir->second.find(std::string(name));
        if (it == state_dir->second.end() || !it->second.running || !it->second.run) {
            return;
        }
        run = it->second.run;
    }
    daemon_record(audit, Level::Warn, "up takes over the project's restore; cancelling it",
                  {{"project", std::string(name)}});
    run->cancel.store(true);
    std::unique_lock lock(run->mu);
    run->cv.wait(lock, [&run] { return run->finished; });
}

void release_take_over(const EngineConfig &cfg, std::string_view name) {
    std::lock_guard lock(restore_series_mutex);
    restore_taken_over.erase(restore_key(cfg.state, name));
}

void recheck_after_up(const EngineConfig &cfg, AuditRecordSink *audit) {
    const Layout layout{cfg.root, cfg.state, cfg.projects, cfg.socket};
    ProjectConfig pc = project_config_of(cfg);
    std::vector<std::string> candidates;
    {
        std::lock_guard lock(restore_series_mutex);
        auto state_dir = restore_series.find(layout.state);
        if (state_dir != restore_series.end()) {
            for (const auto &[name, series] : state_dir->second) {
                if (!series.running) {
                    candidates.push_back(name);
                }
            }
        }
    }
    for (const std::string &name : candidates) {
        auto project = load_project(pc, name);
        if (!project) {
            continue;
        }
        auto missing = missing_runtime(pc, *project);
        if (!missing || !missing->missing.empty()) {
            continue;
        }
        {
            std::lock_guard lock(restore_series_mutex);
            auto state_dir = restore_series.find(layout.state);
            if (state_dir != restore_series.end()) {
                auto it = state_dir->second.find(name);
                if (it != state_dir->second.end() && !it->second.running) {
                    state_dir->second.erase(it);
                    (void)persist_restore(layout, name, nullptr);
                }
            }
        }
        (void)show_runtime_logged(layout, name, "up", "brought back by up", audit);
    }
}

void set_restore_self(std::string_view self) { restore_self_path = std::string(self); }

void stop_restore_workers() {
    restore_daemon_stopping.store(true);
    {
        std::lock_guard lock(restore_series_mutex);
        for (auto &[state_key, state_dir] : restore_series) {
            for (auto &[name, series] : state_dir) {
                if (series.running && series.run) {
                    series.run->cancel.store(true);
                }
            }
        }
    }
    {
        std::unique_lock lock(restore_workers_mutex);
        restore_workers_cv.wait(lock, [] { return restore_workers_active == 0; });
    }
    restore_daemon_stopping.store(false);
}

void run_check_runtimes(const EngineConfig &cfg, AuditRecordSink *audit, SnapshotStore *open_store) {
    // dropStaleLeases is deliberately before every later checkRuntimes step.
    // serveOn supplies its already-open plugin store; daemon attempts open one
    // only when no store is supplied.
    const std::string leases = join_path(cfg.state, "leases");
    auto entries = ovl::sys::stdfs::read_dir(leases);
    if (entries && !entries->empty()) {
        auto owned_store = open_store == nullptr ? SnapshotStore::open_shared(cfg.root) :
                                                   std::expected<SnapshotStore, SnapError>{std::unexpected(SnapError{})};
        SnapshotStore *store = open_store;
        if (store == nullptr && owned_store) {
            store = &*owned_store;
        }
        if (store == nullptr) {
            const std::string error = owned_store.error().text;
            daemon_record(audit, Level::Error, "stale lease check: dial", {{"error", error}});
        } else {
            std::set<std::string> keys;
            auto walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
                keys.insert(gc_lease_key(info.name));
                return {};
            });
            if (!walked) {
                daemon_record(audit, Level::Error, "stale lease check: records", {{"error", walked.error().text}});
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
                        daemon_record(audit, Level::Info, "stale lease dropped: its snapshot no longer exists",
                                      {{"lease", key}});
                    }
                    ::close(fd);
                }
            }
        }
    }
    check_adoption(cfg);
    enforce_git_fsync(cfg);

    // Go's checkRuntimes project loop (storeloss.go:655-685), after its first
    // three maintenance operations.
    std::string list_error;
    const std::vector<std::string> names = project_names(cfg, list_error);
    if (!list_error.empty()) {
        daemon_record(audit, Level::Error, "runtime check: list projects", {{"error", list_error}});
        return;
    }
    const Layout layout{cfg.root, cfg.state, cfg.projects, cfg.socket};
    adopt_restore_series(layout, audit);
    const ProjectConfig project_cfg = project_config_of(cfg);
    for (const std::string &name : names) {
        auto project = load_project(project_cfg, name);
        if (!project) {
            skip_broken_project("runtime check", name, project.error());
            (void)show_runtime_logged(layout, name, "state unknown", project.error().to_string(), audit);
            continue;
        }
        if (project->down || project->file.path.empty()) {
            continue;
        }
        const sysx::Realtime check_now = sysx::realtime_clock();
        if (restore_busy(layout, name, check_now.sec, check_now.nsec)) {
            continue;
        }
        auto missing = missing_runtime(project_cfg, *project);
        if (!missing) {
            daemon_record(audit, Level::Error, "runtime check failed; retried next period",
                          {{"project", name}, {"error", missing.error().to_string()}});
            (void)show_runtime_logged(layout, name, "state unknown", missing.error().to_string(), audit);
            continue;
        }
        if (missing->missing.empty()) {
            forget_restore_series(layout, name);
            (void)show_runtime_logged(layout, name, "up", "", audit);
            continue;
        }
        if (project->file.restart == "unless-stopped") {
            start_restore_series(cfg, project_cfg, name, missing->missing, audit);
            continue;
        }
        const std::string detail = missing->missing + "; restart policy is no";
        (void)show_runtime_logged(layout, name, "down (runtime missing)", detail, audit);
    }
}

void run_recovery_pass(const EngineConfig &cfg, AuditRecordSink *audit, bool needs_audit, const std::atomic_bool *cancelled) {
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
    pass.set_hook("recoverFolders", [&cfg, cancelled](const Layout &l) {
        std::error_code ec;
        const std::filesystem::path dir = std::filesystem::path(l.state) / "folders";
        if (!std::filesystem::exists(dir, ec) || ec) {
            return;
        }
        // Go's recoverFolders starts a child only when an interrupted folder
        // journal exists; unrelated folder-state files do not trigger recovery.
        bool pending = false;
        for (const auto &entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec) {
                return;
            }
            const std::string name = entry.path().filename().string();
            if (name.ends_with(".rechain") || name.ends_with(".create") || name.ends_with(".remove") || name.ends_with(".restore")) {
                pending = true;
                break;
            }
        }
        if (!pending) {
            return;
        }
        std::error_code self_ec;
        const std::string self = std::filesystem::canonical("/proc/self/exe", self_ec).string();
        if (self_ec) {
            return;
        }
        const std::vector<std::string> argv = {"folder", "-config", cfg.path, "-op", "recover"};
        auto spawned = sysx::spawn_piped_session(self, argv, {}, "", true);
        if (!spawned) {
            std::fputs(slog_text("folder recovery failed; retried next pass",
                                 {{"error", "fork/exec " + self + ": " + go_errno_text(spawned.error())}, {"output", ""}}, "WARN").c_str(), stderr);
            return;
        }
        ovl::sys::Spawned child = std::move(*spawned);
        child.stdin_write.reset();
        std::vector<unsigned char> output;
        const int output_fd = child.stdout_read.as_raw_fd();
        bool term_sent = false;
        std::optional<std::chrono::steady_clock::time_point> cancel_at;
        int status = 0;
        for (;;) {
            const auto waited = ::waitpid(child.pid, &status, WNOHANG);
            if (waited == child.pid) {
                break;
            }
            if (waited < 0 && errno != EINTR) {
                status = -1;
                break;
            }
            if (cancelled != nullptr && cancelled->load(std::memory_order_relaxed)) {
                const auto now = std::chrono::steady_clock::now();
                if (!term_sent) {
                    (void)::kill(child.pid, SIGTERM);
                    term_sent = true;
                    cancel_at = now;
                } else if (now - *cancel_at >= std::chrono::seconds{15}) {
                    (void)::kill(child.pid, SIGKILL);
                }
            }
            struct pollfd pfd { output_fd, POLLIN | POLLHUP, 0 };
            const int polled = ::poll(&pfd, 1, 10);
            if (polled > 0 && (pfd.revents & (POLLIN | POLLHUP))) {
                std::array<unsigned char, 4096> bytes {};
                const ssize_t n = ::read(output_fd, bytes.data(), bytes.size());
                if (n > 0) {
                    output.insert(output.end(), bytes.begin(), bytes.begin() + n);
                }
            }
        }
        // exec.Cmd.CombinedOutput waits for pipe readers after the direct child
        // exits; WaitDelay starts at that exit, so an inherited pipe cannot
        // keep this recovery round blocked indefinitely.
        const auto pipe_deadline = std::chrono::steady_clock::now() + std::chrono::seconds{15};
        bool pipe_eof = false;
        while (!pipe_eof && std::chrono::steady_clock::now() < pipe_deadline) {
            struct pollfd pfd { output_fd, POLLIN | POLLHUP, 0 };
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(pipe_deadline - std::chrono::steady_clock::now());
            const int polled = ::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(0, remaining.count())));
            if (polled <= 0 || !(pfd.revents & (POLLIN | POLLHUP))) {
                continue;
            }
            std::array<unsigned char, 4096> bytes {};
            const ssize_t n = ::read(output_fd, bytes.data(), bytes.size());
            if (n > 0) {
                output.insert(output.end(), bytes.begin(), bytes.begin() + n);
            } else if (n == 0) {
                pipe_eof = true;
            }
        }
        if (status == -1 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            const std::string text = trim_space(std::string(reinterpret_cast<const char *>(output.data()), output.size()));
            std::string error;
            if (status == -1) {
                error = "wait folder: " + go_errno_text(errno);
            } else if (WIFSIGNALED(status)) {
                std::string signal = WTERMSIG(status) == SIGKILL ? "killed" : ::strsignal(WTERMSIG(status));
                std::transform(signal.begin(), signal.end(), signal.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                error = "signal: " + signal;
#ifdef WCOREDUMP
                if (WCOREDUMP(status)) {
                    error += " (core dumped)";
                }
#endif
            } else {
                error = "exit status " + std::to_string(WEXITSTATUS(status));
            }
            std::fputs(slog_text("folder recovery failed; retried next pass", {{"error", error}, {"output", text}}, "WARN").c_str(), stderr);
        }
    });
    pass.run();
}

RecoveryRunner::RecoveryRunner(EngineConfig cfg, AuditRecordSink *audit, bool needs_audit, SnapshotStore *store)
    : cfg_(std::move(cfg)), audit_(audit), needs_audit_(needs_audit), store_(store) {}

RecoveryRunner::~RecoveryRunner() { stop(); }

void RecoveryRunner::start(std::function<bool()> panic, std::chrono::seconds interval) {
    panic_ = std::move(panic);
    interval_ = interval;
    // Go's successful start attempt checks runtimes before serving; its
    // recovery pass starts later in startMaintenance.
    run_check_runtimes(cfg_, audit_, store_);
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
            run_check_runtimes(cfg_, audit_, store_);
            run_recovery_pass(cfg_, audit_, needs_audit_, &cancelled_);
            lock.lock();
            if (done) {
                break;
            }
        }
    });
}

void RecoveryRunner::stop() {
    cancelled_.store(true, std::memory_order_relaxed);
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

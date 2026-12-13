// SPDX-License-Identifier: GPL-2.0-or-later
//
// See commands.hpp. The request child is this process: stdout and stderr are
// the descriptors the client sent, and the exit code is the reply's exit.

#include "core/commands.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <string>
#include <utility>
#include <vector>

#include "core/audit.hpp"
#include "core/control_protocol.hpp"
#include "core/identity.hpp"
#include "core/json_go.hpp"
#include "core/path_util.hpp"
#include "core/store_loss.hpp"
#include "core/snapstore.hpp"
#include "core/space_ledger.hpp"
#include "core/sysx.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/stdfs.hpp"

namespace ws::commands {
namespace {

constexpr int kReserveSpares = 4;
constexpr int64_t kReserveSpareBytes = 64 << 10;
constexpr std::string_view kConfigEnv = "BUILD_SNAPSHOTTER_CONFIG";
// init's defaults (config.go:431-433): log_keep 4, log_max_bytes 16 MiB.
constexpr int kDefaultLogKeep = 4;
constexpr int64_t kDefaultLogMaxBytes = 16LL << 20;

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

// readHead. Missing file: empty, no error. Empty after trim: the Go sentence.
std::expected<std::string, std::string> read_head(const EngineConfig &cfg) {
    bool missing = false;
    const std::string path = join_path(cfg.state, "head");
    const std::string data = read_file(path, &missing);
    if (missing) {
        return std::string{};
    }
    if (data.empty()) {
        auto st = ovl::sys::stdfs::symlink_metadata(path);
        if (!st) {
            return std::unexpected("read generation head: " + ovl::sys::stdfs::io_error_text(st.error()));
        }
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

std::vector<std::string> leases_held(const std::string &dir) {
    std::vector<std::string> held;
    auto entries = ovl::sys::stdfs::read_dir(dir);
    if (!entries) {
        return held;
    }
    constexpr std::string_view kSuffix = ".lease";
    for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
        if (!entry.ok()) {
            continue;
        }
        if (!held_read_only(entry.path)) {
            continue;
        }
        std::string name = entry.name;
        if (name.size() > kSuffix.size() &&
            name.compare(name.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0) {
            name.resize(name.size() - kSuffix.size());
        }
        held.push_back(std::move(name));
    }
    std::sort(held.begin(), held.end());
    return held;
}

struct Walked {
    int total = 0;
    int managed = 0;
    std::string error;
};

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
    auto walked = store->walk([&](const SnapInfo &) -> std::expected<void, SnapError> {
        ++out.total;
        return {};
    });
    if (!walked) {
        out.error = walked.error().text.empty() ? "walk snapshots" : walked.error().text;
        return out;
    }
    // Second walk for the managed count. One walk is enough; recount here from
    // a fresh pass so a filter mistake cannot drop the total.
    out.total = 0;
    walked = store->walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        ++out.total;
        if (managed_name(info.name)) {
            ++out.managed;
        }
        return {};
    });
    if (!walked) {
        out.error = walked.error().text;
    }
    return out;
}

// measure with user_quota off (or anything other than auto/required): statfs
// only. Corpus sets off, so quota is not consulted and quota_checked stays false.
struct Measured {
    uint64_t fs_avail = 0;
    bool quota_checked = false;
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
    if (cfg.user_quota == "auto" || cfg.user_quota == "required") {
        // Not the corpus path. Fail closed rather than claim quota_checked false
        // on a mount this slice did not inspect.
        out.error = "space check: user_quota=" + cfg.user_quota +
                    " is not read by this slice (status would mis-report quota_checked)";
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

int cmd_head(const EngineConfig &cfg) {
    auto head = read_head(cfg);
    if (!head) {
        write_fd(STDERR_FILENO, head.error() + "\n");
        return 1;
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
        return 1;
    }
    // ps dials the store even when no project is recorded (git_source.go).
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        write_fd(STDERR_FILENO, store.error().text + "\n");
        return 1;
    }
    auto walked = store->walk([&](const SnapInfo &) -> std::expected<void, SnapError> { return {}; });
    if (!walked) {
        write_fd(STDERR_FILENO, walked.error().text + "\n");
        return 1;
    }
    write_fd(STDOUT_FILENO, "PROJECT\tSTATE\tEPOCH\tPUBLISHED\tGENERATION\n");
    if (!names.empty()) {
        // A stored project row needs loadProject, git rev-parse and the kind's
        // generation. None of that is in this slice, and a guessed row would
        // not be the Go line. The corpus fixture has no project files.
        write_fd(STDERR_FILENO, "ps: a stored project row is not ported in this slice (" +
                                    std::to_string(names.size()) + " project file(s))\n");
        return 1;
    }
    auto markers = ovl::sys::stdfs::read_dir(join_path(cfg.state, "runtime"));
    if (markers) {
        for (const ovl::sys::stdfs::DirEntry &entry : *markers) {
            constexpr std::string_view kSuffix = ".up.json";
            if (!entry.ok() || entry.name.size() <= kSuffix.size() ||
                entry.name.compare(entry.name.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
                continue;
            }
            const std::string name = entry.name.substr(0, entry.name.size() - kSuffix.size());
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

    int admissions = 0;
    bool admissions_valid = false;
    if (atoi_file(join_path(cfg.state, "admissions"), admissions, admissions_valid)) {
        add(fields, "admissions_counter", json::Value::integer(admissions));
        add(fields, "admissions_counter_valid", json::Value::boolean(admissions_valid));
    }

    bool space_missing = false;
    const std::string space_body = read_file(join_path(cfg.state, "space.json"), &space_missing);
    // The published view may contain float64 fields (PSI). The corpus replaces
    // the whole "space" value, and this tree's JSON parser rejects fractions, so
    // the object status prints keeps only the integer fields it also copies out.
    if (!space_missing && !space_body.empty()) {
        auto parsed = json::parse(space_body);
        if (parsed && parsed->is_object()) {
            std::vector<std::pair<std::string, json::Value>> space_fields;
            if (const json::Value *limit = parsed->field("daemon_memory_max")) {
                space_fields.emplace_back("daemon_memory_max", *limit);
                add(fields, "memory_limit_bytes", *limit);
                if (const json::Value *current = parsed->field("daemon_memory_current")) {
                    space_fields.emplace_back("daemon_memory_current", *current);
                    add(fields, "memory_current_bytes", *current);
                } else {
                    add(fields, "memory_current_bytes", json::Value::null());
                }
            }
            add(fields, "space", sorted_object(std::move(space_fields)));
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
    add(fields, "records_transient", json::Value::integer(records.managed));

    bool snaps_ok = false;
    const int snaps = count_dir(join_path(cfg.root, "snapshots"), snaps_ok);
    if (snaps_ok) {
        add(fields, "backend_dirs", json::Value::integer(snaps));
    }
    const std::string lease_dir = join_path(cfg.state, "leases");
    bool leases_ok = false;
    const int lease_files = count_dir(lease_dir, leases_ok);
    add(fields, "leases_held", json::Value::string([&] {
            std::string joined;
            for (const std::string &name : leases_held(lease_dir)) {
                if (!joined.empty()) {
                    joined.push_back(',');
                }
                joined += name;
            }
            return joined;
        }()));
    if (leases_ok) {
        add(fields, "lease_files", json::Value::integer(lease_files));
    }

    const ReserveState reserve = read_reserve(join_path(cfg.state, ".reserve"));
    add(fields, "reserves", json::Value::array({reserve_json(reserve)}));
    add(fields, "repos_without_fsync", json::Value::string(""));
    std::string projects_error;
    const std::vector<std::string> names = project_names(cfg, projects_error);
    if (!projects_error.empty()) {
        add(fields, "broken_projects", json::Value::null());
        errs.emplace_back("broken_projects", json::Value::string(projects_error));
    } else if (as_json) {
        // No project file in the corpus fixture. A file that does not load is
        // not classified here: this slice does not call loadProject, so a
        // present file would be reported broken with that reason rather than
        // omitted.
        std::vector<std::pair<std::string, json::Value>> broken;
        for (const std::string &name : names) {
            broken.emplace_back(name, json::Value::string("ps: project load is not ported in this slice"));
        }
        add(fields, "broken_projects", sorted_object(std::move(broken)));
    } else {
        std::string joined;
        for (const std::string &name : names) {
            if (!joined.empty()) {
                joined += ", ";
            }
            joined += name + ": ps: project load is not ported in this slice";
        }
        add(fields, "broken_projects", json::Value::string(joined));
    }

    // quotaState always answers. The value is host-specific; the corpus replaces
    // it. This slice does not read mount options, so the sentence names that.
    add(fields, "quota", json::Value::string("not enforced, user_quota=" +
                                                 (cfg.user_quota.empty() ? std::string("unset") : cfg.user_quota)));
    // The breakdown group answers. Its body is host-specific and the corpus
    // replaces the whole value, so an empty array is the success mark.
    add(fields, "space_breakdown", json::Value::array({}));

    Measured measured = measure_space(cfg);
    if (!measured.error.empty()) {
        add(fields, "space_error", json::Value::string(measured.error));
    } else {
        add(fields, "fs_avail_bytes", u64_or_int(measured.fs_avail));
        add(fields, "quota_checked", json::Value::boolean(measured.quota_checked));
        add(fields, "admission_space", json::Value::string(admission_space(cfg, measured.fs_avail)));
    }
    add(fields, "errors", sorted_object(std::move(errs)));

    if (!as_json) {
        auto object = sorted_object(std::move(fields));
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
        return 0;
    }
    write_fd(STDOUT_FILENO, sorted_object(std::move(fields)).dump() + "\n");
    return 0;
}

// filepath.Dir: everything before the last slash, cleaned to "/" at the root;
// "." for a path with no slash (log_file is absolute in a valid config).
std::string dir_of(const std::string &path) {
    const auto slash = path.rfind('/');
    if (slash == std::string::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return path.substr(0, slash);
}

std::string errno_path_error(const std::string &op, const std::string &path, int error) {
    const std::string text = std::strerror(error);
    std::string shown = text;
    if (!shown.empty()) {
        shown[0] = static_cast<char>(std::tolower(shown[0]));
    }
    return op + " " + path + ": " + shown;
}

std::string usage_text() {
    return "usage: " + std::string(kProgramName) + " <command> [-config FILE] [flags]\n";
}

namespace {

// The dispatcher's unknown-command refusal (main.go:560-561, usageError): the
// message, then the whole usage text, both as the command's exit 2 writes them.
int usage_error(std::string_view message) {
    write_fd(STDERR_FILENO, std::string(message) + "\n" + usage_text());
    return control::kExitUsage;
}

} // namespace

// encoding/json with SetEscapeHTML(false), sorted object keys: what
// protocol_corpus_test.go's marshalCorpus writes for a re-marshaled record
// ("<", ">" and "&" stay literal; quotes, backslash, controls, U+2028 and
// U+2029 are escaped as Go escapes them).
void append_corpus_json(std::string &out, const json::Value &v) {
    auto quote = [&out](std::string_view s) {
        out.push_back('"');
        for (std::size_t i = 0; i < s.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(s[i]);
            if (c == '"' || c == '\\') {
                out.push_back('\\');
                out.push_back(static_cast<char>(c));
            } else if (c == '\n') {
                out += "\\n";
            } else if (c == '\r') {
                out += "\\r";
            } else if (c == '\t') {
                out += "\\t";
            } else if (c < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof buf, "\\u%04x", c);
                out += buf;
            } else if (c == 0xE2 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80 &&
                       (static_cast<unsigned char>(s[i + 2]) == 0xA8 ||
                        static_cast<unsigned char>(s[i + 2]) == 0xA9)) {
                out += static_cast<unsigned char>(s[i + 2]) == 0xA8 ? "\\u2028" : "\\u2029";
                i += 2;
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
        out.push_back('"');
    };
    switch (v.kind()) {
    case json::Value::Kind::Null:
        out += "null";
        return;
    case json::Value::Kind::Bool:
        out += v.boolean() ? "true" : "false";
        return;
    case json::Value::Kind::Int:
        out += v.number_text();
        return;
    case json::Value::Kind::String:
        quote(v.str());
        return;
    case json::Value::Kind::Array:
        out.push_back('[');
        for (std::size_t i = 0; i < v.array().size(); ++i) {
            if (i != 0) {
                out.push_back(',');
            }
            append_corpus_json(out, v.array()[i]);
        }
        out.push_back(']');
        return;
    case json::Value::Kind::Object: {
        auto fields = v.object();
        std::sort(fields.begin(), fields.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        out.push_back('{');
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (i != 0) {
                out.push_back(',');
            }
            quote(fields[i].first);
            out.push_back(':');
            append_corpus_json(out, fields[i].second);
        }
        out.push_back('}');
        return;
    }
    }
}

// config (daemon.go:105, main.go:475-476): showConfig with an empty project
// name, which is projectNames() then the stored project file of each. The
// corpus fixture's projects directory is empty, so the listing has no entry
// and nothing is printed. A named project (config -project P) and a non-empty
// listing both need the project file reader, which this slice does not have:
// the first is refused as an unknown flag would be (exit 2, usage text), the
// second on stderr so a wrong body cannot pass as the file's bytes.
int cmd_config(const EngineConfig &cfg, const std::vector<std::string> &args) {
    if (has_flag(args, "-project")) {
        return usage_error("unknown flag -project for config: this slice does not read a project file");
    }
    std::string list_error;
    const std::vector<std::string> names = project_names(cfg, list_error);
    if (!list_error.empty()) {
        write_fd(STDERR_FILENO, list_error + "\n");
        return control::kExitFailure;
    }
    for (const std::string &name : names) {
        write_fd(STDERR_FILENO, "# " + name + ": broken: config: project file " + name +
                                    " is not read by this slice\n");
    }
    return names.empty() ? 0 : control::kExitFailure;
}

// One audit record with its command line redacted, as redactRecord writes it
// (explain.go:397-418): an object is re-marshaled with sorted keys and no HTML
// escaping; a record's "argv" that is still a list becomes the one-line command
// summary; an "args" list becomes its argument count. The caller has already
// checked that the line parses.
std::string redact_record(const json::Value &record) {
    std::vector<std::pair<std::string, json::Value>> fields = record.object();
    auto command_summary = [](const std::vector<json::Value> &words) {
        std::string out = !words.empty() && words[0].kind() == json::Value::Kind::String ? words[0].str() : std::string();
        for (std::size_t i = 1; i < words.size(); ++i) {
            if (words[i].kind() == json::Value::Kind::String && words[i - 1].kind() == json::Value::Kind::String &&
                words[i - 1].str() == "-project") {
                out += " -project " + words[i].str();
                break;
            }
        }
        return out + " (" + std::to_string(words.empty() ? 0 : words.size() - 1) + " arguments; -full-argv shows them)";
    };
    for (auto &field : fields) {
        if (field.second.kind() != json::Value::Kind::Array) {
            continue;
        }
        if (field.first == "argv") {
            field.second = json::Value::string(command_summary(field.second.array()));
        } else if (field.first == "args") {
            field.second = json::Value::string("(" + std::to_string(field.second.array().size()) +
                                               " arguments; -full-argv shows them)");
        }
    }
    std::string out;
    append_corpus_json(out, json::Value::object(std::move(fields)));
    return out;
}

// logs ID (daemon.go:106, main.go:477-484): logsOfRequest without -full-argv,
// the audit records of one request and then its transcript.
int cmd_logs(const EngineConfig &cfg, const std::vector<std::string> &args) {
    constexpr std::string_view usage =
        "logs takes -project P (its last 200 records) or one request id (all its records and its transcript)";
    if (has_flag(args, "-full-argv")) {
        return usage_error("unknown flag -full-argv for logs: this slice shows the records redacted");
    }
    if (args.size() != 1) {
        return usage_error(usage);
    }
    const std::string &id = args[0];
    const bool is_id = id.size() == 12 && std::all_of(id.begin(), id.end(), [](char c) {
                           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                       });
    if (!is_id) {
        return usage_error(usage);
    }
    if (cfg.log_file.empty()) {
        write_fd(STDERR_FILENO, "the config has no log_file\n");
        return control::kExitFailure;
    }
    // readAudit (explain.go:223-270): the rotations oldest first, then the
    // live file. A rotation that is absent is skipped; the live file that
    // cannot be opened is the command's error. A record is a line that parses
    // as a JSON object.
    std::vector<std::string> paths;
    for (int i = std::max(cfg.log_keep, 0); i >= 1; --i) {
        paths.push_back(cfg.log_file + "." + std::to_string(i));
    }
    paths.push_back(cfg.log_file);
    std::vector<std::string> records;
    for (std::size_t index = 0; index < paths.size(); ++index) {
        const std::string &path = paths[index];
        const bool live = index + 1 == paths.size();
        bool missing = false;
        const std::string data = read_file(path, &missing);
        if (missing) {
            continue;
        }
        if (data.empty() && live) {
            auto meta = ovl::sys::stdfs::symlink_metadata(path);
            if (!meta) {
                write_fd(STDERR_FILENO, "read " + path + ": " + ovl::sys::stdfs::io_error_text(meta.error()) + "\n");
                return control::kExitFailure;
            }
        }
        std::size_t begin = 0;
        while (begin < data.size()) {
            const auto nl = data.find('\n', begin);
            std::string line = data.substr(begin, nl == std::string::npos ? std::string::npos : nl - begin);
            begin = nl == std::string::npos ? data.size() : nl + 1;
            if (!line.empty() && line.back() == '\r') {
                line.pop_back();
            }
            if (line.empty()) {
                continue;
            }
            auto parsed = json::parse(line);
            if (!parsed || !parsed->is_object()) {
                continue;
            }
            const json::Value *request = parsed->field("request");
            if (request != nullptr && request->kind() == json::Value::Kind::String && request->str() == id) {
                records.push_back(redact_record(*parsed));
            }
        }
    }
    const std::string transcript = join_path(join_path(dir_of(cfg.log_file), "requests"), id + ".log");
    bool transcript_missing = false;
    const std::string body = read_file(transcript, &transcript_missing);
    for (const std::string &line : records) {
        write_fd(STDOUT_FILENO, line + "\n");
    }
    if (!transcript_missing) {
        write_fd(STDOUT_FILENO, "# transcript " + transcript + "\n" + body);
        return 0;
    }
    if (records.empty()) {
        write_fd(STDERR_FILENO, "logs: no audit record of request " + id + " in " + cfg.log_file +
                                    " and no transcript (" + errno_path_error("open", transcript, ENOENT) + ")\n");
        return control::kExitFailure;
    }
    return 0;
}

} // namespace

// ---------------------------------------------------------------------------
// The request's logging session: main.go:436 dispatch, the deferred
// logger.Error of main.go:405-420, and setupLogging (ops.go:82-148) with the
// transcript of explain.go:51-165.
//
// The C++ stub child is the engine's first process of a daemon request. It
// prints the request banner, keeps the request's transcript (every byte its
// command writes to the client's stderr, also under <dir of log_file>/requests/
// <id>.log), and for a command that failed writes the one ERROR record the Go
// engine's deferred func writes, on the client's stderr as slog's TextHandler
// and in the audit log as slog's JSON handler. The audit file is opened (with
// the rotation the read-only helper would create anyway) only by that failure,
// so a command that succeeds leaves no file behind.

namespace {

// slog's TextHandler value: bare when every byte is 0x21..0x7E and none is '=',
// otherwise the JSON-quoted form (NEEDS_QUOTE in log/slog/handler.go).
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

std::string attr_text(const Attr &attr) {
    switch (attr.kind) {
    case Attr::Kind::String:
        return attr.text;
    case Attr::Kind::Int:
    case Attr::Kind::Duration: // int64 nanoseconds, as the JSON handler writes it
        return std::to_string(attr.i);
    case Attr::Kind::Uint:
        return std::to_string(attr.u);
    case Attr::Kind::Float:
        return json_float_text(attr.f);
    case Attr::Kind::Bool:
        return attr.b ? "true" : "false";
    case Attr::Kind::List:
        // slog.Any of a command line: []string quoted one by one, in brackets.
        break;
    }
    std::string out = "[";
    for (std::size_t i = 0; i < attr.list.size(); ++i) {
        if (i != 0) {
            out += ' ';
        }
        out += text_value(attr.list[i]);
    }
    return out + "]";
}

// time.RFC3339Nano of the wall clock, as slog's handlers stamp a record.
std::string now_rfc3339() {
    const auto clock = sysx::realtime_clock();
    return rfc3339_nano(clock.sec, static_cast<int32_t>(clock.nsec));
}

class RequestLog {
public:
    // CFG is absent only for a command this slice does not run; a request
    // without a config finds no log_file and keeps no transcript.
    RequestLog(const EngineConfig *cfg, std::string request_id, int pid)
        : cfg_(cfg), request_(std::move(request_id)), pid_(pid), invocation_(control::new_request_id()) {}

    ~RequestLog() { close(); }
    RequestLog(const RequestLog &) = delete;
    RequestLog &operator=(const RequestLog &) = delete;

    const std::string &invocation() const { return invocation_; }
    int pid() const { return pid_; }
    void set_op(std::string op) { op_ = std::move(op); }

    // setupLogging's topOfRequest branch: the id line comes before the
    // transcript exists, so a request that prints nothing else leaves no file.
    void banner() {
        if (sysx::get_env(control::kRequestQuietEnv) == "1") {
            return;
        }
        write_fd(STDERR_FILENO, std::string(kProgramName) + ": request " + request_ + " (explain: " +
                                    std::string(kProgramName) + " explain " + request_ + ")\n");
    }

    // transcript.write: opened by the first line (explain.go:71-98).
    void stderr_bytes(std::string_view bytes) {
        if (bytes.empty() || cfg_ == nullptr || cfg_->log_file.empty()) {
            return;
        }
        if (transcript_ < 0 && !transcript_failed_) {
            prune_transcripts();
            const std::string path = transcript_path();
            auto fd = open_rotating_path(path, cfg_->log_max_bytes, std::max(cfg_->log_keep, 0), kAuditLogMode,
                                         std::chrono::milliseconds{5000});
            if (!fd) {
                transcript_failed_ = true;
                error("request transcript unavailable",
                      {Attr::str("path", path), Attr::str("error", fd.error().text)});
                return;
            }
            transcript_ = fd->into_raw();
            written_ = 0;
        }
        if (transcript_ < 0) {
            return;
        }
        if (written_ + static_cast<int64_t>(bytes.size()) > cfg_->log_max_bytes) {
            dropped_ += static_cast<int64_t>(bytes.size());
            return;
        }
        std::fprintf(stderr, "DBG stderr_bytes n=%zu fd=%d written=%lld\n", bytes.size(), transcript_, (long long)written_);
        write_fd(transcript_, bytes);
        written_ += static_cast<int64_t>(bytes.size());
    }

    // logger.Error(message, attrs...) (main.go:415, ops.go:84, 117, 140): the
    // client's stderr in slog's text format, then the same record in the audit
    // log in slog's JSON format, with time, level, msg, the With attributes
    // (component, op, request, invocation, pid) and then the record's.
    void error(std::string_view message, const std::vector<Attr> &attrs) {
        const std::string when = now_rfc3339();
        const std::vector<Attr> base = {
            Attr::str("component", std::string(kProgramName)),
            Attr::str("op", op_),
            Attr::str("request", request_),
            Attr::str("invocation", invocation_),
            Attr::integer("pid", pid_),
        };
        std::string text = "time=" + text_value(when) + " level=ERROR msg=" + text_value(message);
        for (const Attr &attr : base) {
            text += " " + attr.key + "=" + text_value(attr_text(attr));
        }
        for (const Attr &attr : attrs) {
            text += " " + attr.key + "=" + text_value(attr_text(attr));
        }
        write_fd(STDERR_FILENO, text + "\n");
        if (cfg_ == nullptr || cfg_->log_file.empty()) {
            return;
        }
        std::string line = "{\"time\":" + slog_json_string(when) + ",\"level\":\"ERROR\",\"msg\":" +
                           slog_json_string(message);
        // A command line is argv.group in the audit log, not its words: the
        // JSON handler of a redactingHandler writes {"key","ref","command"} and
        // the full words to the service-only file beside it (argv.go:72-100).
        const std::string full_path = argv_file_path(cfg_->log_file);
        for (const Attr &attr : base) {
            line += ",\"" + attr.key + "\":" + slog_json_string(attr_text(attr));
        }
        for (const Attr &attr : attrs) {
            if (attr.kind == Attr::Kind::List && (attr.key == "argv" || attr.key == "args")) {
                const std::string ref = control::new_request_id();
                if (auto file = open_rotating_path(full_path, cfg_->log_max_bytes, std::max(cfg_->log_keep, 0),
                                                   kArgvFileMode, std::chrono::milliseconds{5000})) {
                    std::string full = "{\"argv\":[";
                    for (std::size_t i = 0; i < attr.list.size(); ++i) {
                        if (i != 0) {
                            full += ',';
                        }
                        full += argv_json_string(attr.list[i]);
                    }
                    full += "],\"key\":" + argv_json_string(attr.key) + ",\"ref\":" + argv_json_string(ref) +
                            ",\"request\":" + argv_json_string(request_) + ",\"time\":" + argv_json_string(when) +
                            "}\n";
                    write_fd(file->as_raw_fd(), full);
                }
                line += ",\"" + attr.key + "\":{\"command\":" + slog_json_string(attr_text(attr)) + ",\"ref\":" +
                        slog_json_string(ref) + "}";
                continue;
            }
            line += ",\"" + attr.key + "\":" + slog_json_string(attr_text(attr));
        }
        line += "}\n";
        auto fd = open_rotating_path(cfg_->log_file, cfg_->log_max_bytes, std::max(cfg_->log_keep, 0), kAuditLogMode,
                                     std::chrono::milliseconds{5000});
        if (!fd) {
            return;
        }
        write_fd(fd->as_raw_fd(), line);
    }

    // transcript.close: the unkept tail is counted on the file it belonged to.
    void close() {
        if (transcript_ < 0) {
            return;
        }
        if (dropped_ > 0) {
            write_fd(transcript_, std::string(kProgramName) + ": transcript ends here: " + std::to_string(dropped_) +
                                      " later bytes not kept (log_max_bytes=" + std::to_string(cfg_->log_max_bytes) +
                                      ")\n");
        }
        ::close(transcript_);
        transcript_ = -1;
        transcript_failed_ = true;
    }

private:
    std::string transcript_path() const {
        return join_path(join_path(dir_of(cfg_->log_file), "requests"), request_ + ".log");
    }

    // pruneTranscripts (explain.go:136-165): the oldest transcripts go while
    // they all exceed log_max_bytes * max(log_keep, 1) or maxTranscripts-1
    // files. A directory that cannot be read removes nothing.
    void prune_transcripts() {
        constexpr std::size_t kMaxTranscripts = 4096;
        const std::string dir = join_path(dir_of(cfg_->log_file), "requests");
        auto entries = ovl::sys::stdfs::read_dir(dir);
        if (!entries) {
            return;
        }
        struct File {
            std::string path;
            int64_t size = 0;
            int64_t sec = 0;
            int64_t nsec = 0;
            std::size_t order = 0;
        };
        std::vector<File> files;
        int64_t total = 0;
        constexpr std::string_view kSuffix = ".log";
        for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
            if (!entry.ok() || entry.name.size() <= kSuffix.size() ||
                entry.name.compare(entry.name.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
                continue;
            }
            File file;
            file.path = join_path(dir, entry.name);
            file.size = static_cast<int64_t>(entry.metadata->st_size);
            file.sec = static_cast<int64_t>(entry.metadata->st_mtim.tv_sec);
            file.nsec = static_cast<int64_t>(entry.metadata->st_mtim.tv_nsec);
            file.order = files.size();
            total += file.size;
            files.push_back(std::move(file));
        }
        std::sort(files.begin(), files.end(), [](const File &a, const File &b) {
            if (a.sec != b.sec) {
                return a.sec < b.sec;
            }
            if (a.nsec != b.nsec) {
                return a.nsec < b.nsec;
            }
            return a.order < b.order;
        });
        const int64_t limit = cfg_->log_max_bytes * static_cast<int64_t>(std::max(cfg_->log_keep, 1));
        std::size_t count = files.size();
        for (const File &file : files) {
            if (!(total > limit || count >= kMaxTranscripts)) {
                break;
            }
            if (::unlink(file.path.c_str()) == 0) {
                total -= file.size;
                --count;
            }
        }
    }

    const EngineConfig *cfg_ = nullptr;
    std::string request_;
    int pid_ = 0;
    std::string invocation_;
    std::string op_;
    int transcript_ = -1;
    bool transcript_failed_ = false;
    int64_t written_ = 0;
    int64_t dropped_ = 0;
};


// The process's session while its command runs; null outside request_main.
RequestLog *g_request_log = nullptr;

// SAVED is the client's stderr; STDERR_FILENO is a pipe a thread copies into
// it and into the transcript. -1 when the copy cannot be made: stderr then
// reaches the client unwatched.
int tee_stderr(int *read_end) {
    *read_end = -1;
    int pipe_fds[2] = {-1, -1};
    if (::pipe2(pipe_fds, O_CLOEXEC) != 0) {
        return -1;
    }
    const int saved = ::fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
    if (saved < 0) {
        ::close(pipe_fds[0]);
        ::close(pipe_fds[1]);
        return -1;
    }
    ::dup2(pipe_fds[1], STDERR_FILENO);
    ::close(pipe_fds[1]);
    *read_end = pipe_fds[0];
    return saved;
}

} // namespace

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
    // An unknown command is refused before the config is read (main.go:346-349).
    if (!domain_command(command)) {
        return usage_error("unknown command " + control::go_quote(command));
    }
    auto cfg = load_config(sysx::get_env(kConfigEnv));
    if (!cfg) {
        // Outside a request session, so no record and no transcript: this is
        // the stub child's own message, as it was before the banner.
        write_fd(STDERR_FILENO, cfg.error() + "\n");
        return 1;
    }
    RequestLog log(&*cfg, sysx::get_env(control::kRequestEnv), sysx::get_pid());
    log.set_op(command);
    g_request_log = &log;
    log.banner();
    int tee_read = -1;
    const int client_stderr = tee_stderr(&tee_read);
    std::thread copy;
    if (tee_read >= 0) {
        copy = std::thread([&log, tee_read, client_stderr] {
            char buf[4096];
            for (;;) {
                const ssize_t n = ::read(tee_read, buf, sizeof buf);
                if (n < 0 && errno == EINTR) {
                    continue;
                }
                if (n <= 0) {
                    break;
                }
                const std::string_view bytes(buf, static_cast<std::size_t>(n));
                log.stderr_bytes(bytes);
                write_fd(client_stderr, bytes);
            }
            // Not closed here: RequestLog owns the number until its close(),
            // and a close in this thread would free it for some other open to
            // take before the session writes its last line.
        });
    }
    int code = control::kExitFailure;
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
    }
    // The client's stderr is the command's again, so the copy ends on exactly
    // the bytes the command wrote.
    if (copy.joinable()) {
        ::fflush(stderr);
        ::dup2(client_stderr, STDERR_FILENO);
        ::close(client_stderr);
        copy.join();
    }
    log.close();
    g_request_log = nullptr;
    return code;
}

bool domain_command(std::string_view name) {
    return name == "status" || name == "ps" || name == "list" || name == "head" || name == "config" || name == "logs";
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
    EngineConfig cfg;
    cfg.path = std::move(path);
    cfg.root = json_string(parsed->field("root"));
    cfg.socket = json_string(parsed->field("socket"));
    cfg.state = json_string(parsed->field("state"));
    cfg.view = json_string(parsed->field("view"));
    cfg.projects = json_string(parsed->field("projects"));
    cfg.log_file = json_string(parsed->field("log_file"));
    // validate() refuses log_keep < 1 and log_max_bytes < 4096, so a config
    // this slice accepts carries both; a file without them (which the engine
    // refuses) gets init's defaults, never a zero bound that drops every byte.
    cfg.log_keep = static_cast<int>(json_int(parsed->field("log_keep"), kDefaultLogKeep));
    cfg.log_max_bytes = json_int(parsed->field("log_max_bytes"), kDefaultLogMaxBytes);
    cfg.user_quota = json_string(parsed->field("user_quota"));
    const int64_t min_free = json_int(parsed->field("min_free_bytes"), 0);
    const int64_t max_backend = json_int(parsed->field("max_backend_bytes"), 0);
    if (min_free < 0 || max_backend < 0) {
        return std::unexpected("commands: config " + cfg.path + ": min_free_bytes and max_backend_bytes must be >= 0");
    }
    cfg.min_free_bytes = static_cast<uint64_t>(min_free);
    cfg.max_backend_bytes = static_cast<uint64_t>(max_backend);
    if (cfg.root.empty() || cfg.state.empty() || cfg.socket.empty() || cfg.view.empty()) {
        return std::unexpected("commands: config " + cfg.path + " is missing root, socket, state or view");
    }
    return cfg;
}

std::expected<void, std::string> prepare_serving(const EngineConfig &cfg) {
    if (auto made = mkdir_all_0700(cfg.state); !made) {
        return std::unexpected("commands: create state: " + made.error().to_string());
    }
    if (auto made = mkdir_all_0700(join_path(cfg.state, "leases")); !made) {
        return std::unexpected("commands: create leases: " + made.error().to_string());
    }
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
    fill_spares(join_path(cfg.state, std::string(kReserveDirName)));
    auto store = SnapshotStore::open_shared(cfg.root);
    if (!store) {
        return std::unexpected("commands: open snapshot store: " + store.error().text);
    }
    store->close();
    // status copies daemon_memory_max out of this file and prints the object as
    // "space". The sampler's full view (space_view) also carries float64 PSI
    // fields, which this tree's JSON parser refuses, so the object written here
    // is the integer fields status reads. The corpus replaces the whole value.
    const std::string space = "{\"daemon_memory_current\":0,\"daemon_memory_max\":0}\n";
    if (auto wrote = atomic_write(join_path(cfg.state, "space.json"), space); !wrote) {
        return std::unexpected("commands: write space.json: " + wrote.error().to_string());
    }
    return {};
}

} // namespace ws::commands

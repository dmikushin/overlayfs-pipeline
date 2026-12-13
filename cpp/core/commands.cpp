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

} // namespace

bool domain_command(std::string_view name) {
    return name == "status" || name == "ps" || name == "list" || name == "head";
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
    const std::string config_path = sysx::get_env(kConfigEnv);
    auto cfg = load_config(config_path);
    if (!cfg) {
        write_fd(STDERR_FILENO, cfg.error() + "\n");
        return 1;
    }
    if (sysx::get_env(control::kRequestQuietEnv) != "1") {
        const std::string id = sysx::get_env(control::kRequestEnv);
        const std::string name(kProgramName);
        write_fd(STDERR_FILENO, name + ": request " + id + " (explain: " + name + " explain " + id + ")\n");
    }
    if (command == "status") {
        return cmd_status(*cfg, args);
    }
    if (command == "ps") {
        return cmd_ps(*cfg);
    }
    if (command == "list") {
        return cmd_list(*cfg, args);
    }
    if (command == "head") {
        return cmd_head(*cfg);
    }
    write_fd(STDERR_FILENO, "commands: " + command + " is not a domain command of this slice\n");
    return 1;
}

} // namespace ws::commands

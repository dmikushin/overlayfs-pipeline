// SPDX-License-Identifier: GPL-2.0-or-later
//
// See commands.hpp. The request child is this process: stdout and stderr are
// the descriptors the client sent, and the exit code is the reply's exit.

#include "core/commands.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "core/audit.hpp"
#include "core/control_protocol.hpp"
#include "core/git_source.hpp"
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
// exitUsage and exitFailure of main.go: a refusal this program states is a
// usage error (exit 2); anything else that fails is exit 1.
constexpr int kExitUsage = 2;
constexpr int kExitFailure = 1;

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

// projectNames lists the stored project records by name. project.go
// filepath.Glob(projects/*.json) does not sort; this port does, so status's
// broken list and ps's rows keep one order for one set of files.
std::vector<std::string> project_names(const EngineConfig &cfg, std::string &error);

/// A stored project record as loadProject reads it: the state fields ps
/// shows, and the accepted project file.
struct ProjectRecord {
    std::string name;
    std::string repo;
    std::string file;
    std::string path;
    int64_t epoch = 0;
    bool down = false;
    std::string kind;
};

/// A project file this reader accepts (parseProjectFile's known fields).
struct ProjectFile {
    int version = 0;
    std::string project;
    std::string path;
    std::string restart = "unless-stopped";
    bool has_folder = false;
};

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
std::string quota_state(const EngineConfig &cfg);
/// loadProject: the record and its file, or the load error in Go's text.
std::string git_text(const std::string &dir, const std::vector<std::string> &args);
std::string project_generation(const ProjectRecord &record,
                               const std::vector<std::pair<std::string, SnapKind>> &records);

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

/// quotaState (durable.go): status's one-line account of the store's user
/// quota. user_quota=required is not ported (quotactl is not in this slice):
/// that path is spent by space_error before quota is asked, so it never
/// reaches here.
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
    // Go reads userQuota(cfg.Root) here and prints "<N> GiB", or the sentence
    // naming the uid and the setquota the unit runs. quotactl is not ported.
    return "unknown, the user quota on " + *target + " cannot be read: user_quota limits are not read by this slice";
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

/// The Go name a malformed record is refused with: the value's Go type.
std::string json_kind_name(const json::Value *v) {
    if (v == nullptr) {
        return "null";
    }
    switch (v->kind()) {
    case json::Value::Kind::Null:
        return "null";
    case json::Value::Kind::Bool:
        return "bool";
    case json::Value::Kind::Int:
        return "number";
    case json::Value::Kind::String:
        return "string";
    case json::Value::Kind::Array:
        return "[]interface {}";
    case json::Value::Kind::Object:
        return "map[string]interface {}";
    }
    return "null";
}

/// clipClient (argv.go): a value a refusal quotes, cut at 64 bytes.
std::string clip_client(std::string_view text) {
    constexpr std::size_t kClip = 64;
    if (text.size() <= kClip) {
        return std::string(text);
    }
    return std::string(text.substr(0, kClip)) + "...(" + std::to_string(text.size() - kClip) + " more bytes)";
}

/// projectName (project.go): a-z, 0-9 and '-', not starting with '-'.
bool project_name_ok(std::string_view name) {
    if (name.empty() || name.size() > 64 || name[0] == '-') {
        return false;
    }
    for (char c : name) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
    }
    return true;
}

std::string project_name_rule() {
    return "^[a-z0-9][a-z0-9-]{0,63}$ (a-z, 0-9 and '-', at most 64 characters)";
}

/// utf8.ToValidUTF8(s, "\uFFFD").
std::string to_valid_utf8(std::string_view s) {
    std::string out;
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        std::size_t width = 1;
        if (c >= 0xC2 && c <= 0xDF) {
            width = 2;
        } else if (c >= 0xE0 && c <= 0xEF) {
            width = 3;
        } else if (c >= 0xF0 && c <= 0xF4) {
            width = 4;
        }
        bool valid = c < 0x80;
        if (!valid && width > 1 && i + width <= s.size()) {
            valid = true;
            for (std::size_t k = 1; k < width; ++k) {
                if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) {
                    valid = false;
                    break;
                }
            }
        }
        if (valid) {
            out.append(s.substr(i, width));
            i += width;
        } else {
            out += "\xEF\xBF\xBD";
            ++i;
        }
    }
    return out;
}

/// jsonSize (project.go): the bytes S takes inside a JSON string,
/// encoding/json's escaping of <, > and & included.
std::size_t json_size(std::string_view s) {
    std::string quoted = json::Value::string(std::string(s)).dump();
    return quoted.size() >= 2 ? quoted.size() - 2 : 0;
}

/// cutJSON (project.go): the longest prefix of S, cut on a rune boundary,
/// whose jsonSize is at most N.
std::string cut_json(std::string_view s, std::size_t n) {
    const std::string valid = to_valid_utf8(s);
    std::size_t size = 0;
    for (std::size_t i = 0; i < valid.size();) {
        const unsigned char c = static_cast<unsigned char>(valid[i]);
        std::size_t width = 1;
        if (c >= 0xF0) {
            width = 4;
        } else if (c >= 0xE0) {
            width = 3;
        } else if (c >= 0xC0) {
            width = 2;
        }
        size += json_size(valid.substr(i, width));
        if (size > n) {
            return valid.substr(0, i);
        }
        i += width;
    }
    return valid;
}

/// joinProblems (project.go): the client's problems bounded by count and by
/// the bytes they take as JSON.
std::string join_problems(const std::vector<std::string> &problems) {
    constexpr std::size_t kMaxProblems = 10;
    constexpr std::size_t kProblemsBudget = 730;
    std::string b;
    std::size_t size = 0;
    std::size_t listed = 0;
    for (std::string p : problems) {
        std::size_t cost = json_size(p);
        if (listed > 0) {
            cost += 2; // "; "
        }
        if (listed == kMaxProblems || (listed > 0 && size + cost > kProblemsBudget)) {
            break;
        }
        if (listed > 0) {
            b += "; ";
        } else if (cost > kProblemsBudget) {
            p = cut_json(p, kProblemsBudget - std::string("...(cut)").size()) + "...(cut)";
            cost = json_size(p);
        }
        b += p;
        size += cost;
        ++listed;
    }
    if (problems.size() > listed) {
        b += "; and " + std::to_string(problems.size() - listed) + " more";
    }
    return b;
}

/// filepath.IsAbs and filepath.Clean (lexical): an absolute path with no
/// "..", "." or doubled separators.
bool absolute_canonical(std::string_view path) {
    if (path.size() < 2 || path.front() != '/') {
        return false;
    }
    std::vector<std::string> parts;
    std::string cur;
    for (char c : path) {
        if (c == '/') {
            if (!cur.empty() && cur != ".") {
                if (cur == "..") {
                    if (!parts.empty()) {
                        parts.pop_back();
                    }
                } else {
                    parts.push_back(cur);
                }
            }
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty() && cur != ".") {
        if (cur == "..") {
            if (!parts.empty()) {
                parts.pop_back();
            }
        } else {
            parts.push_back(cur);
        }
    }
    std::string clean;
    for (const std::string &part : parts) {
        clean += "/" + part;
    }
    if (clean.empty()) {
        clean = "/";
    }
    return clean == path;
}

bool overlaps_dir(std::string_view a, std::string_view b) {
    if (a == b) {
        return true;
    }
    auto inside = [](std::string_view p, std::string_view dir) {
        return p.size() > dir.size() && p.starts_with(dir) && p[dir.size()] == '/';
    };
    return inside(a, b) || inside(b, a);
}

/// A path filepath.Dir gives back for the pipeline's own directories.
std::string directory_of(std::string_view path) {
    const auto slash = path.rfind('/');
    if (slash == std::string::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return std::string(path.substr(0, slash));
}

/// parseSize (project.go): 64G, 512M, 1024K or a plain byte count.
void parse_size(std::string_view text, std::vector<std::string> &problems) {
    std::string digits(text);
    uint64_t multiplier = 1;
    if (!digits.empty()) {
        const char unit = digits.back();
        if (unit == 'K') {
            multiplier = 1ULL << 10;
        } else if (unit == 'M') {
            multiplier = 1ULL << 20;
        } else if (unit == 'G') {
            multiplier = 1ULL << 30;
        } else if (unit == 'T') {
            multiplier = 1ULL << 40;
        }
        if (multiplier != 1) {
            digits.pop_back();
        }
    }
    bool ok = !digits.empty() && digits.find_first_not_of("0123456789") == std::string::npos;
    uint64_t value = 0;
    if (ok) {
        const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), value);
        ok = parsed.ec == std::errc{} && parsed.ptr == digits.data() + digits.size();
    }
    if (!ok || value == 0) {
        problems.push_back("size \"" + clip_client(text) + "\" must be a positive number with an optional K, M, G or T");
    }
}

/// The problems pathProblems reports for one path the project file names.
void path_problems(const EngineConfig &cfg, const std::string &key, const std::string &dir,
                   std::vector<std::string> &problems) {
    // project.go pathProblems: a path under no prefix is refused with this
    // one sentence and the overlap check is not asked.
    bool under = false;
    for (const std::string &prefix : cfg.project_paths) {
        if (dir.starts_with(prefix + "/")) {
            under = true;
            break;
        }
    }
    if (!under) {
        std::string listed;
        for (const std::string &prefix : cfg.project_paths) {
            if (!listed.empty()) {
                listed.push_back(' ');
            }
            listed += prefix;
        }
        problems.push_back(key + " \"" + clip_client(dir) + "\" is not under an allowed prefix (config project_paths: " +
                           listed + ")");
        return;
    }
    std::vector<std::string> own{cfg.root, cfg.state, cfg.view, cfg.projects};
    if (!cfg.socket.empty()) {
        own.push_back(directory_of(cfg.socket));
    }
    if (!cfg.log_file.empty()) {
        own.push_back(directory_of(cfg.log_file));
    }
    for (const std::string &dir_own : own) {
        if (!dir_own.empty() && dir_own != "." && overlaps_dir(dir, dir_own)) {
            problems.push_back(key + " \"" + clip_client(dir) + "\" overlaps the pipeline's directory " + dir_own);
        }
    }
}

/// parseProjectFile: the decoder with KnownFields(true) (an unknown key is
/// "yaml: unmarshal errors:", one line per key) and the checks Go runs after
/// it. Only the keys this reader needs are kept (version, project, path,
/// restart, folder.lease_idle_seconds, folder.max_upper_bytes,
/// folder.trash_max_bytes, folder.build_dirs); every other known key is
/// still accepted, and a top-level failure keeps its own decoded value
/// quiet. parse_project_file
std::expected<ProjectFile, std::string> parse_project_file(const EngineConfig &cfg, std::string_view data) {
    struct Line {
        int indent = 0;
        std::string text;
    };
    std::vector<Line> lines;
    {
        std::size_t i = 0;
        while (i < data.size()) {
            const auto nl = data.find('\n', i);
            const std::string_view raw = data.substr(i, nl == std::string_view::npos ? std::string_view::npos : nl - i);
            i = nl == std::string_view::npos ? data.size() : nl + 1;
            int indent = 0;
            while (indent < static_cast<int>(raw.size()) && raw[static_cast<std::size_t>(indent)] == ' ') {
                ++indent;
            }
            std::string_view text = raw.substr(static_cast<std::size_t>(indent));
            // A comment, or a line that is only whitespace.
            bool quote = false;
            char q = 0;
            for (std::size_t k = 0; k < text.size(); ++k) {
                const char c = text[k];
                if (!quote && (c == '"' || c == '\'')) {
                    quote = true;
                    q = c;
                    continue;
                }
                if (quote && c == q) {
                    quote = false;
                    continue;
                }
                if (!quote && c == '#') {
                    text = text.substr(0, k);
                    break;
                }
            }
            while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
                text.remove_suffix(1);
            }
            if (text.empty()) {
                continue;
            }
            lines.push_back(Line{indent, std::string(text)});
        }
    }
    auto unquote = [](std::string value) {
        if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
                                  (value.front() == '\'' && value.back() == '\''))) {
            return value.substr(1, value.size() - 2);
        }
        return value;
    };
    auto scalar = [&](const std::string &text) {
        const auto colon = text.find(':');
        std::string value = colon == std::string::npos ? std::string() : text.substr(colon + 1);
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
            value.erase(value.begin());
        }
        return unquote(value);
    };
    std::vector<std::string> unknown;
    std::vector<std::string> problems;
    int version = 0;
    std::string project;
    std::string path;
    std::string restart;
    bool saw_restart = false;
    struct Folder {
        bool present = false;
        std::string max_upper_bytes;
        std::string trash_max_bytes;
        std::vector<std::string> build_dirs;
        std::vector<std::string> list_keys;
        bool lease_idle_negative = false;
    } folder;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].indent != 0) {
            // An indented line under nothing this reader knows: the decoder
            // refuses the section it belongs to, named above.
            continue;
        }
        const auto colon = lines[i].text.find(':');
        if (colon == std::string::npos) {
            return std::unexpected("project file: yaml: line " + std::to_string(i + 1) + ": could not find expected ':'");
        }
        const std::string key = lines[i].text.substr(0, colon);
        const std::string value = scalar(lines[i].text);
        if (key == "version") {
            const auto parsed = std::from_chars(value.data(), value.data() + value.size(), version);
            if (value.empty() || parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size()) {
                unknown.push_back(key); // a version that is not a number does not decode
            }
        } else if (key == "project") {
            project = value;
        } else if (key == "path") {
            path = value;
        } else if (key == "restart") {
            restart = value;
            saw_restart = true;
        } else if (key == "folder") {
            if (!value.empty()) {
                return std::unexpected("project file: yaml: unmarshal errors:\n  line " + std::to_string(i + 1) +
                                       ": cannot unmarshal !!str `" + clip_client(value) + "` into engine.folderSpec");
            }
            folder.present = true;
            for (++i; i < lines.size() && lines[i].indent > 0; ++i) {
                const std::string &text = lines[i].text;
                if (text.starts_with("- ")) {
                    const std::string item = scalar(text.substr(2));
                    if (std::find(folder.list_keys.begin(), folder.list_keys.end(), "build_dirs") !=
                        folder.list_keys.end()) {
                        folder.build_dirs.push_back(item);
                    }
                    continue;
                }
                const auto inner = lines[i].text.find(':');
                if (inner == std::string::npos) {
                    return std::unexpected("project file: yaml: line " + std::to_string(i + 1) +
                                           ": could not find expected ':'");
                }
                const std::string ikey = lines[i].text.substr(0, inner);
                const std::string ivalue = scalar(lines[i].text);
                if (ikey == "build_dirs") {
                    if (ivalue == "[]") {
                        continue;
                    }
                    if (!ivalue.empty() && ivalue.front() == '[') {
                        folder.build_dirs.push_back(ivalue);
                        continue;
                    }
                    folder.list_keys.push_back("build_dirs");
                } else if (ikey == "max_upper_bytes") {
                    folder.max_upper_bytes = ivalue;
                } else if (ikey == "trash_max_bytes") {
                    folder.trash_max_bytes = ivalue;
                } else if (ikey == "lease_idle_seconds") {
                    double number = 0;
                    const auto parsed = std::from_chars(ivalue.data(), ivalue.data() + ivalue.size(), number);
                    folder.lease_idle_negative =
                        parsed.ec == std::errc{} && parsed.ptr == ivalue.data() + ivalue.size() && number < 0;
                }
            }
            --i;
        } else if (key == "version" || key == "worktree" || key == "sandbox" || key == "landing") {
            // known to the decoder or not, handled above
        } else {
            // Every other top-level key of the project file is a field of the
            // Go struct this reader does not keep; the decoder accepts it
            // when it is one, and names it when it is not. The set the Go
            // struct declares is checked once per key reached here.
            static const std::set<std::string> kKnown{
                "name", "source", "remote", "branch", "module", "modules", "folders", "env", "labels", "depends",
                "mount", "network", "cpu", "memory", "command", "entrypoint", "publish", "verify", "hooks", "secrets",
                "volumes", "ports", "resources", "limits", "cache", "ignored", "ignored_work", "idle_reap_hours",
                "lease_idle_seconds", "max_upper_bytes", "trash_max_bytes", "build_dirs", "root", "owner", "kind",
                "description", "service"};
            if (kKnown.find(key) == kKnown.end()) {
                unknown.push_back(key);
                if (value.empty()) {
                    while (i + 1 < lines.size() && lines[i + 1].indent > 0) {
                        ++i;
                    }
                }
            }
        }
    }
    if (!unknown.empty()) {
        std::string text = "project file: yaml: unmarshal errors:";
        for (const std::string &key : unknown) {
            text += "\n  line 1: field " + key + " not found";
        }
        return std::unexpected(text);
    }
    ProjectFile file;
    file.version = version;
    file.project = project;
    file.path = path;
    if (!saw_restart) {
        file.restart = "unless-stopped";
    } else {
        file.restart = restart;
    }
    file.has_folder = folder.present;
    if (file.version != 1) {
        problems.push_back("version must be 1, got " + std::to_string(file.version));
    }
    if (!restart.empty() && restart != "no" && restart != "unless-stopped") {
        problems.push_back("restart must be no or unless-stopped, got \"" + clip_client(restart) + "\"");
    }
    if (!project_name_ok(file.project)) {
        problems.push_back("project \"" + clip_client(file.project) + "\" must match " + project_name_rule());
    }
    for (const char *prefix : {"flat-", "build-", "ckpt-", "arch-", "rest-"}) {
        if (file.project.starts_with(prefix)) {
            problems.push_back("project \"" + clip_client(file.project) + "\" starts with " + std::string(prefix) +
                               ", a reserved snapshot prefix");
        }
    }
    if (folder.present) {
        if (folder.lease_idle_negative) {
            problems.push_back("folder.lease_idle_seconds must be >= 0, got -1");
        }
        if (!folder.max_upper_bytes.empty()) {
            std::vector<std::string> size_problems;
            parse_size(folder.max_upper_bytes, size_problems);
            for (const std::string &p : size_problems) {
                problems.push_back("folder.max_upper_bytes: " + p);
            }
        }
        if (!folder.trash_max_bytes.empty()) {
            std::vector<std::string> size_problems;
            parse_size(folder.trash_max_bytes, size_problems);
            for (const std::string &p : size_problems) {
                problems.push_back("folder.trash_max_bytes: " + p);
            }
        }
        for (const std::string &d : folder.build_dirs) {
            const bool bad = d.empty() || d == "." || d.front() == '/' || d == ".." || d.starts_with("../") ||
                             d.find(':') != std::string::npos || d.find(',') != std::string::npos;
            if (bad) {
                problems.push_back("folder.build_dirs entry \"" + clip_client(d) +
                                   "\" must be a clean relative path inside the tree (not the root, no \"..\", \":\" or \",\")");
            }
        }
    }
    if (!file.path.empty()) {
        if (!absolute_canonical(file.path)) {
            problems.push_back("path \"" + clip_client(file.path) + "\" must be an absolute canonical path");
        } else {
            path_problems(cfg, "path", file.path, problems);
        }
    }
    if (!problems.empty()) {
        return std::unexpected("project file: " + join_problems(problems));
    }
    return file;
}

/// loadProject (project.go): the record and the file it holds, or the load
/// error in the text ps and status name.
std::expected<ProjectRecord, std::string> load_project(const EngineConfig &cfg, const std::string &name) {
    if (cfg.projects.empty()) {
        return std::unexpected("config " + cfg.path + " has no projects directory");
    }
    if (!project_name_ok(name)) {
        return std::unexpected("project name \"" + clip_client(name) + "\" must match " + project_name_rule());
    }
    ProjectRecord record;
    record.name = name;
    record.repo = join_path(cfg.projects, name + ".git");
    const std::string record_path = join_path(cfg.projects, name + ".json");
    bool missing = false;
    const std::string data = read_file(record_path, &missing);
    if (missing) {
        return std::unexpected("project " + name + " does not exist on this service");
    }
    auto parsed = json::parse(data);
    if (!parsed) {
        // encoding/json stops at the first syntax error: the record does not
        // parse, and the sentence is its own.
        return std::unexpected("project " + name + ": parse its record: " + parsed.error());
    }
    // A Go struct field of the wrong JSON type refuses: "json: cannot
    // unmarshal <kind> into Go struct field projectState.<field> of type
    // <type>".
    auto wrong_type = [&](const json::Value *v, const char *field, const char *type) {
        return std::unexpected("project " + name + ": parse its record: json: cannot unmarshal " +
                               json_kind_name(v) + " into Go struct field projectState." + std::string(field) +
                               " of type " + std::string(type));
    };
    if (!parsed->is_object()) {
        return wrong_type(&*parsed, "File", "string");
    }
    const json::Value *file = parsed->field("file");
    if (file != nullptr && file->kind() != json::Value::Kind::String) {
        return wrong_type(file, "File", "string");
    }
    record.file = file != nullptr ? file->str() : std::string();
    if (const json::Value *epoch = parsed->field("epoch"); epoch != nullptr && epoch->kind() != json::Value::Kind::Null) {
        if (epoch->kind() != json::Value::Kind::Int) {
            return wrong_type(epoch, "Epoch", "int");
        }
        record.epoch = epoch->integer();
    }
    if (const json::Value *down = parsed->field("down"); down != nullptr && down->kind() != json::Value::Kind::Null) {
        if (down->kind() != json::Value::Kind::Bool) {
            return wrong_type(down, "Down", "bool");
        }
        record.down = down->boolean();
    }
    if (const json::Value *kind = parsed->field("kind"); kind != nullptr && kind->kind() != json::Value::Kind::Null) {
        if (kind->kind() != json::Value::Kind::String) {
            return wrong_type(kind, "Kind", "string");
        }
        record.kind = kind->str();
    }
    auto file_parsed = parse_project_file(cfg, record.file);
    if (!file_parsed) {
        return std::unexpected("stored file of project " + name + ": " + file_parsed.error());
    }
    record.path = file_parsed->path;
    return record;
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
std::string project_generation(const ProjectRecord &record, const std::vector<std::pair<std::string, SnapKind>> &records) {
    if (record.kind == "overlay") {
        // The overlay kind's Generation is not ported; its line reports "".
        return {};
    }
    auto verify = git_in_dir(record.repo, {"rev-parse", "--verify", "--quiet", std::string(kPublishedRef)});
    if (!verify) {
        return {};
    }
    auto history = git_in_dir(record.repo, {"rev-list", "--first-parent", "--max-count=256", std::string(kPublishedRef), "--"});
    if (!history) {
        return {};
    }
    const std::string prefix = record.name + "." + std::to_string(record.epoch) + ".git-";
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
    line += "\" component=" + name + " op=" + std::string(command) +
            " request=" + sysx::get_env(control::kRequestEnv) + " pid=" + std::to_string(sysx::get_pid()) +
            " exit=" + std::to_string(code) + "\n";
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
    for (const std::string &name : names) {
        ProjectRecord record;
        std::string broken;
        if (auto loaded = load_project(cfg, name); !loaded) {
            broken = loaded.error();
        } else {
            record = std::move(*loaded);
        }
        if (!broken.empty()) {
            // git_source.go ps: a stored project whose record or file does not
            // load is its own line, named with the error, and ps still exits 0.
            write_fd(STDOUT_FILENO, name + "\tbroken: " + one_line(broken) + "\n");
            continue;
        }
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
        const std::string published = git_text(join_path(cfg.projects, name + ".git"), {"rev-parse", "--verify", std::string(kPublishedRef)});
        const std::string generation = project_generation(record, records);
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

    // last_sweep (status.go readStatusState): the maintenance stamp's mtime,
    // or the deferred marker's when that is later.
    {
        auto stamp = ovl::sys::stdfs::symlink_metadata(join_path(cfg.state, "maintenance.stamp"));
        std::string last_sweep;
        bool have_stamp = false;
        int64_t stamp_sec = 0;
        if (stamp) {
            stamp_sec = stamp->st_mtim.tv_sec;
            have_stamp = true;
            last_sweep = utc_rfc3339(stamp_sec);
        }
        auto deferred = ovl::sys::stdfs::symlink_metadata(join_path(cfg.state, "maintenance.deferred"));
        if (deferred && (!have_stamp || deferred->st_mtim.tv_sec > stamp_sec)) {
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
    // status.go: records_<kind> is the count of one Kind, lowercased.
    for (const auto &[kind, count] : records.kinds) {
        add(fields, "records_" + kind, json::Value::integer(count));
    }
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
    // brokenProjects (project.go): every stored project that does not load,
    // with its error. A record that is gone meanwhile (purged) is not broken.
    std::map<std::string, std::string> broken;
    if (projects_error.empty()) {
        for (const std::string &name : names) {
            auto loaded = load_project(cfg, name);
            if (!loaded) {
                if (loaded.error().starts_with("project " + name + " does not exist on this service")) {
                    continue;
                }
                broken.emplace(name, one_line(loaded.error()));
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
        add(fields, "admission_space", json::Value::string(admission_space(cfg, measured.fs_avail)));
    }
    add(fields, "errors", sorted_object(std::move(errs)));

    if (!as_json) {
        // status.go's text form: one key=value per line, sorted, then the
        // reserve pool's lines and the breakdown's.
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
        write_fd(STDOUT_FILENO, reserve_text(reserve) + "\n");
        write_fd(STDOUT_FILENO, print_space(breakdown));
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
    if (const json::Value *paths = parsed->field("project_paths");
        paths != nullptr && paths->kind() == json::Value::Kind::Array) {
        for (const json::Value &item : paths->array()) {
            if (item.kind() == json::Value::Kind::String) {
                cfg.project_paths.push_back(item.str());
            }
        }
    }
    cfg.log_max_bytes = static_cast<uint64_t>(json_int(parsed->field("log_max_bytes"), 0));
    cfg.log_keep = static_cast<uint64_t>(json_int(parsed->field("log_keep"), 0));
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

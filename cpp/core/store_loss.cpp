// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine/storeloss.go writeStoreID through recoverStore, and
// appendLoss / readLosses. The kill points keep Go's variables: storeKillPoint
// reads STORE_KILL_AT (die_store), killPoint reads KILL_AT (WS_KILL_POINT).

#include "core/store_loss.hpp"

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <random>
#include <string>

#include "core/json_go.hpp"
#include "core/killpoint.hpp"
#include "core/sysx.hpp"
#include "sys/fs.hpp"
#include "sys/io.hpp"
#include "sys/stdfs.hpp"

namespace ws {
namespace {

struct Fail {
    int errno_value = 0;
    std::string text;
    template <typename T>
    operator std::expected<T, IoError>() const {
        return std::unexpected(IoError{errno_value, text});
    }
};

Fail fail(int errno_value, std::string text = {}) { return Fail{errno_value, std::move(text)}; }

Fail wrap(const IoError &err, std::string prefix) {
    std::string text = std::move(prefix);
    text.append(err.to_string());
    return fail(err.errno_value, std::move(text));
}

std::string join_path(std::string_view dir, std::string_view name) {
    if (dir.empty()) {
        return std::string(name);
    }
    std::string out(dir);
    if (out.back() != '/') {
        out.push_back('/');
    }
    out.append(name);
    return out;
}

// Go's os.MkdirAll(dir, 0700). create_dir_all uses 0777, which is not this mode.
std::expected<void, IoError> mkdir_all_0700(const std::string &path) {
    if (path.empty() || path == ".") {
        return {};
    }
    for (std::size_t i = 1; i <= path.size(); ++i) {
        if (i != path.size() && path[i] != '/') {
            continue;
        }
        if (i == 1 && path[0] == '/') {
            continue;
        }
        const std::string prefix = path.substr(0, i);
        if (prefix.empty()) {
            continue;
        }
        if (::mkdir(prefix.c_str(), 0700) == 0) {
            continue;
        }
        if (errno != EEXIST) {
            return fail(errno);
        }
        auto st = ovl::sys::stdfs::metadata(prefix);
        if (!st) {
            return fail(st.error());
        }
        if (!S_ISDIR(st->st_mode)) {
            return fail(ENOTDIR);
        }
    }
    return {};
}

std::string trim_space(std::string_view text) {
    std::size_t begin = 0;
    while (begin < text.size() &&
           (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\n' || text[begin] == '\r' ||
            text[begin] == '\v' || text[begin] == '\f')) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\n' ||
                           text[end - 1] == '\r' || text[end - 1] == '\v' || text[end - 1] == '\f')) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

// readTrim: a missing file, or a file that is not UTF-8, is "".
std::string read_trim(std::string_view path) {
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (!data) {
        return {};
    }
    return trim_space(*data);
}

void note(const char *level, std::string_view msg) {
    std::fprintf(stderr, "component=wscore level=%s msg=%.*s\n", level, static_cast<int>(msg.size()),
                 msg.data());
}

std::string new_id() {
    // 16 bytes, lowercase hex. Go's crypto/rand; the golden rewrites the line,
    // so the entropy source is not part of the on-disk contract.
    std::random_device entropy;
    std::string out(32, '0');
    static constexpr char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) {
        const unsigned b = entropy() & 0xffu;
        out[static_cast<std::size_t>(i * 2)] = kHex[b >> 4];
        out[static_cast<std::size_t>(i * 2 + 1)] = kHex[b & 0xfu];
    }
    return out;
}

bool project_name_ok(std::string_view name) {
    if (name.empty() || name.size() > 64) {
        return false;
    }
    const auto head = static_cast<unsigned char>(name[0]);
    if (!((head >= 'a' && head <= 'z') || (head >= '0' && head <= '9'))) {
        return false;
    }
    for (char c : name) {
        const auto u = static_cast<unsigned char>(c);
        if (!((u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || c == '-')) {
            return false;
        }
    }
    return true;
}

// os.Remove: unlink a file, or rmdir an empty directory. Anything else is an error.
std::expected<void, int> remove_path(std::string_view path) {
    auto file = ovl::sys::stdfs::remove_file(path);
    if (file) {
        return {};
    }
    if (file.error() == EISDIR) {
        return ovl::sys::stdfs::remove_dir(path);
    }
    return std::unexpected(file.error());
}

std::string loss_line(const LossRecord &rec) {
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("time", json::Value::string(rec.time));
    fields.emplace_back("cause", json::Value::string(rec.cause));
    fields.emplace_back("recorded_id", json::Value::string(rec.recorded_id));
    fields.emplace_back("store_id", json::Value::string(rec.store_id));
    fields.emplace_back("projects", json::Value::strings(rec.projects));
    if (!rec.adoption.empty()) {
        fields.emplace_back("adoption", json::Value::string(rec.adoption));
    }
    if (!rec.observed_time.empty()) {
        fields.emplace_back("observed_time", json::Value::string(rec.observed_time));
    }
    return json::Value::object(std::move(fields)).dump();
}

LossRecord loss_from_json(const json::Value &value) {
    LossRecord rec;
    if (const json::Value *field = value.field("time"); field != nullptr && field->kind() == json::Value::Kind::String) {
        rec.time = field->str();
    }
    if (const json::Value *field = value.field("cause"); field != nullptr && field->kind() == json::Value::Kind::String) {
        rec.cause = field->str();
    }
    if (const json::Value *field = value.field("recorded_id");
        field != nullptr && field->kind() == json::Value::Kind::String) {
        rec.recorded_id = field->str();
    }
    if (const json::Value *field = value.field("store_id");
        field != nullptr && field->kind() == json::Value::Kind::String) {
        rec.store_id = field->str();
    }
    if (const json::Value *field = value.field("projects"); field != nullptr && field->is_array()) {
        for (const json::Value &item : field->array()) {
            if (item.kind() == json::Value::Kind::String) {
                rec.projects.push_back(item.str());
            }
        }
    }
    if (const json::Value *field = value.field("adoption");
        field != nullptr && field->kind() == json::Value::Kind::String) {
        rec.adoption = field->str();
    }
    if (const json::Value *field = value.field("observed_time");
        field != nullptr && field->kind() == json::Value::Kind::String) {
        rec.observed_time = field->str();
    }
    return rec;
}

// measure's default path (UserQuota empty): statfs, failure logged, not fatal.
void read_recovery_quota(const Layout &layout) {
    auto fs = ovl::sys::statfs(layout.root);
    if (!fs) {
        note("ERROR", std::string("store recovery: quota check fails closed until it is restored: statfs ") +
                          layout.root + ": " + fs.error().to_string());
        return;
    }
    const uint64_t avail = static_cast<uint64_t>(fs->f_bavail) * static_cast<uint64_t>(fs->f_bsize);
    note("INFO", "store recovery: quota read checked=false limit_bytes=0 avail_bytes=" + std::to_string(avail));
}

} // namespace

std::string store_id_path(const Layout &layout) { return join_path(layout.root, ".store-id"); }
std::string recorded_id_path(const Layout &layout) { return join_path(layout.state, "store-id"); }
std::string pending_id_path(const Layout &layout) { return join_path(layout.state, "store-id.pending"); }
std::string boot_id_path(const Layout &layout) { return join_path(layout.state, "boot-id"); }
std::string adopt_pending_path(const Layout &layout) { return join_path(layout.state, "store-adopt-pending"); }
std::string loss_journal_path(const Layout &layout) { return join_path(layout.state, "store-losses.jsonl"); }

std::string utc_rfc3339(int64_t unix_sec) {
    int64_t z = unix_sec / 86400;
    int64_t sod = unix_sec % 86400;
    if (sod < 0) {
        sod += 86400;
        --z;
    }
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += (m <= 2);
    const int hour = static_cast<int>(sod / 3600);
    const int minute = static_cast<int>((sod % 3600) / 60);
    const int second = static_cast<int>(sod % 60);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04d-%02u-%02uT%02d:%02d:%02dZ", static_cast<int>(y), m, d, hour, minute,
                  second);
    return buf;
}

std::expected<std::string, IoError> current_boot_id() {
    const std::string hooked = testhook::configured_boot_id();
    if (!hooked.empty()) {
        return hooked;
    }
    auto data = ovl::sys::stdfs::read_to_string("/proc/sys/kernel/random/boot_id");
    if (!data) {
        return fail(data.error(), "read boot id: " + ovl::sys::stdfs::io_error_text(data.error()));
    }
    return trim_space(*data);
}

std::expected<void, IoError> write_store_id(const Layout &layout) {
    const std::string id = new_id();
    if (auto made = mkdir_all_0700(layout.root); !made) {
        return std::unexpected(made.error());
    }
    const std::string line = id + "\n";
    if (auto wrote = atomic_write(pending_id_path(layout), line); !wrote) {
        return wrap(wrote.error(), "journal store id: ");
    }
    WS_KILL_POINT("storeid-pending");
    if (auto wrote = atomic_write(store_id_path(layout), line); !wrote) {
        return wrap(wrote.error(), "write store id: ");
    }
    WS_KILL_POINT("storeid-store");
    if (auto wrote = atomic_write(recorded_id_path(layout), line); !wrote) {
        return wrap(wrote.error(), "record store id: ");
    }
    auto removed = ovl::sys::stdfs::remove_file(pending_id_path(layout));
    if (!removed) {
        return fail(removed.error(), "remove store id journal: " + ovl::sys::stdfs::io_error_text(removed.error()));
    }
    return {};
}

std::expected<void, IoError> finish_store_id(const Layout &layout) {
    const std::string pending = read_trim(pending_id_path(layout));
    if (pending.empty()) {
        (void)ovl::sys::stdfs::remove_file(pending_id_path(layout));
        return {};
    }
    if (read_trim(store_id_path(layout)) == pending && read_trim(recorded_id_path(layout)) != pending) {
        if (auto wrote = atomic_write(recorded_id_path(layout), pending + "\n"); !wrote) {
            return wrap(wrote.error(), "record store id: ");
        }
        note("WARN", "store id write interrupted earlier; finished store_id=" + pending);
    }
    auto removed = ovl::sys::stdfs::remove_file(pending_id_path(layout));
    if (!removed) {
        return fail(removed.error());
    }
    return {};
}

std::expected<void, IoError> reset_boot(const Layout &layout) {
    auto boot = current_boot_id();
    if (!boot) {
        return std::unexpected(boot.error());
    }
    const std::string recorded = read_trim(boot_id_path(layout));
    if (recorded == *boot) {
        return {};
    }
    if (recorded.empty()) {
        note("WARN", "no boot id recorded: per-boot state kept as it is (its holders may be alive); "
                     "recording this boot boot_id=" +
                         *boot);
        if (auto made = mkdir_all_0700(layout.state); !made) {
            return std::unexpected(made.error());
        }
        if (auto wrote = atomic_write(boot_id_path(layout), *boot + "\n"); !wrote) {
            return wrap(wrote.error(), "boot reset: record boot id: ");
        }
        return {};
    }
    note("INFO", "new boot: clearing the previous boot's leases, mount points and admission counter "
                 "recorded_boot_id=" +
                     recorded + " boot_id=" + *boot);
    const std::string admissions = join_path(layout.state, "admissions");
    if (auto removed = ovl::sys::stdfs::remove_file(admissions); !removed && removed.error() != ENOENT) {
        return fail(removed.error(), "boot reset: " + ovl::sys::stdfs::io_error_text(removed.error()));
    }
    for (const char *dir_name : {"leases", "mnt"}) {
        const std::string dir = join_path(layout.state, dir_name);
        auto entries = ovl::sys::stdfs::read_dir(dir);
        if (!entries) {
            continue;
        }
        for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
            auto removed = remove_path(entry.path);
            if (!removed) {
                note("WARN", "boot reset: state entry left in place path=" + entry.path + " error=" +
                                 ovl::sys::stdfs::io_error_text(removed.error()));
            }
        }
    }
    testhook::die_store("boot-reset");
    if (auto made = mkdir_all_0700(layout.state); !made) {
        return std::unexpected(made.error());
    }
    if (auto wrote = atomic_write(boot_id_path(layout), *boot + "\n"); !wrote) {
        return wrap(wrote.error(), "boot reset: record boot id: ");
    }
    testhook::die_store("boot-id");
    return {};
}

std::vector<std::string> projects_up(const Layout &layout) {
    std::vector<std::string> up;
    if (layout.projects.empty()) {
        return up;
    }
    auto entries = ovl::sys::stdfs::read_dir(layout.projects);
    if (!entries) {
        note("WARN", "store-loss record: list projects error=" + ovl::sys::stdfs::io_error_text(entries.error()));
        return up;
    }
    std::vector<std::string> names;
    for (const ovl::sys::stdfs::DirEntry &entry : *entries) {
        if (!entry.ok() || !S_ISREG(entry.metadata->st_mode)) {
            continue;
        }
        const std::string &name = entry.name;
        constexpr std::string_view kSuffix = ".json";
        if (name.size() <= kSuffix.size() || name.compare(name.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
            continue;
        }
        names.push_back(name.substr(0, name.size() - kSuffix.size()));
    }
    std::sort(names.begin(), names.end());
    for (const std::string &name : names) {
        if (!project_name_ok(name)) {
            note("ERROR", "stored project skipped: it does not load project=" + name + " pass=store-loss record");
            continue;
        }
        auto data = ovl::sys::stdfs::read_to_string(join_path(layout.projects, name + ".json"));
        if (!data) {
            if (data.error() != ENOENT) {
                note("ERROR", "stored project skipped: it does not load project=" + name +
                                  " pass=store-loss record error=" + ovl::sys::stdfs::io_error_text(data.error()));
            }
            continue;
        }
        auto parsed = json::parse(*data);
        if (!parsed || !parsed->is_object()) {
            note("ERROR", "stored project skipped: it does not load project=" + name + " pass=store-loss record");
            continue;
        }
        bool down = false;
        if (const json::Value *field = parsed->field("down"); field != nullptr) {
            if (field->kind() != json::Value::Kind::Bool) {
                note("ERROR", "stored project skipped: it does not load project=" + name + " pass=store-loss record");
                continue;
            }
            down = field->boolean();
        }
        const json::Value *file = parsed->field("file");
        if (file == nullptr || file->kind() != json::Value::Kind::String || file->str().empty()) {
            note("ERROR", "stored project skipped: it does not load project=" + name + " pass=store-loss record");
            continue;
        }
        if (!down) {
            up.push_back(name);
        }
    }
    return up;
}

std::expected<std::vector<LossRecord>, IoError> read_losses(const Layout &layout) {
    const std::string path = loss_journal_path(layout);
    auto data = ovl::sys::stdfs::read_to_string(path);
    if (!data) {
        if (data.error() == ENOENT) {
            return std::vector<LossRecord>{};
        }
        return fail(data.error());
    }
    std::vector<LossRecord> out;
    int line_no = 0;
    std::size_t i = 0;
    while (i <= data->size()) {
        const std::size_t nl = data->find('\n', i);
        // substr returns a temporary. A string_view of it dangles before parse,
        // and every line then looks torn.
        const std::string line = data->substr(i, (nl == std::string::npos ? data->size() : nl) - i);
        i = nl == std::string::npos ? data->size() + 1 : nl + 1;
        ++line_no;
        if (trim_space(line).empty()) {
            if (nl == std::string::npos) {
                break;
            }
            continue;
        }
        auto parsed = json::parse(line);
        if (!parsed || !parsed->is_object()) {
            note("WARN", "store-loss journal: unreadable line skipped path=" + path +
                             " line=" + std::to_string(line_no));
        } else if (const json::Value *projects = parsed->field("projects");
                   projects != nullptr && !projects->is_array() && !projects->is_null()) {
            // encoding/json rejects a non-array projects field. null is a nil slice.
            note("WARN", "store-loss journal: unreadable line skipped path=" + path +
                             " line=" + std::to_string(line_no));
        } else {
            out.push_back(loss_from_json(*parsed));
        }
        if (nl == std::string::npos) {
            break;
        }
    }
    return out;
}

std::expected<void, IoError> append_loss(const Layout &layout, const LossRecord &incoming) {
    const std::string path = loss_journal_path(layout);
    auto losses = read_losses(layout);
    if (!losses) {
        return fail(losses.error().errno_value, "store-loss journal: read " + path + ": " + losses.error().to_string());
    }
    LossRecord rec = incoming;
    if (!losses->empty() && rec.time < losses->back().time) {
        note("WARN", "store-loss record older than the journal's last; recorded at the last one's time time=" +
                         rec.time + " last=" + losses->back().time);
        rec.observed_time = rec.time;
        rec.time = losses->back().time;
    }
    if (static_cast<int>(losses->size()) >= kLossJournalKeep) {
        std::string kept;
        const std::size_t from = losses->size() - static_cast<std::size_t>(kLossJournalKeep - 1);
        for (std::size_t i = from; i < losses->size(); ++i) {
            kept.append(loss_line((*losses)[i]));
            kept.push_back('\n');
        }
        if (auto wrote = atomic_write(path, kept); !wrote) {
            return wrap(wrote.error(), "store-loss journal: rotate " + path + ": ");
        }
    }
    const std::string line = loss_line(rec) + "\n";
    auto file = ovl::sys::stdfs::open(path, O_CREAT | O_WRONLY | O_APPEND, 0600);
    if (!file) {
        return fail(file.error(), "store-loss journal: open " + path + ": " +
                                      ovl::sys::stdfs::io_error_text(file.error()));
    }
    if (auto wrote = ovl::sys::stdfs::write_all(file->as_raw_fd(), line); !wrote) {
        return fail(wrote.error(), "store-loss journal: append to " + path + ": " +
                                       ovl::sys::stdfs::io_error_text(wrote.error()));
    }
    if (auto synced = ovl::sys::fsync(file->as_raw_fd()); !synced) {
        return fail(synced.error().err, "store-loss journal: append to " + path + ": " + synced.error().to_string());
    }
    file->reset();
    if (auto dir = ovl::sys::sync_dir(layout.state); !dir) {
        return fail(dir.error().err, dir.error().to_string());
    }
    return {};
}

std::expected<void, IoError> recover_store(const Layout &layout) {
    if (auto reset = reset_boot(layout); !reset) {
        return std::unexpected(reset.error());
    }
    if (auto finished = finish_store_id(layout); !finished) {
        return std::unexpected(finished.error());
    }
    const std::string recorded = read_trim(recorded_id_path(layout));
    const std::string current = read_trim(store_id_path(layout));
    if (recorded.empty() || recorded != current) {
        const std::string mark = read_trim(adopt_pending_path(layout));
        if (!mark.empty()) {
            note("WARN", "store recovery: discarding the mark of an earlier adoption whose check never "
                         "completed mark=" +
                             mark + " recorded_id=" + recorded + " store_id=" + current);
            auto removed = ovl::sys::stdfs::remove_file(adopt_pending_path(layout));
            if (!removed) {
                return fail(removed.error(), "store recovery: discard adoption mark: " +
                                                 ovl::sys::stdfs::io_error_text(removed.error()));
            }
        }
    }
    if (recorded.empty() && current.empty()) {
        const std::string mark = utc_rfc3339(sysx::realtime_clock().sec) + " " + new_id();
        if (auto wrote = atomic_write(adopt_pending_path(layout), mark + "\n"); !wrote) {
            return wrap(wrote.error(), "store recovery: mark adoption: ");
        }
        testhook::die_store("adopt-marked");
        if (auto wrote = write_store_id(layout); !wrote) {
            return std::unexpected(wrote.error());
        }
        testhook::die_store("adopted-id");
        return {};
    }
    if (!recorded.empty() && recorded == current) {
        return {};
    }
    auto losses = read_losses(layout);
    if (!losses) {
        return fail(losses.error().errno_value,
                    "store recovery: read " + loss_journal_path(layout) + ": " + losses.error().to_string());
    }
    if (losses->empty() || losses->back().cause != kLossMismatch || losses->back().recorded_id != recorded) {
        const std::vector<std::string> projects = projects_up(layout);
        LossRecord rec;
        rec.time = utc_rfc3339(sysx::realtime_clock().sec);
        rec.cause = std::string(kLossMismatch);
        rec.recorded_id = recorded;
        rec.store_id = current;
        rec.projects = projects;
        if (auto appended = append_loss(layout, rec); !appended) {
            return fail(appended.error().errno_value, "store recovery: " + appended.error().to_string());
        }
        note("ERROR", "store lost: its id does not match the state's (the store's filesystem was cleared, "
                      "e.g. a reboot of tmpfs); recovering store=" +
                          layout.root + " recorded_id=" + recorded + " store_id=" + current);
    }
    testhook::die_store("record");
    const std::string head = join_path(layout.state, "head");
    if (auto removed = ovl::sys::stdfs::remove_file(head); !removed && removed.error() != ENOENT) {
        return fail(removed.error(), "store recovery: " + ovl::sys::stdfs::io_error_text(removed.error()));
    }
    testhook::die_store("reset");
    read_recovery_quota(layout);
    testhook::die_store("quota");
    if (auto wrote = write_store_id(layout); !wrote) {
        return std::unexpected(wrote.error());
    }
    testhook::die_store("id");
    return {};
}

} // namespace ws

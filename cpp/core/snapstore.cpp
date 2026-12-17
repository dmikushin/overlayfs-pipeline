// SPDX-License-Identifier: GPL-2.0-or-later
//
// Port of internal/engine/snapstore.go and snapstore_txn.go. The order is the
// Go order: txn is durable before the directory exists, and a save error after
// the publish rename does not delete a directory the new document names.

#include "core/snapstore.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>

#include "core/cancel_context.hpp"
#include "core/json_go.hpp"
#include "core/path_util.hpp"
#include "core/sysx.hpp"
#include "sys/io.hpp"
#include "sys/stdfs.hpp"

namespace ws {

std::string trim_space(std::string_view text);

namespace {

constexpr int kMetaVersion = 1;
constexpr const char *kMetaName = "metadata.db";
constexpr const char *kMetaLock = "metadata.lock";
constexpr const char *kBootLock = "boot.lock";

std::string snap_join_path(std::string_view dir, std::string_view name) {
    std::string out(dir);
    if (out.empty() || out.back() != '/') {
        out.push_back('/');
    }
    out.append(name);
    return out;
}

SnapError err_kind(SnapErrKind kind, std::string text) {
    return SnapError{kind, 0, std::move(text)};
}

SnapError err_io(int errno_value, std::string text) {
    return SnapError{SnapErrKind::Other, errno_value, std::move(text)};
}

// Go's ctx.Err() as a SnapError: a deadline is context.DeadlineExceeded's
// text and carries ETIMEDOUT; a cancellation is context.Canceled (no errno).
SnapError context_error(const CancelContext &ctx) {
    std::string text = ctx.error();
    // Compare before the argument that moves TEXT: argument initialization
    // order is unspecified, and a compiler that moves TEXT first would clear
    // it before the comparison (measured with g++ 16.2.1 at -O0 and -O2).
    const bool deadline = text == "context deadline exceeded";
    return err_io(deadline ? ETIMEDOUT : 0, std::move(text));
}

SnapError not_found() { return err_kind(SnapErrKind::NotFound, "snapshot: not found"); }

SnapError wrap(SnapErrKind kind, std::string text) { return err_kind(kind, std::move(text)); }

std::string kind_name(SnapKind kind) {
    switch (kind) {
    case SnapKind::View:
        return "view";
    case SnapKind::Active:
        return "active";
    case SnapKind::Committed:
        return "committed";
    case SnapKind::Unknown:
        return "unknown";
    }
    return "unknown";
}

SnapKind kind_of(std::string_view name) {
    if (name == "view") {
        return SnapKind::View;
    }
    if (name == "active") {
        return SnapKind::Active;
    }
    if (name == "committed") {
        return SnapKind::Committed;
    }
    return SnapKind::Unknown;
}

int64_t unix_nano() {
    const sysx::Realtime now = sysx::realtime_clock();
    return now.sec * 1000000000LL + now.nsec;
}

bool in_user_ns() {
    auto text = ovl::sys::stdfs::read_to_string("/proc/self/uid_map");
    if (!text) {
        return false;
    }
    std::vector<std::string> fields;
    std::string cur;
    for (char c : *text) {
        if (std::isspace(static_cast<unsigned char>(c)) != 0) {
            if (!cur.empty()) {
                fields.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) {
        fields.push_back(cur);
    }
    return fields.size() < 3 || fields[1] != "0";
}

std::vector<std::string> overlay_options() {
    std::vector<std::string> opts;
    if (ovl::sys::stdfs::path_exists("/sys/module/overlay/parameters/index")) {
        opts.emplace_back("index=off");
    }
    if (in_user_ns()) {
        opts.emplace_back("userxattr");
    }
    return opts;
}

// strconv.Atoi: optional sign, digits, no trailing junk. Overflow is not a number.
std::optional<int64_t> atoi_go(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    std::size_t i = 0;
    int sign = 1;
    if (text[i] == '+' || text[i] == '-') {
        sign = text[i] == '-' ? -1 : 1;
        ++i;
        if (i == text.size()) {
            return std::nullopt;
        }
    }
    int64_t value = 0;
    bool any = false;
    for (; i < text.size(); ++i) {
        if (text[i] < '0' || text[i] > '9') {
            return std::nullopt;
        }
        any = true;
        const int digit = text[i] - '0';
        if (value > (INT64_MAX - digit) / 10) {
            return std::nullopt;
        }
        value = value * 10 + digit;
    }
    if (!any) {
        return std::nullopt;
    }
    return sign < 0 ? -value : value;
}

SnapRecord *by_name(MetaDoc &doc, std::string_view name) {
    SnapRecord *found = nullptr;
    for (SnapRecord &rec : doc.snaps) {
        if (rec.name == name) {
            found = &rec;
        }
    }
    return found;
}

const SnapRecord *by_name(const MetaDoc &doc, std::string_view name) {
    const SnapRecord *found = nullptr;
    for (const SnapRecord &rec : doc.snaps) {
        if (rec.name == name) {
            found = &rec;
        }
    }
    return found;
}

json::Value record_json(const SnapRecord &rec) {
    return json::Value::object({
        {"id", json::Value::string(rec.id)},
        {"name", json::Value::string(rec.name)},
        {"parent", json::Value::string(rec.parent)},
        {"kind", json::Value::string(rec.kind)},
        {"size", json::Value::integer(rec.size)},
        {"inodes", json::Value::integer(rec.inodes)},
        {"created", json::Value::integer(rec.created)},
        {"updated", json::Value::integer(rec.updated)},
    });
}

json::Value txn_json(const TxnRecord &txn) {
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("op", json::Value::string(txn.op));
    fields.emplace_back("id", json::Value::string(txn.id));
    if (!txn.name.empty()) {
        fields.emplace_back("name", json::Value::string(txn.name));
    }
    if (!txn.parent.empty()) {
        fields.emplace_back("parent", json::Value::string(txn.parent));
    }
    if (!txn.kind.empty()) {
        fields.emplace_back("kind", json::Value::string(txn.kind));
    }
    return json::Value::object(std::move(fields));
}

std::expected<std::string, SnapError> need_string(const json::Value &obj, std::string_view key) {
    const json::Value *field = obj.field(key);
    if (field == nullptr) {
        return std::string();
    }
    if (field->kind() != json::Value::Kind::String) {
        return std::unexpected(err_io(EINVAL, std::string(key) + " is not a string"));
    }
    return field->str();
}

std::expected<int64_t, SnapError> need_int(const json::Value &obj, std::string_view key) {
    const json::Value *field = obj.field(key);
    if (field == nullptr) {
        return int64_t{0};
    }
    if (field->kind() != json::Value::Kind::Int) {
        return std::unexpected(err_io(EINVAL, std::string(key) + " is not an integer"));
    }
    return field->integer();
}

std::expected<MetaDoc, SnapError> doc_from_json(const json::Value &value, const std::string &path) {
    if (!value.is_object()) {
        return std::unexpected(err_io(
            EINVAL, "snapshot store: " + path +
                        " is not this store's document (refusing to replace it, its directories would be reused): not an object"));
    }
    MetaDoc doc;
    auto version = need_int(value, "version");
    if (!version) {
        return std::unexpected(version.error());
    }
    doc.version = *version;
    auto next = need_int(value, "next");
    if (!next) {
        return std::unexpected(next.error());
    }
    doc.next = *next;
    const json::Value *snaps = value.field("snaps");
    if (snaps == nullptr || snaps->is_null()) {
        doc.snaps_nil = true;
    } else if (!snaps->is_array()) {
        return std::unexpected(err_io(
            EINVAL, "snapshot store: " + path +
                        " is not this store's document (refusing to replace it, its directories would be reused): snaps is not an array"));
    } else {
        doc.snaps_nil = false;
        for (const json::Value &item : snaps->array()) {
            if (!item.is_object()) {
                return std::unexpected(err_io(
                    EINVAL, "snapshot store: " + path +
                                " is not this store's document (refusing to replace it, its directories would be reused): snap is not an object"));
            }
            SnapRecord rec;
            auto id = need_string(item, "id");
            auto name = need_string(item, "name");
            auto parent = need_string(item, "parent");
            auto kind = need_string(item, "kind");
            auto size = need_int(item, "size");
            auto inodes = need_int(item, "inodes");
            auto created = need_int(item, "created");
            auto updated = need_int(item, "updated");
            if (!id || !name || !parent || !kind || !size || !inodes || !created || !updated) {
                return std::unexpected(err_io(
                    EINVAL, "snapshot store: " + path +
                                " is not this store's document (refusing to replace it, its directories would be reused): snap field"));
            }
            rec.id = *id;
            rec.name = *name;
            rec.parent = *parent;
            rec.kind = *kind;
            rec.size = *size;
            rec.inodes = *inodes;
            rec.created = *created;
            rec.updated = *updated;
            doc.snaps.push_back(std::move(rec));
        }
    }
    const json::Value *txn = value.field("txn");
    if (txn != nullptr && !txn->is_null()) {
        if (!txn->is_object()) {
            return std::unexpected(err_io(
                EINVAL, "snapshot store: " + path +
                            " is not this store's document (refusing to replace it, its directories would be reused): txn is not an object"));
        }
        doc.has_txn = true;
        auto op = need_string(*txn, "op");
        auto id = need_string(*txn, "id");
        auto name = need_string(*txn, "name");
        auto parent = need_string(*txn, "parent");
        auto kind = need_string(*txn, "kind");
        if (!op || !id || !name || !parent || !kind) {
            return std::unexpected(err_io(
                EINVAL, "snapshot store: " + path +
                            " is not this store's document (refusing to replace it, its directories would be reused): txn field"));
        }
        doc.txn = TxnRecord{*op, *id, *name, *parent, *kind};
    }
    if (doc.version != kMetaVersion) {
        return std::unexpected(err_io(EINVAL, "snapshot store: " + path + " version " + std::to_string(doc.version) +
                                                  ", this store writes " + std::to_string(kMetaVersion)));
    }
    return doc;
}

// Go's os.MkdirAll(path, mode): mode is mkdir(2)'s mode, so umask applies to a
// directory this call creates, and an existing one keeps the mode it has. The
// modes are 0700, which 0027 leaves at 0700, so Go's resulting mode equals the
// argument. A chmod after the mkdir is deliberately not done: it would rewrite
// the mode of a store root someone else opened (Go's withLock never does).
std::expected<void, SnapError> mkdir_mode(const std::string &path, mode_t mode) {
    if (path.empty()) {
        return {};
    }
    for (;;) {
        if (::mkdir(path.c_str(), mode) == 0) {
            return {};
        }
        const int made_errno = errno;
        if (made_errno == EEXIST) {
            auto st = ovl::sys::stdfs::metadata(path);
            if (!st) {
                return std::unexpected(err_io(st.error(), "snapshot store: mkdir " + path + ": " +
                                                             ovl::sys::stdfs::io_error_text(st.error())));
            }
            if (S_ISDIR(st->st_mode)) {
                return {};
            }
            return std::unexpected(err_io(EEXIST, "snapshot store: mkdir " + path + ": " +
                                                      ovl::sys::stdfs::io_error_text(EEXIST)));
        }
        if (made_errno != ENOENT) {
            return std::unexpected(
                err_io(made_errno, "snapshot store: mkdir " + path + ": " + ovl::sys::stdfs::io_error_text(made_errno)));
        }
        const std::string parent = path.substr(0, path.rfind('/'));
        if (parent.empty()) {
            return std::unexpected(err_io(ENOENT, "snapshot store: mkdir " + path + ": " +
                                                      ovl::sys::stdfs::io_error_text(ENOENT)));
        }
        if (auto made = mkdir_mode(parent, mode); !made) {
            return made;
        }
    }
}

std::expected<SnapUsage, SnapError> disk_usage(const std::string &root, const CancelContext *ctx = nullptr) {
    if (ctx != nullptr && ctx->done()) {
        return std::unexpected(context_error(*ctx));
    }
    auto root_st = ovl::sys::stdfs::symlink_metadata(root);
    if (!root_st) {
        return std::unexpected(
            err_io(root_st.error(), "lstat " + root + ": " + ovl::sys::stdfs::io_error_text(root_st.error())));
    }
    SnapUsage usage;
    std::set<std::pair<dev_t, ino_t>> seen;
    std::function<std::expected<void, SnapError>(const std::string &, const struct stat &)> walk;
    walk = [&](const std::string &path, const struct stat &st) -> std::expected<void, SnapError> {
        // Go's diskUsage checks ctx.Err() for every walked entry (snapstore.go
        // ~757): a bound that ends mid-walk stops the scan with ctx's error.
        if (ctx != nullptr && ctx->done()) {
            return std::unexpected(context_error(*ctx));
        }
        const auto key = std::pair<dev_t, ino_t>{st.st_dev, st.st_ino};
        if (seen.insert(key).second) {
            ++usage.inodes;
            usage.size += static_cast<int64_t>(st.st_blocks) * 512;
        }
        if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) {
            return {};
        }
        auto entries = ovl::sys::stdfs::read_dir(path);
        if (!entries) {
            return std::unexpected(
                err_io(entries.error(), "lstat " + path + ": " + ovl::sys::stdfs::io_error_text(entries.error())));
        }
        for (const auto &entry : *entries) {
            if (!entry.ok()) {
                // Go's filepath.Walk passes any lstat error to the walk function,
                // which returns it: diskUsage fails the whole usage, it does not
                // skip the entry.
                return std::unexpected(err_io(entry.metadata.error(),
                                              "lstat " + entry.path + ": " +
                                                  ovl::sys::stdfs::io_error_text(entry.metadata.error())));
            }
            if (auto stepped = walk(entry.path, *entry.metadata); !stepped) {
                return stepped;
            }
        }
        return {};
    };
    if (auto stepped = walk(root, *root_st); !stepped) {
        return std::unexpected(stepped.error());
    }
    return usage;
}

} // namespace

SnapFaultFn snap_fault_before_rename = nullptr;
SnapFaultFn snap_fault_after_rename = nullptr;

std::string_view snap_kind_label(SnapKind kind) {
    switch (kind) {
    case SnapKind::View:
        return "View";
    case SnapKind::Active:
        return "Active";
    case SnapKind::Committed:
        return "Committed";
    case SnapKind::Unknown:
        return "Unknown";
    }
    return "Unknown";
}

std::string marshal_meta(const MetaDoc &doc) {
    std::vector<std::pair<std::string, json::Value>> fields;
    fields.emplace_back("version", json::Value::integer(doc.version));
    fields.emplace_back("next", json::Value::integer(doc.next));
    if (doc.snaps_nil) {
        fields.emplace_back("snaps", json::Value::null());
    } else {
        std::vector<json::Value> snaps;
        snaps.reserve(doc.snaps.size());
        for (const SnapRecord &rec : doc.snaps) {
            snaps.push_back(record_json(rec));
        }
        fields.emplace_back("snaps", json::Value::array(std::move(snaps)));
    }
    if (doc.has_txn) {
        fields.emplace_back("txn", txn_json(doc.txn));
    }
    return json::Value::object(std::move(fields)).dump();
}

std::string marshal_mount(const SnapMount &mount, bool options_nil) {
    json::Value options = json::Value::null();
    if (!options_nil) {
        std::vector<json::Value> items;
        for (const std::string &opt : mount.options) {
            items.push_back(json::Value::string(opt));
        }
        options = json::Value::array(std::move(items));
    }
    return json::Value::object({
                                  {"Type", json::Value::string(mount.type)},
                                  {"Source", json::Value::string(mount.source)},
                                  {"Target", json::Value::string(mount.target)},
                                  {"Options", std::move(options)},
                              })
        .dump();
}

bool metadata_lock_busy(std::string_view root) {
    auto opened = ovl::sys::stdfs::open(snap_join_path(root, kMetaLock), O_RDWR, 0);
    if (!opened) {
        return false;
    }
    if (::flock(opened->as_raw_fd(), LOCK_EX | LOCK_NB) != 0) {
        return true;
    }
    ::flock(opened->as_raw_fd(), LOCK_UN);
    return false;
}

std::string SnapshotStore::upper(std::string_view id) const {
    return snap_join_path(snap_join_path(snap_join_path(root_, "snapshots"), id), "fs");
}

std::string SnapshotStore::work(std::string_view id) const {
    return snap_join_path(snap_join_path(snap_join_path(root_, "snapshots"), id), "work");
}

std::expected<void, SnapError> SnapshotStore::with_lock(const std::function<std::expected<void, SnapError>()> &fn) {
    if (auto made = mkdir_mode(root_, 0700); !made) {
        return made;
    }
    const std::string path = snap_join_path(root_, kMetaLock);
    auto opened = ovl::sys::stdfs::open(path, O_CREAT | O_RDWR, 0600);
    if (!opened) {
        return std::unexpected(err_io(opened.error(), "snapshot store: open metadata lock: " +
                                                           ovl::sys::stdfs::io_error_text(opened.error())));
    }
    if (::flock(opened->as_raw_fd(), LOCK_EX) != 0) {
        return std::unexpected(
            err_io(errno, "snapshot store: lock metadata: " + ovl::sys::stdfs::io_error_text(errno)));
    }
    auto result = fn();
    ::flock(opened->as_raw_fd(), LOCK_UN);
    return result;
}

std::expected<MetaDoc, SnapError> SnapshotStore::read_doc() const {
    const std::string path = snap_join_path(root_, kMetaName);
    auto bytes = ovl::sys::stdfs::read(path);
    if (!bytes) {
        if (bytes.error() == ENOENT) {
            return MetaDoc{};
        }
        return std::unexpected(
            err_io(bytes.error(), "snapshot store: read " + path + ": " + ovl::sys::stdfs::io_error_text(bytes.error())));
    }
    std::string text(bytes->begin(), bytes->end());
    if (trim_space(text).empty()) {
        return MetaDoc{};
    }
    auto parsed = json::parse(text);
    if (!parsed) {
        return std::unexpected(err_io(
            EINVAL, "snapshot store: " + path +
                        " is not this store's document (refusing to replace it, its directories would be reused): " +
                        parsed.error()));
    }
    return doc_from_json(*parsed, path);
}

std::expected<void, SnapError> SnapshotStore::save_doc(MetaDoc doc) {
    doc.version = kMetaVersion;
    const std::string path = snap_join_path(root_, kMetaName);
    const std::string bytes = marshal_meta(doc) + "\n";
    if (snap_fault_before_rename != nullptr) {
        const std::string fault = snap_fault_before_rename(path);
        if (!fault.empty()) {
            return std::unexpected(err_io(EIO, "snapshot store: write metadata: " + fault));
        }
    }
    if (auto wrote = atomic_write(path, bytes); !wrote) {
        return std::unexpected(err_io(wrote.error().errno_value, "snapshot store: write metadata: " + wrote.error().to_string()));
    }
    if (snap_fault_after_rename != nullptr) {
        const std::string fault = snap_fault_after_rename(path);
        if (!fault.empty()) {
            return std::unexpected(err_io(EIO, "snapshot store: write metadata: " + fault));
        }
    }
    return {};
}

std::expected<void, SnapError> SnapshotStore::refuse_unexplained(const MetaDoc &doc) const {
    const std::string dir = snap_join_path(root_, "snapshots");
    auto entries = ovl::sys::stdfs::read_dir(dir);
    if (!entries) {
        if (entries.error() == ENOENT) {
            return {};
        }
        return std::unexpected(err_io(entries.error(), "serve: inspect " + root_ + "/snapshots: " +
                                                            ovl::sys::stdfs::io_error_text(entries.error())));
    }
    std::set<std::string> known;
    for (const SnapRecord &rec : doc.snaps) {
        known.insert(rec.id);
    }
    if (doc.has_txn && !doc.txn.id.empty()) {
        known.insert(doc.txn.id);
    }
    for (const auto &entry : *entries) {
        if (!entry.ok() || !S_ISDIR(entry.metadata->st_mode) || S_ISLNK(entry.metadata->st_mode)) {
            if (!entry.ok() && entry.metadata.error() != ENOENT) {
                return std::unexpected(err_io(entry.metadata.error(), "serve: inspect " + root_ + "/snapshots: " +
                                                                           ovl::sys::stdfs::io_error_text(entry.metadata.error())));
            }
            continue;
        }
        const bool numeric = atoi_go(entry.name).has_value();
        if (!numeric || known.find(entry.name) == known.end()) {
            return std::unexpected(err_io(
                EEXIST, "serve: " + root_ + "/snapshots/" + entry.name + " is not named by " + snap_join_path(root_, kMetaName) +
                            " and is not the in-flight transaction; refusing to start, because deleting it can destroy "
                            "a snapshot whose record was lost. Restore metadata.db, or move the snapshot directories away yourself"));
        }
    }
    return {};
}

std::expected<void, SnapError> SnapshotStore::recover_txn() {
    auto loaded = read_doc();
    if (!loaded) {
        return std::unexpected(loaded.error());
    }
    if (auto refused = refuse_unexplained(*loaded); !refused) {
        return refused;
    }
    if (!loaded->has_txn || loaded->txn.id.empty()) {
        return {};
    }
    const std::string id = loaded->txn.id;
    if (const auto n = atoi_go(id); n && *n > loaded->next) {
        loaded->next = *n;
        if (auto saved = save_doc(*loaded); !saved) {
            return saved;
        }
        loaded = read_doc();
        if (!loaded) {
            return std::unexpected(loaded.error());
        }
        if (!loaded->has_txn || loaded->txn.id != id) {
            return {};
        }
    }
    const std::string dir = snap_join_path(snap_join_path(root_, "snapshots"), id);
    auto st = ovl::sys::stdfs::metadata(dir);
    if (st) {
        if (auto removed = discard_dir(id); !removed) {
            return removed;
        }
    } else if (st.error() != ENOENT) {
        return std::unexpected(err_io(st.error(), ovl::sys::stdfs::io_error_text(st.error())));
    }
    loaded->has_txn = false;
    loaded->txn = {};
    if (const auto n = atoi_go(id); n && *n > loaded->next) {
        loaded->next = *n;
    }
    return save_doc(*loaded);
}

std::expected<std::string, SnapError> SnapshotStore::alloc_id(MetaDoc &doc) const {
    int64_t max = doc.next;
    for (const SnapRecord &rec : doc.snaps) {
        if (const auto n = atoi_go(rec.id); n && *n > max) {
            max = *n;
        }
    }
    auto entries = ovl::sys::stdfs::read_dir(snap_join_path(root_, "snapshots"));
    if (!entries) {
        if (entries.error() != ENOENT) {
            return std::unexpected(err_io(entries.error(), ovl::sys::stdfs::io_error_text(entries.error())));
        }
    } else {
        for (const auto &entry : *entries) {
            if (const auto n = atoi_go(entry.name); n && *n > max) {
                max = *n;
            }
        }
    }
    const std::string id = std::to_string(max + 1);
    doc.next = max + 1;
    return id;
}

std::expected<void, SnapError> SnapshotStore::place_dir(std::string_view id, SnapKind kind) const {
    const std::string dest = snap_join_path(snap_join_path(root_, "snapshots"), id);
    const std::string fs = snap_join_path(dest, "fs");
    // Both Go calls pass their mode to mkdir(2), so umask applies to each
    // directory created (os.MkdirAll and os.Mkdir in Go's open_dir_unix.go).
    // The daemon runs with umask 0027 (main.go serviceUmask), so a created
    // directory ends at 0750 and 0710; an existing one keeps its mode. The
    // explicit chmod to 0755 and 0711 this used to do made the port
    // world-readable where Go does not.
    if (auto made = mkdir_mode(fs, 0755); !made) {
        return std::unexpected(err_io(made.error().errno_value, "snapshot store: create snapshot directory " +
                                                                     std::string(id) + ": " + made.error().text));
    }
    if (kind == SnapKind::Active) {
        const std::string work_dir = snap_join_path(dest, "work");
        if (::mkdir(work_dir.c_str(), 0711) != 0 && errno != EEXIST) {
            return std::unexpected(err_io(errno, "snapshot store: create snapshot directory " + std::string(id) + ": " +
                                                   ovl::sys::stdfs::io_error_text(errno)));
        }
    }
    if (auto synced = ovl::sys::sync_dir(snap_join_path(root_, "snapshots")); !synced) {
        return std::unexpected(err_io(synced.error().err, ovl::sys::stdfs::io_error_text(synced.error().err)));
    }
    return {};
}

std::expected<void, SnapError> SnapshotStore::discard_dir(std::string_view id) const {
    const std::string dir = snap_join_path(snap_join_path(root_, "snapshots"), id);
    const std::string work_work = snap_join_path(snap_join_path(dir, "work"), "work");
    auto st = ovl::sys::stdfs::symlink_metadata(work_work);
    if (st && (st->st_mode & 0700) != 0700) {
        ::chmod(work_work.c_str(), 0700);
    }
    auto removed = ovl::sys::stdfs::remove_dir_all(dir);
    if (!removed && removed.error() != ENOENT) {
        // Go's os.RemoveAll returns the *PathError of the failed unlinkat:
        // "remove <dir>: unlinkat <dir>: <errno text>".
        return std::unexpected(err_io(removed.error(), "snapshot store: remove " + dir + ": unlinkat " + dir + ": " +
                                                           go_errno_text(removed.error())));
    }
    return {};
}

std::expected<std::vector<std::string>, SnapError> SnapshotStore::parent_paths(const MetaDoc &doc,
                                                                              std::string_view parent) const {
    std::vector<std::string> paths;
    std::set<std::string> seen;
    std::string current(parent);
    while (!current.empty()) {
        if (!seen.insert(current).second) {
            return std::unexpected(err_io(EINVAL, "snapshot store: parent cycle at " + go_quote(current)));
        }
        const SnapRecord *rec = by_name(doc, current);
        if (rec == nullptr) {
            return std::unexpected(wrap(SnapErrKind::NotFound, "parent " + go_quote(current) + ": snapshot: not found"));
        }
        paths.push_back(upper(rec->id));
        current = rec->parent;
    }
    return paths;
}

std::expected<std::vector<SnapMount>, SnapError> SnapshotStore::mount_of(const MetaDoc &doc, const SnapRecord &rec) const {
    auto parents = parent_paths(doc, rec.parent);
    if (!parents) {
        return std::unexpected(parents.error());
    }
    const SnapKind kind = kind_of(rec.kind);
    if (parents->empty()) {
        SnapMount mount;
        mount.source = upper(rec.id);
        mount.type = "bind";
        mount.options = {kind == SnapKind::View ? "ro" : "rw", "rbind"};
        return std::vector<SnapMount>{std::move(mount)};
    }
    if (kind == SnapKind::Active) {
        std::vector<std::string> opts = {"workdir=" + work(rec.id), "upperdir=" + upper(rec.id),
                                         "lowerdir=" + [&] {
                                             std::string joined;
                                             for (std::size_t i = 0; i < parents->size(); ++i) {
                                                 if (i != 0) {
                                                     joined.push_back(':');
                                                 }
                                                 joined += (*parents)[i];
                                             }
                                             return joined;
                                         }()};
        opts.insert(opts.end(), options_.begin(), options_.end());
        SnapMount mount;
        mount.type = "overlay";
        mount.source = "overlay";
        mount.options = std::move(opts);
        return std::vector<SnapMount>{std::move(mount)};
    }
    if (parents->size() == 1) {
        SnapMount mount;
        mount.source = (*parents)[0];
        mount.type = "bind";
        mount.options = {"ro", "rbind"};
        return std::vector<SnapMount>{std::move(mount)};
    }
    std::string joined;
    for (std::size_t i = 0; i < parents->size(); ++i) {
        if (i != 0) {
            joined.push_back(':');
        }
        joined += (*parents)[i];
    }
    std::vector<std::string> opts = {"lowerdir=" + joined};
    opts.insert(opts.end(), options_.begin(), options_.end());
    SnapMount mount;
    mount.type = "overlay";
    mount.source = "overlay";
    mount.options = std::move(opts);
    return std::vector<SnapMount>{std::move(mount)};
}

std::expected<std::vector<SnapMount>, SnapError> SnapshotStore::finish_create(SnapKind kind, std::string_view key,
                                                                              std::string_view parent) {
    auto doc = read_doc();
    if (!doc) {
        return std::unexpected(doc.error());
    }
    if (auto refused = refuse_unexplained(*doc); !refused) {
        return std::unexpected(refused.error());
    }
    if (auto recovered = recover_txn(); !recovered) {
        return std::unexpected(recovered.error());
    }
    doc = read_doc();
    if (!doc) {
        return std::unexpected(doc.error());
    }
    if (by_name(*doc, key) != nullptr) {
        return std::unexpected(wrap(SnapErrKind::AlreadyExists, "snapshot " + go_quote(key) + ": snapshot: already exists"));
    }
    if (!parent.empty()) {
        const SnapRecord *p = by_name(*doc, parent);
        if (p == nullptr) {
            return std::unexpected(wrap(SnapErrKind::NotFound, "parent " + go_quote(parent) + ": snapshot: not found"));
        }
        if (kind_of(p->kind) != SnapKind::Committed) {
            return std::unexpected(
                wrap(SnapErrKind::FailedPrecondition, "parent " + go_quote(parent) + " is not committed: snapshot: failed precondition"));
        }
    }
    auto id = alloc_id(*doc);
    if (!id) {
        return std::unexpected(id.error());
    }
    doc->has_txn = true;
    doc->txn = TxnRecord{"create", *id, std::string(key), std::string(parent), kind_name(kind)};
    if (auto saved = save_doc(*doc); !saved) {
        return std::unexpected(saved.error());
    }
    if (auto placed = place_dir(*id, kind); !placed) {
        return std::unexpected(placed.error());
    }
    if (!parent.empty()) {
        const SnapRecord *p = by_name(*doc, parent);
        auto src = ovl::sys::stdfs::metadata(upper(p->id));
        if (!src) {
            return std::unexpected(
                err_io(src.error(), "snapshot store: stat parent layer: " + ovl::sys::stdfs::io_error_text(src.error())));
        }
        if (::lchown(upper(*id).c_str(), src->st_uid, src->st_gid) != 0) {
            return std::unexpected(
                err_io(errno, "snapshot store: chown layer: " + ovl::sys::stdfs::io_error_text(errno)));
        }
    }
    const int64_t now = unix_nano();
    SnapRecord rec;
    rec.id = *id;
    rec.name = std::string(key);
    rec.parent = std::string(parent);
    rec.kind = kind_name(kind);
    rec.created = now;
    rec.updated = now;
    doc->snaps_nil = false;
    doc->snaps.push_back(rec);
    doc->has_txn = false;
    doc->txn = {};
    auto mounts = mount_of(*doc, doc->snaps.back());
    if (!mounts) {
        return std::unexpected(mounts.error());
    }
    if (auto saved = save_doc(*doc); !saved) {
        // The rename may already have published the name, in the file rather
        // than in the in-memory doc. Either way the directory stays: a named
        // directory must not be deleted, and an unnamed one is the transaction
        // recovery deletes on the next locked open.
        return std::unexpected(saved.error());
    }
    return mounts;
}

std::expected<void, SnapError> SnapshotStore::finish_remove(std::string_view key) {
    auto doc = read_doc();
    if (!doc) {
        return std::unexpected(doc.error());
    }
    if (auto refused = refuse_unexplained(*doc); !refused) {
        return refused;
    }
    if (auto recovered = recover_txn(); !recovered) {
        return recovered;
    }
    doc = read_doc();
    if (!doc) {
        return std::unexpected(doc.error());
    }
    const SnapRecord *rec = by_name(*doc, key);
    if (rec == nullptr) {
        return std::unexpected(not_found());
    }
    for (const SnapRecord &other : doc->snaps) {
        if (other.parent == key) {
            return std::unexpected(wrap(SnapErrKind::FailedPrecondition, "snapshot " + go_quote(key) + " has child " +
                                                                              go_quote(other.name) +
                                                                              ": snapshot: failed precondition"));
        }
    }
    const std::string id = rec->id;
    std::vector<SnapRecord> kept;
    kept.reserve(doc->snaps.size());
    for (const SnapRecord &other : doc->snaps) {
        if (other.name != key) {
            kept.push_back(other);
        }
    }
    doc->snaps = std::move(kept);
    doc->snaps_nil = false;
    doc->has_txn = true;
    doc->txn = TxnRecord{"remove", id, "", "", ""};
    if (auto saved = save_doc(*doc); !saved) {
        return saved;
    }
    if (auto removed = discard_dir(id); !removed) {
        return removed;
    }
    doc->has_txn = false;
    doc->txn = {};
    return save_doc(*doc);
}

std::expected<SnapshotStore, SnapError> SnapshotStore::open_meta(std::string root) {
    SnapshotStore store;
    store.root_ = std::move(root);
    store.options_ = overlay_options();
    auto opened = store.with_lock([&store]() -> std::expected<void, SnapError> {
        auto doc = store.read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        if (auto refused = store.refuse_unexplained(*doc); !refused) {
            return refused;
        }
        if (auto recovered = store.recover_txn(); !recovered) {
            return recovered;
        }
        const std::string path = snap_join_path(store.root_, kMetaName);
        auto bytes = ovl::sys::stdfs::read(path);
        if (!bytes) {
            if (bytes.error() != ENOENT) {
                return std::unexpected(err_io(bytes.error(), ovl::sys::stdfs::io_error_text(bytes.error())));
            }
        } else if (!trim_space(std::string(bytes->begin(), bytes->end())).empty()) {
            return {};
        }
        if (auto made = mkdir_mode(snap_join_path(store.root_, "snapshots"), 0700); !made) {
            return made;
        }
        return store.save_doc(MetaDoc{});
    });
    if (!opened) {
        return std::unexpected(opened.error());
    }
    return store;
}

std::expected<SnapshotStore, SnapError> SnapshotStore::open_shared(std::string root) {
    if (auto made = mkdir_mode(root, 0700); !made) {
        return std::unexpected(made.error());
    }
    const std::string path = snap_join_path(root, kBootLock);
    auto opened = ovl::sys::stdfs::open(path, O_CREAT | O_RDWR, 0600);
    if (!opened) {
        return std::unexpected(
            err_io(opened.error(), "snapshot store: open boot lock: " + ovl::sys::stdfs::io_error_text(opened.error())));
    }
    if (::flock(opened->as_raw_fd(), LOCK_SH) != 0) {
        return std::unexpected(err_io(errno, "snapshot store: lock boot: " + ovl::sys::stdfs::io_error_text(errno)));
    }
    auto store = open_meta(root);
    if (!store) {
        return std::unexpected(store.error());
    }
    store->boot_ = std::move(*opened);
    return store;
}

std::expected<SnapshotStore, SnapError> SnapshotStore::open_plugin(std::string root,
                                                                    const std::function<bool()> &before_open,
                                                                    const std::function<bool()> &stop) {
    if (auto made = mkdir_mode(root, 0700); !made) {
        return std::unexpected(made.error());
    }
    const std::string path = join_path(root, kBootLock);
    auto boot = ovl::sys::stdfs::open(path, O_CREAT | O_RDWR, 0600);
    if (!boot) {
        return std::unexpected(err_io(boot.error(), "snapshot store: open boot lock: " +
                                                        ovl::sys::stdfs::io_error_text(boot.error())));
    }
    while (::flock(boot->as_raw_fd(), LOCK_EX | LOCK_NB) != 0) {
        if (errno != EWOULDBLOCK && errno != EAGAIN) {
            return std::unexpected(err_io(errno, "snapshot store: lock boot: " + ovl::sys::stdfs::io_error_text(errno)));
        }
        if (stop()) {
            return std::unexpected(err_io(ECANCELED, "snapshot store: open cancelled"));
        }
        ::usleep(1000);
    }
    if (!before_open()) {
        return std::unexpected(err_io(ECANCELED, "snapshot store: open cancelled"));
    }
    auto store = open_meta(root);
    if (!store) {
        return std::unexpected(store.error());
    }
    store->boot_ = std::move(*boot);
    if (auto cleaned = store->cleanup(); !cleaned) {
        return std::unexpected(cleaned.error());
    }
    if (::flock(store->boot_.as_raw_fd(), LOCK_SH) != 0) {
        return std::unexpected(err_io(errno, "snapshot store: downgrade boot lock: " +
                                                  ovl::sys::stdfs::io_error_text(errno)));
    }
    return store;
}

void SnapshotStore::close() { boot_.reset(); }

std::expected<SnapInfo, SnapError> SnapshotStore::stat(std::string_view key) {
    SnapInfo info;
    auto ran = with_lock([&]() -> std::expected<void, SnapError> {
        auto doc = read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        if (auto refused = refuse_unexplained(*doc); !refused) {
            return refused;
        }
        if (auto recovered = recover_txn(); !recovered) {
            return recovered;
        }
        doc = read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        const SnapRecord *rec = by_name(*doc, key);
        if (rec == nullptr) {
            return std::unexpected(not_found());
        }
        info.name = rec->name;
        info.parent = rec->parent;
        info.kind = kind_of(rec->kind);
        info.created_ns = rec->created;
        info.updated_ns = rec->updated;
        return {};
    });
    if (!ran) {
        return std::unexpected(ran.error());
    }
    return info;
}

std::expected<SnapUsage, SnapError> SnapshotStore::usage(std::string_view key, const CancelContext *ctx) {
    if (ctx == nullptr || (!ctx->has_deadline && ctx->cancelled == nullptr)) {
        return usage_impl(key, nullptr);
    }
    if (ctx->done()) {
        return std::unexpected(context_error(*ctx));
    }
    // The bounded call runs on its own thread, the pattern of bounded_fs
    // (commands.cpp:8711): a store blocked in flock or on a hung filesystem
    // holds that thread, not the caller, and every caller past the bound gets
    // ctx's own error. The call is abandoned, not cancelled, so the worker
    // owns its copy of the store and stops at the next ctx check once the
    // waiter returns.
    struct UsageSlot {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        std::expected<SnapUsage, SnapError> result = SnapUsage{};
    };
    auto slot = std::make_shared<UsageSlot>();
    auto abandoned = std::make_shared<std::atomic<bool>>(false);
    CancelContext worker_ctx;
    worker_ctx.has_deadline = ctx->has_deadline;
    worker_ctx.deadline = ctx->deadline;
    worker_ctx.cancelled = abandoned.get();
    std::string root = root_;
    std::string name(key);
    std::thread([slot, abandoned, root = std::move(root), name = std::move(name), worker_ctx]() {
        SnapshotStore local;
        local.root_ = root;
        auto result = local.usage_impl(name, &worker_ctx);
        {
            std::lock_guard<std::mutex> lock(slot->mu);
            slot->result = std::move(result);
            slot->done = true;
        }
        slot->cv.notify_all();
    }).detach();
    std::unique_lock<std::mutex> lock(slot->mu);
    for (;;) {
        const bool finished = ctx->cancelled != nullptr
                                  ? slot->cv.wait_for(lock, std::chrono::milliseconds(10), [&] { return slot->done; })
                                  : slot->cv.wait_until(lock, ctx->deadline, [&] { return slot->done; });
        if (finished) {
            return std::move(slot->result);
        }
        if (ctx->done()) {
            abandoned->store(true);
            if (slot->done) {
                return std::move(slot->result);
            }
            return std::unexpected(context_error(*ctx));
        }
    }
}

std::expected<SnapUsage, SnapError> SnapshotStore::usage_impl(std::string_view key, const CancelContext *ctx) {
    if (ctx != nullptr && ctx->done()) {
        return std::unexpected(context_error(*ctx));
    }
    SnapRecord rec;
    bool found = false;
    auto ran = with_lock([&]() -> std::expected<void, SnapError> {
        auto doc = read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        if (auto refused = refuse_unexplained(*doc); !refused) {
            return refused;
        }
        if (auto recovered = recover_txn(); !recovered) {
            return recovered;
        }
        doc = read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        const SnapRecord *got = by_name(*doc, key);
        if (got == nullptr) {
            return std::unexpected(not_found());
        }
        rec = *got;
        found = true;
        return {};
    });
    if (!ran || !found) {
        return std::unexpected(ran ? not_found() : ran.error());
    }
    if (kind_of(rec.kind) == SnapKind::Active) {
        auto live = disk_usage(upper(rec.id), ctx);
        if (!live) {
            return std::unexpected(err_io(live.error().errno_value, "snapshot " + go_quote(key) + " upper " + upper(rec.id) +
                                                                        ": " + live.error().text));
        }
        return *live;
    }
    return SnapUsage{rec.inodes, rec.size};
}

std::expected<std::vector<SnapMount>, SnapError> SnapshotStore::mounts(std::string_view key) {
    std::vector<SnapMount> out;
    auto ran = with_lock([&]() -> std::expected<void, SnapError> {
        auto doc = read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        if (auto refused = refuse_unexplained(*doc); !refused) {
            return refused;
        }
        if (auto recovered = recover_txn(); !recovered) {
            return recovered;
        }
        doc = read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        const SnapRecord *rec = by_name(*doc, key);
        if (rec == nullptr) {
            return std::unexpected(not_found());
        }
        auto got = mount_of(*doc, *rec);
        if (!got) {
            return std::unexpected(got.error());
        }
        out = std::move(*got);
        return {};
    });
    if (!ran) {
        return std::unexpected(ran.error());
    }
    return out;
}

std::expected<std::vector<SnapMount>, SnapError> SnapshotStore::prepare(std::string_view key, std::string_view parent) {
    if (key.empty()) {
        return std::unexpected(err_io(EINVAL, "snapshot store: empty snapshot name"));
    }
    std::vector<SnapMount> out;
    auto ran = with_lock([&]() -> std::expected<void, SnapError> {
        auto got = finish_create(SnapKind::Active, key, parent);
        if (!got) {
            return std::unexpected(got.error());
        }
        out = std::move(*got);
        return {};
    });
    if (!ran) {
        return std::unexpected(ran.error());
    }
    return out;
}

std::expected<std::vector<SnapMount>, SnapError> SnapshotStore::view(std::string_view key, std::string_view parent) {
    if (key.empty()) {
        return std::unexpected(err_io(EINVAL, "snapshot store: empty snapshot name"));
    }
    std::vector<SnapMount> out;
    auto ran = with_lock([&]() -> std::expected<void, SnapError> {
        auto got = finish_create(SnapKind::View, key, parent);
        if (!got) {
            return std::unexpected(got.error());
        }
        out = std::move(*got);
        return {};
    });
    if (!ran) {
        return std::unexpected(ran.error());
    }
    return out;
}

std::expected<void, SnapError> SnapshotStore::commit(std::string_view name, std::string_view key) {
    if (name.empty() || key.empty()) {
        return std::unexpected(err_io(EINVAL, "snapshot store: empty snapshot name"));
    }
    std::string id;
    auto looked = with_lock([&]() -> std::expected<void, SnapError> {
        auto doc = read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        if (auto refused = refuse_unexplained(*doc); !refused) {
            return refused;
        }
        if (auto recovered = recover_txn(); !recovered) {
            return recovered;
        }
        doc = read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        const SnapRecord *rec = by_name(*doc, key);
        if (rec == nullptr) {
            return std::unexpected(wrap(SnapErrKind::NotFound, "snapshot " + go_quote(key) + ": snapshot: not found"));
        }
        if (kind_of(rec->kind) != SnapKind::Active) {
            return std::unexpected(wrap(SnapErrKind::FailedPrecondition, "snapshot " + go_quote(key) + " is " + rec->kind +
                                                                              ", not active: snapshot: failed precondition"));
        }
        id = rec->id;
        return {};
    });
    if (!looked) {
        return looked;
    }
    auto usage = disk_usage(upper(id));
    if (!usage) {
        return std::unexpected(
            err_io(usage.error().errno_value, "snapshot store: usage of " + go_quote(key) + ": " + usage.error().text));
    }
    return with_lock([&]() -> std::expected<void, SnapError> {
        auto doc = read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        if (auto refused = refuse_unexplained(*doc); !refused) {
            return refused;
        }
        if (auto recovered = recover_txn(); !recovered) {
            return recovered;
        }
        doc = read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        if (by_name(*doc, name) != nullptr) {
            return std::unexpected(wrap(SnapErrKind::AlreadyExists, "snapshot " + go_quote(name) + ": snapshot: already exists"));
        }
        SnapRecord *rec = by_name(*doc, key);
        if (rec == nullptr) {
            return std::unexpected(wrap(SnapErrKind::NotFound, "snapshot " + go_quote(key) + ": snapshot: not found"));
        }
        if (kind_of(rec->kind) != SnapKind::Active || rec->id != id) {
            return std::unexpected(wrap(SnapErrKind::FailedPrecondition,
                                        "snapshot " + go_quote(key) +
                                            " changed while it was measured: snapshot: failed precondition"));
        }
        rec->name = std::string(name);
        rec->kind = kind_name(SnapKind::Committed);
        rec->size = usage->size;
        rec->inodes = usage->inodes;
        rec->updated = unix_nano();
        return save_doc(*doc);
    });
}

std::expected<void, SnapError> SnapshotStore::remove(std::string_view key) {
    return with_lock([&]() { return finish_remove(key); });
}

std::expected<void, SnapError> SnapshotStore::walk(const WalkFn &fn, const std::vector<std::string> &filters) {
    if (!filters.empty()) {
        std::string listed = "[";
        for (std::size_t i = 0; i < filters.size(); ++i) {
            if (i != 0) {
                listed.push_back(' ');
            }
            listed += filters[i];
        }
        listed.push_back(']');
        return std::unexpected(err_io(EINVAL, "snapshot store: filters are not used by any caller (" + listed + ")"));
    }
    std::vector<SnapInfo> infos;
    auto ran = with_lock([&]() -> std::expected<void, SnapError> {
        auto doc = read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        if (auto refused = refuse_unexplained(*doc); !refused) {
            return refused;
        }
        if (auto recovered = recover_txn(); !recovered) {
            return recovered;
        }
        doc = read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        infos.reserve(doc->snaps.size());
        for (const SnapRecord &rec : doc->snaps) {
            SnapInfo info;
            info.name = rec.name;
            info.parent = rec.parent;
            info.kind = kind_of(rec.kind);
            info.created_ns = rec.created;
            info.updated_ns = rec.updated;
            infos.push_back(std::move(info));
        }
        return {};
    });
    if (!ran) {
        return ran;
    }
    for (const SnapInfo &info : infos) {
        if (auto stepped = fn(info); !stepped) {
            return stepped;
        }
    }
    return {};
}

std::expected<void, SnapError> SnapshotStore::cleanup() {
    return with_lock([&]() -> std::expected<void, SnapError> {
        auto doc = read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        if (auto refused = refuse_unexplained(*doc); !refused) {
            return refused;
        }
        return recover_txn();
    });
}

std::expected<void, SnapError> check_metadata(std::string_view root) {
    SnapshotStore store;
    store.root_ = std::string(root);
    return store.with_lock([&store]() -> std::expected<void, SnapError> {
        auto doc = store.read_doc();
        if (!doc) {
            return std::unexpected(doc.error());
        }
        return store.refuse_unexplained(*doc);
    });
}

std::expected<uint64_t, SnapError> backend_usage(SnapshotStore &store) {
    std::vector<std::string> names;
    auto walked = store.walk([&](const SnapInfo &info) -> std::expected<void, SnapError> {
        if (info.kind != SnapKind::View) {
            names.push_back(info.name);
        }
        return {};
    });
    if (!walked) {
        return std::unexpected(walked.error());
    }
    uint64_t total = 0;
    for (const std::string &name : names) {
        auto usage = store.usage(name);
        if (!usage) {
            if (usage.error().is_not_found()) {
                continue;
            }
            return std::unexpected(err_io(usage.error().errno_value, "usage of " + go_quote(name) + ": " + usage.error().text));
        }
        if (usage->size > 0) {
            total += static_cast<uint64_t>(usage->size);
        }
    }
    return total;
}

} // namespace ws

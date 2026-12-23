// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/journal_folder.hpp"

#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "core/control_config.hpp"
#include "core/control_protocol.hpp"
#include "core/json_go.hpp"

namespace ws {
namespace {

using Field = std::pair<std::string, json::Value>;
using Fields = std::vector<Field>;

void put_string(Fields &out, const char *key, const std::string &value, bool omitempty) {
    if (omitempty && value.empty()) {
        return;
    }
    out.emplace_back(key, json::Value::string(value));
}

void put_int(Fields &out, const char *key, int64_t value, bool omitempty) {
    if (omitempty && value == 0) {
        return;
    }
    out.emplace_back(key, json::Value::integer(value));
}

// Go's uint64 marshals its digits; a value past int64 needs Value::number.
void put_uint(Fields &out, const char *key, uint64_t value, bool omitempty) {
    if (omitempty && value == 0) {
        return;
    }
    if (value <= static_cast<uint64_t>(INT64_MAX)) {
        out.emplace_back(key, json::Value::integer(static_cast<int64_t>(value)));
    } else {
        out.emplace_back(key, json::Value::number(std::to_string(value)));
    }
}

void put_bool(Fields &out, const char *key, bool value, bool omitempty) {
    if (omitempty && !value) {
        return;
    }
    out.emplace_back(key, json::Value::boolean(value));
}

void put_strings(Fields &out, const char *key, const std::vector<std::string> &value, bool omitempty) {
    // encoding/json omitempty treats a nil slice and an empty slice as empty.
    // This writer has no nil slice: an empty vector is `[]` when the field
    // has no omitempty, and is dropped when it does. The goldens' non-empty
    // slices and the minimal rechain (lowers absent) both match.
    if (omitempty && value.empty()) {
        return;
    }
    out.emplace_back(key, json::Value::strings(value));
}

IoError err_at(std::string_view path, std::string_view why) {
    return IoError{EINVAL, std::string(path) + ": " + std::string(why)};
}

// Converts to whatever std::expected<T, IoError> the caller returns, so a
// parse failure does not have to name T at every site.
struct Refuse {
    std::string text;
    template <typename T>
    operator std::expected<T, IoError>() const {
        return std::unexpected(IoError{EINVAL, text});
    }
};

Refuse bad(std::string_view path, std::string_view why) {
    return Refuse{std::string(path) + ": " + std::string(why)};
}

std::expected<json::Value, IoError> parse_object(std::string_view bytes, std::string_view path) {
    auto parsed = json::parse(bytes);
    if (!parsed) {
        return std::unexpected(err_at(path, parsed.error()));
    }
    if (!parsed->is_object()) {
        return std::unexpected(err_at(path, "journal is not a JSON object"));
    }
    return std::move(*parsed);
}

const json::Value *field(const json::Value &obj, std::string_view key) { return obj.field(key); }

std::expected<std::string, IoError> take_string(const json::Value &obj, const char *key,
                                                std::string_view path) {
    const json::Value *v = field(obj, key);
    if (v == nullptr || v->is_null()) {
        return std::string{};
    }
    if (v->kind() != json::Value::Kind::String) {
        return std::unexpected(err_at(path, std::string(key) + " is not a string"));
    }
    return v->str();
}

// Go's uint64 field decode: the digits of a JSON integer in uint64 range.
std::expected<uint64_t, IoError> take_uint(const json::Value &obj, const char *key, std::string_view path) {
    const json::Value *v = field(obj, key);
    if (v == nullptr || v->is_null()) {
        return uint64_t{0};
    }
    if (v->kind() != json::Value::Kind::Int) {
        return std::unexpected(err_at(path, std::string(key) + " is not an integer"));
    }
    const std::string &text = v->number_text();
    if (text.empty() || text[0] < '0' || text[0] > '9') {
        return std::unexpected(err_at(path, std::string(key) + " is not an integer"));
    }
    constexpr uint64_t kMax = ~uint64_t{0};
    uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::unexpected(err_at(path, std::string(key) + " is not an integer"));
        }
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (value > (kMax - digit) / 10) {
            return std::unexpected(err_at(path, std::string(key) + " is not an integer"));
        }
        value = value * 10 + digit;
    }
    return value;
}

std::expected<int64_t, IoError> take_int(const json::Value &obj, const char *key, std::string_view path) {
    const json::Value *v = field(obj, key);
    if (v == nullptr || v->is_null()) {
        return 0;
    }
    if (v->kind() != json::Value::Kind::Int) {
        return std::unexpected(err_at(path, std::string(key) + " is not an integer"));
    }
    return v->integer();
}

std::expected<bool, IoError> take_bool(const json::Value &obj, const char *key, std::string_view path) {
    const json::Value *v = field(obj, key);
    if (v == nullptr || v->is_null()) {
        return false;
    }
    if (v->kind() != json::Value::Kind::Bool) {
        return std::unexpected(err_at(path, std::string(key) + " is not a bool"));
    }
    return v->boolean();
}

std::expected<std::vector<std::string>, IoError> take_strings(const json::Value &obj, const char *key,
                                                              std::string_view path) {
    const json::Value *v = field(obj, key);
    if (v == nullptr || v->is_null()) {
        return std::vector<std::string>{};
    }
    if (!v->is_array()) {
        return std::unexpected(err_at(path, std::string(key) + " is not an array"));
    }
    std::vector<std::string> out;
    for (const json::Value &item : v->array()) {
        // encoding/json decodes null into a string element as the zero value.
        if (item.is_null()) {
            out.emplace_back();
            continue;
        }
        if (item.kind() != json::Value::Kind::String) {
            return std::unexpected(err_at(path, std::string(key) + " holds a non-string"));
        }
        out.push_back(item.str());
    }
    return out;
}

json::Value pending_json(const FolderPending &p) {
    Fields f;
    put_string(f, "op", p.op, false);
    put_strings(f, "paths", p.paths, true);
    put_string(f, "base", p.base, true);
    put_string(f, "old_base", p.old_base, true);
    put_strings(f, "new_lowers", p.new_lowers, true);
    put_string(f, "dir", p.dir, true);
    return json::Value::object(std::move(f));
}

json::Value lost_json(const FolderLost &p) {
    return json::Value::object({
        {"at", json::Value::string(p.at)},
        {"reason", json::Value::string(p.reason)},
        {"store", json::Value::string(p.store)},
    });
}

json::Value restored_json(const FolderRestored &p) {
    Fields f;
    put_string(f, "at", p.at, false);
    put_string(f, "shadow", p.shadow, false);
    put_string(f, "shadow_taken", p.shadow_taken, false);
    put_string(f, "old_base", p.old_base, false);
    put_string(f, "base", p.base, false);
    put_string(f, "head", p.head, false);
    put_int(f, "written", p.written, false);
    put_strings(f, "conflicts", p.conflicts, true);
    put_strings(f, "kept", p.kept, false);
    put_strings(f, "lost", p.lost, false);
    return json::Value::object(std::move(f));
}

json::Value lease_json(const FolderLease &p) {
    Fields f;
    put_int(f, "pid", p.pid, false);
    put_int(f, "start", p.start, false);
    put_int(f, "uid", p.uid, false);
    put_string(f, "label", p.label, true);
    put_string(f, "at", p.at, false);
    put_int(f, "renewed", p.renewed, false);
    return json::Value::object(std::move(f));
}

json::Value cleaned_json(const FolderCleaned &p) {
    Fields f;
    f.emplace_back("base", json::Value::string(p.base));
    f.emplace_back("files", json::Value::integer(p.files));
    put_uint(f, "bytes", p.bytes, false);
    return json::Value::object(std::move(f));
}

json::Value shadow_json(const FolderShadow &p) {
    Fields f;
    put_string(f, "commit", p.commit, false);
    put_string(f, "taken", p.taken, false);
    put_string(f, "checked", p.checked, false);
    put_int(f, "stamp", p.stamp, false);
    put_bool(f, "clean", p.clean, false);
    put_strings(f, "ignored_work", p.ignored_work, true);
    put_strings(f, "git_work", p.git_work, true);
    put_string(f, "gitstate", p.gitstate, true);
    put_int(f, "bytes", p.bytes, true);
    return json::Value::object(std::move(f));
}

json::Value refused_json(const FolderShadowRefused &p) {
    return json::Value::object({
        {"at", json::Value::string(p.at)},
        {"bytes", json::Value::integer(p.bytes)},
        {"cap", json::Value::integer(p.cap)},
        {"reason", json::Value::string(p.reason)},
    });
}

json::Value waiting_json(const FolderWaiting &p) {
    Fields f;
    put_string(f, "at", p.at, false);
    put_string(f, "reason", p.reason, false);
    put_int(f, "stamp", p.stamp, true);
    put_string(f, "base", p.base, true);
    return json::Value::object(std::move(f));
}

json::Value git_json(const FolderGit &p) {
    Fields f;
    put_string(f, "base", p.base, false);
    put_string(f, "gen_commit", p.gen_commit, false);
    put_string(f, "head", p.head, false);
    put_strings(f, "materialized", p.materialized, true);
    put_strings(f, "conflicts", p.conflicts, true);
    put_string(f, "sent_objects", p.sent_objects, true);
    put_string(f, "repo", p.repo, false);
    put_string(f, "repo_parent", p.repo_parent, false);
    put_string(f, "repo_mount", p.repo_mount, false);
    put_string(f, "empty_hooks", p.empty_hooks, false);
    put_string(f, "canonical", p.canonical, false);
    put_int(f, "rechains", p.rechains, false);
    if (p.cleaned) {
        f.emplace_back("cleaned", cleaned_json(*p.cleaned));
    }
    if (p.shadow) {
        f.emplace_back("shadow", shadow_json(*p.shadow));
    }
    if (p.shadow_refused) {
        f.emplace_back("shadow_refused", refused_json(*p.shadow_refused));
    }
    if (p.waiting) {
        f.emplace_back("waiting", waiting_json(*p.waiting));
    }
    if (p.waiting_rechain) {
        f.emplace_back("waiting_rechain", waiting_json(*p.waiting_rechain));
    }
    return json::Value::object(std::move(f));
}

json::Value record_json(const FolderRecord &r) {
    Fields f;
    put_string(f, "id", r.id, false);
    put_string(f, "project", r.project, false);
    put_int(f, "owner_uid", r.owner_uid, false);
    put_int(f, "owner_gid", r.owner_gid, false);
    put_string(f, "kind", r.kind, true);
    put_string(f, "generation", r.generation, false);
    if (r.lowers_null) {
        f.emplace_back("lowers", json::Value::null());
    } else {
        put_strings(f, "lowers", r.lowers, false);
    }
    put_string(f, "view", r.view, false);
    put_int(f, "views", r.views, false);
    put_string(f, "mount", r.mount, false);
    put_string(f, "parent", r.parent, false);
    put_string(f, "path_in_container", r.path_in_container, false);
    put_string(f, "store", r.store, false);
    put_int(f, "max_upper_bytes", r.max_upper_bytes, false);
    put_int(f, "trash_max_bytes", r.trash_max_bytes, false);
    put_string(f, "created", r.created, false);
    put_strings(f, "build_dirs", r.build_dirs, true);
    put_strings(f, "ignored_work", r.ignored_work, true);
    if (r.pending) {
        f.emplace_back("pending", pending_json(*r.pending));
    }
    if (r.lost) {
        f.emplace_back("lost", lost_json(*r.lost));
    }
    if (r.restored) {
        f.emplace_back("restored", restored_json(*r.restored));
    }
    if (r.snapshot) {
        f.emplace_back("snapshot", folder_snapshot_json(*r.snapshot));
    }
    if (r.snapshot_error) {
        f.emplace_back("snapshot_error", folder_snapshot_error_json(*r.snapshot_error));
    }
    if (r.lease) {
        f.emplace_back("lease", lease_json(*r.lease));
    }
    if (r.git) {
        f.emplace_back("git", git_json(*r.git));
    } else {
        f.emplace_back("git", json::Value::null());
    }
    return json::Value::object(std::move(f));
}

std::expected<FolderPending, IoError> pending_from(const json::Value &obj, std::string_view path) {
    FolderPending p;
    auto op = take_string(obj, "op", path);
    auto paths = take_strings(obj, "paths", path);
    auto base = take_string(obj, "base", path);
    auto old_base = take_string(obj, "old_base", path);
    auto new_lowers = take_strings(obj, "new_lowers", path);
    auto dir = take_string(obj, "dir", path);
    if (!op || !paths || !base || !old_base || !new_lowers || !dir) {
        return bad(path, "pending");
    }
    p.op = std::move(*op);
    p.paths = std::move(*paths);
    p.base = std::move(*base);
    p.old_base = std::move(*old_base);
    p.new_lowers = std::move(*new_lowers);
    p.dir = std::move(*dir);
    return p;
}

std::expected<FolderSnapshot, IoError> snapshot_from(const json::Value &obj, std::string_view path) {
    FolderSnapshot p;
    auto dir = take_string(obj, "dir", path);
    auto taken = take_string(obj, "taken", path);
    auto state = take_string(obj, "state", path);
    auto entries = take_uint(obj, "entries", path);
    auto copied = take_uint(obj, "copied_bytes", path);
    auto reflinked = take_uint(obj, "reflinked_bytes", path);
    auto paused = take_int(obj, "paused_us", path);
    auto mapped = take_bool(obj, "mapped_flushed", path);
    auto sockets = take_strings(obj, "sockets", path);
    if (!dir || !taken || !state || !entries || !copied || !reflinked || !paused || !mapped || !sockets) {
        return bad(path, "snapshot");
    }
    p.dir = std::move(*dir);
    p.taken = std::move(*taken);
    p.state = std::move(*state);
    p.entries = *entries;
    p.copied_bytes = *copied;
    p.reflinked_bytes = *reflinked;
    p.paused_us = *paused;
    p.mapped_flushed = *mapped;
    p.sockets = std::move(*sockets);
    return p;
}

std::expected<FolderSnapshotError, IoError> snapshot_error_from(const json::Value &obj, std::string_view path) {
    auto at = take_string(obj, "at", path);
    auto reason = take_string(obj, "reason", path);
    if (!at || !reason) {
        return bad(path, "snapshot_error");
    }
    return FolderSnapshotError{std::move(*at), std::move(*reason)};
}

std::expected<FolderLost, IoError> lost_from(const json::Value &obj, std::string_view path) {
    FolderLost p;
    auto at = take_string(obj, "at", path);
    auto reason = take_string(obj, "reason", path);
    auto store = take_string(obj, "store", path);
    if (!at || !reason || !store) {
        return bad(path, "lost");
    }
    p.at = std::move(*at);
    p.reason = std::move(*reason);
    p.store = std::move(*store);
    return p;
}

std::expected<FolderRestored, IoError> restored_from(const json::Value &obj, std::string_view path) {
    FolderRestored p;
    auto at = take_string(obj, "at", path);
    auto shadow = take_string(obj, "shadow", path);
    auto shadow_taken = take_string(obj, "shadow_taken", path);
    auto old_base = take_string(obj, "old_base", path);
    auto base = take_string(obj, "base", path);
    auto head = take_string(obj, "head", path);
    auto written = take_int(obj, "written", path);
    auto conflicts = take_strings(obj, "conflicts", path);
    auto kept = take_strings(obj, "kept", path);
    auto lost = take_strings(obj, "lost", path);
    if (!at || !shadow || !shadow_taken || !old_base || !base || !head || !written || !conflicts || !kept ||
        !lost) {
        return bad(path, "restored");
    }
    p.at = std::move(*at);
    p.shadow = std::move(*shadow);
    p.shadow_taken = std::move(*shadow_taken);
    p.old_base = std::move(*old_base);
    p.base = std::move(*base);
    p.head = std::move(*head);
    p.written = *written;
    p.conflicts = std::move(*conflicts);
    p.kept = std::move(*kept);
    p.lost = std::move(*lost);
    return p;
}

std::expected<FolderLease, IoError> lease_from(const json::Value &obj, std::string_view path) {
    FolderLease p;
    auto pid = take_int(obj, "pid", path);
    auto start = take_int(obj, "start", path);
    auto uid = take_int(obj, "uid", path);
    auto label = take_string(obj, "label", path);
    auto at = take_string(obj, "at", path);
    auto renewed = take_int(obj, "renewed", path);
    if (!pid || !start || !uid || !label || !at || !renewed) {
        return bad(path, "lease");
    }
    p.pid = *pid;
    p.start = *start;
    p.uid = *uid;
    p.label = std::move(*label);
    p.at = std::move(*at);
    p.renewed = *renewed;
    return p;
}

std::expected<FolderCleaned, IoError> cleaned_from(const json::Value &obj, std::string_view path) {
    FolderCleaned p;
    auto base = take_string(obj, "base", path);
    auto files = take_int(obj, "files", path);
    auto bytes = take_uint(obj, "bytes", path);
    if (!base || !files || !bytes) {
        return bad(path, "cleaned");
    }
    p.base = std::move(*base);
    p.files = *files;
    p.bytes = *bytes;
    return p;
}

std::expected<FolderShadow, IoError> shadow_from(const json::Value &obj, std::string_view path) {
    FolderShadow p;
    auto commit = take_string(obj, "commit", path);
    auto taken = take_string(obj, "taken", path);
    auto checked = take_string(obj, "checked", path);
    auto stamp = take_int(obj, "stamp", path);
    auto clean = take_bool(obj, "clean", path);
    auto ignored = take_strings(obj, "ignored_work", path);
    auto git_work = take_strings(obj, "git_work", path);
    auto gitstate = take_string(obj, "gitstate", path);
    auto bytes = take_int(obj, "bytes", path);
    if (!commit || !taken || !checked || !stamp || !clean || !ignored || !git_work || !gitstate || !bytes) {
        return bad(path, "shadow");
    }
    p.commit = std::move(*commit);
    p.taken = std::move(*taken);
    p.checked = std::move(*checked);
    p.stamp = *stamp;
    p.clean = *clean;
    p.ignored_work = std::move(*ignored);
    p.git_work = std::move(*git_work);
    p.gitstate = std::move(*gitstate);
    p.bytes = *bytes;
    return p;
}

std::expected<FolderShadowRefused, IoError> refused_from(const json::Value &obj, std::string_view path) {
    FolderShadowRefused p;
    auto at = take_string(obj, "at", path);
    auto bytes = take_int(obj, "bytes", path);
    auto cap = take_int(obj, "cap", path);
    auto reason = take_string(obj, "reason", path);
    if (!at || !bytes || !cap || !reason) {
        return bad(path, "shadow_refused");
    }
    p.at = std::move(*at);
    p.bytes = *bytes;
    p.cap = *cap;
    p.reason = std::move(*reason);
    return p;
}

std::expected<FolderWaiting, IoError> waiting_from(const json::Value &obj, std::string_view path) {
    FolderWaiting p;
    auto at = take_string(obj, "at", path);
    auto reason = take_string(obj, "reason", path);
    auto stamp = take_int(obj, "stamp", path);
    auto base = take_string(obj, "base", path);
    if (!at || !reason || !stamp || !base) {
        return bad(path, "waiting");
    }
    p.at = std::move(*at);
    p.reason = std::move(*reason);
    p.stamp = *stamp;
    p.base = std::move(*base);
    return p;
}

template <typename T>
std::expected<std::optional<T>, IoError> optional_object(const json::Value &obj, const char *key,
                                                         std::string_view path,
                                                         std::expected<T, IoError> (*from)(const json::Value &,
                                                                                           std::string_view)) {
    const json::Value *v = field(obj, key);
    if (v == nullptr || v->is_null()) {
        return std::optional<T>{};
    }
    if (!v->is_object()) {
        return bad(path, std::string(key) + " is not an object");
    }
    auto parsed = from(*v, path);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    return std::optional<T>{std::move(*parsed)};
}

std::expected<FolderGit, IoError> git_from(const json::Value &obj, std::string_view path) {
    FolderGit p;
    auto base = take_string(obj, "base", path);
    auto gen = take_string(obj, "gen_commit", path);
    auto head = take_string(obj, "head", path);
    auto materialized = take_strings(obj, "materialized", path);
    auto conflicts = take_strings(obj, "conflicts", path);
    auto sent = take_string(obj, "sent_objects", path);
    auto repo = take_string(obj, "repo", path);
    auto repo_parent = take_string(obj, "repo_parent", path);
    auto repo_mount = take_string(obj, "repo_mount", path);
    auto hooks = take_string(obj, "empty_hooks", path);
    auto canonical = take_string(obj, "canonical", path);
    auto rechains = take_int(obj, "rechains", path);
    if (!base || !gen || !head || !materialized || !conflicts || !sent || !repo || !repo_parent || !repo_mount ||
        !hooks || !canonical || !rechains) {
        return bad(path, "git");
    }
    auto cleaned = optional_object<FolderCleaned>(obj, "cleaned", path, cleaned_from);
    auto shadow = optional_object<FolderShadow>(obj, "shadow", path, shadow_from);
    auto refused = optional_object<FolderShadowRefused>(obj, "shadow_refused", path, refused_from);
    auto waiting = optional_object<FolderWaiting>(obj, "waiting", path, waiting_from);
    auto waiting_rechain = optional_object<FolderWaiting>(obj, "waiting_rechain", path, waiting_from);
    if (!cleaned || !shadow || !refused || !waiting || !waiting_rechain) {
        return bad(path, "git");
    }
    p.base = std::move(*base);
    p.gen_commit = std::move(*gen);
    p.head = std::move(*head);
    p.materialized = std::move(*materialized);
    p.conflicts = std::move(*conflicts);
    p.sent_objects = std::move(*sent);
    p.repo = std::move(*repo);
    p.repo_parent = std::move(*repo_parent);
    p.repo_mount = std::move(*repo_mount);
    p.empty_hooks = std::move(*hooks);
    p.canonical = std::move(*canonical);
    p.rechains = *rechains;
    p.cleaned = std::move(*cleaned);
    p.shadow = std::move(*shadow);
    p.shadow_refused = std::move(*refused);
    p.waiting = std::move(*waiting);
    p.waiting_rechain = std::move(*waiting_rechain);
    return p;
}

std::expected<FolderRecord, IoError> record_from(const json::Value &obj, std::string_view path) {
    FolderRecord r;
    auto id = take_string(obj, "id", path);
    auto project = take_string(obj, "project", path);
    auto owner_uid = take_int(obj, "owner_uid", path);
    auto owner_gid = take_int(obj, "owner_gid", path);
    auto kind = take_string(obj, "kind", path);
    auto generation = take_string(obj, "generation", path);
    const json::Value *lowers_field = field(obj, "lowers");
    const bool lowers_null = lowers_field == nullptr || lowers_field->is_null();
    auto lowers = take_strings(obj, "lowers", path);
    auto view = take_string(obj, "view", path);
    auto views = take_int(obj, "views", path);
    auto mount = take_string(obj, "mount", path);
    auto parent = take_string(obj, "parent", path);
    auto path_in = take_string(obj, "path_in_container", path);
    auto store = take_string(obj, "store", path);
    auto max_upper = take_int(obj, "max_upper_bytes", path);
    auto trash = take_int(obj, "trash_max_bytes", path);
    auto created = take_string(obj, "created", path);
    auto build_dirs = take_strings(obj, "build_dirs", path);
    auto ignored = take_strings(obj, "ignored_work", path);
    if (!id || !project || !owner_uid || !owner_gid || !kind || !generation || !lowers || !view || !views ||
        !mount || !parent || !path_in || !store || !max_upper || !trash || !created || !build_dirs || !ignored) {
        return bad(path, "folder record");
    }
    auto pending = optional_object<FolderPending>(obj, "pending", path, pending_from);
    auto lost = optional_object<FolderLost>(obj, "lost", path, lost_from);
    auto restored = optional_object<FolderRestored>(obj, "restored", path, restored_from);
    auto snapshot = optional_object<FolderSnapshot>(obj, "snapshot", path, snapshot_from);
    auto snapshot_error = optional_object<FolderSnapshotError>(obj, "snapshot_error", path, snapshot_error_from);
    auto lease = optional_object<FolderLease>(obj, "lease", path, lease_from);
    if (!pending || !lost || !restored || !snapshot || !snapshot_error || !lease) {
        return bad(path, "folder record");
    }
    const json::Value *git = field(obj, "git");
    std::optional<FolderGit> git_value;
    if (git != nullptr && !git->is_null()) {
        if (!git->is_object()) {
            return bad(path, "git is not an object");
        }
        auto parsed = git_from(*git, path);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        git_value = std::move(*parsed);
    }
    r.id = std::move(*id);
    r.project = std::move(*project);
    r.owner_uid = *owner_uid;
    r.owner_gid = *owner_gid;
    r.kind = std::move(*kind);
    r.generation = std::move(*generation);
    r.lowers = std::move(*lowers);
    r.lowers_null = lowers_null;
    r.view = std::move(*view);
    r.views = *views;
    r.mount = std::move(*mount);
    r.parent = std::move(*parent);
    r.path_in_container = std::move(*path_in);
    r.store = std::move(*store);
    r.max_upper_bytes = *max_upper;
    r.trash_max_bytes = *trash;
    r.created = std::move(*created);
    r.build_dirs = std::move(*build_dirs);
    r.ignored_work = std::move(*ignored);
    r.pending = std::move(*pending);
    r.lost = std::move(*lost);
    r.restored = std::move(*restored);
    r.snapshot = std::move(*snapshot);
    r.snapshot_error = std::move(*snapshot_error);
    r.lease = std::move(*lease);
    r.git = std::move(git_value);
    return r;
}

std::string with_newline(std::string body) {
    body.push_back('\n');
    return body;
}

std::expected<void, IoError> write_record(std::string_view path, const FolderRecord &record) {
    return write_exact(path, with_newline(record_json(record).dump()));
}

std::expected<FolderRecord, IoError> read_record(std::string_view path) {
    auto bytes = read_exact(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    auto obj = parse_object(*bytes, path);
    if (!obj) {
        return std::unexpected(obj.error());
    }
    return record_from(*obj, path);
}

} // namespace

json::Value folder_snapshot_json(const FolderSnapshot &p) {
    Fields f;
    put_string(f, "dir", p.dir, false);
    put_string(f, "taken", p.taken, false);
    put_string(f, "state", p.state, false);
    put_uint(f, "entries", p.entries, false);
    put_uint(f, "copied_bytes", p.copied_bytes, false);
    put_uint(f, "reflinked_bytes", p.reflinked_bytes, false);
    put_int(f, "paused_us", p.paused_us, false);
    put_bool(f, "mapped_flushed", p.mapped_flushed, false);
    put_strings(f, "sockets", p.sockets, true);
    return json::Value::object(std::move(f));
}

json::Value folder_snapshot_error_json(const FolderSnapshotError &p) {
    return json::Value::object({{"at", json::Value::string(p.at)}, {"reason", json::Value::string(p.reason)}});
}

std::string folder_create_path(const Layout &layout, std::string_view id) {
    return folder_state_dir(layout) + "/" + std::string(id) + ".create";
}
std::string folder_remove_path(const Layout &layout, std::string_view id) {
    return folder_state_dir(layout) + "/" + std::string(id) + ".remove";
}
std::string folder_rechain_path(const Layout &layout, std::string_view id) {
    return folder_state_dir(layout) + "/" + std::string(id) + ".rechain";
}
std::string folder_restore_path(const Layout &layout, std::string_view id) {
    return folder_state_dir(layout) + "/" + std::string(id) + ".restore";
}

std::expected<void, IoError> write_folder_create_journal(const Layout &layout, const FolderRecord &record) {
    return write_record(folder_create_path(layout, record.id), record);
}
std::expected<FolderRecord, IoError> read_folder_create_journal(const Layout &layout, std::string_view id) {
    return read_record(folder_create_path(layout, id));
}
std::expected<void, IoError> remove_folder_create_journal(const Layout &layout, std::string_view id) {
    return remove_exact(folder_create_path(layout, id));
}

std::expected<void, IoError> write_folder_remove_journal(const Layout &layout, const FolderRecord &record) {
    return write_record(folder_remove_path(layout, record.id), record);
}
std::expected<FolderRecord, IoError> read_folder_remove_journal(const Layout &layout, std::string_view id) {
    return read_record(folder_remove_path(layout, id));
}
std::expected<void, IoError> remove_folder_remove_journal(const Layout &layout, std::string_view id) {
    return remove_exact(folder_remove_path(layout, id));
}

std::expected<void, IoError> write_folder_rechain_journal(const Layout &layout, std::string_view id,
                                                         const FolderRechainJournal &journal) {
    Fields f;
    put_string(f, "base", journal.base, false);
    put_string(f, "old_base", journal.old_base, false);
    put_string(f, "generation", journal.generation, false);
    put_string(f, "view", journal.view, false);
    put_string(f, "old_view", journal.old_view, false);
    put_strings(f, "lowers", journal.lowers, true);
    put_string(f, "started", journal.started, false);
    return write_exact(folder_rechain_path(layout, id), with_newline(json::Value::object(std::move(f)).dump()));
}

std::expected<FolderRechainJournal, IoError> read_folder_rechain_journal(const Layout &layout,
                                                                         std::string_view id) {
    const std::string path = folder_rechain_path(layout, id);
    auto bytes = read_exact(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    // json.Unmarshal into folderJournal (folder.go loadJournal): the decoder's
    // own sentences, as the remove and restore journals report them.
    std::vector<std::pair<std::string, JsonMember>> members;
    std::string decode_error;
    if (!go_json_members(*bytes, "engine.folderJournal", members, decode_error)) {
        return std::unexpected(IoError{EINVAL, decode_error});
    }
    auto parsed = json::parse(*bytes);
    if (!parsed) {
        return std::unexpected(IoError{EINVAL, parsed.error()});
    }
    if (parsed->is_null()) {
        return FolderRechainJournal{};
    }
    if (!parsed->is_object()) {
        return std::unexpected(IoError{EINVAL,
                                       "json: cannot unmarshal value into Go value of type engine.folderJournal"});
    }
    const auto type_refusal = [](const std::string &kind, const std::string &text, const char *field,
                                 const char *go_type) -> std::expected<void, IoError> {
        const std::string what = kind == "number" && text.empty() ? kind : (kind == "number" ? "number " + text : kind);
        return std::unexpected(
            IoError{EINVAL, go_json_field_type_error(what, "folderJournal", field, go_type)});
    };
    // encoding/json walks the object in input order and stops at the first
    // field it cannot take.
    for (const auto &[key, member] : members) {
        const bool is_string_field = key == "base" || key == "old_base" || key == "generation" || key == "view" ||
                                     key == "old_view" || key == "started";
        if (is_string_field) {
            if (member.kind != "string" && member.kind != "null") {
                auto refused = type_refusal(member.kind, member.text, key.c_str(), "string");
                if (!refused) {
                    return std::unexpected(refused.error());
                }
            }
            continue;
        }
        if (key != "lowers" || member.kind == "null") {
            continue;
        }
        if (member.kind != "array") {
            auto refused = type_refusal(member.kind, member.text, key.c_str(), "[]string");
            if (!refused) {
                return std::unexpected(refused.error());
            }
            continue;
        }
        for (const JsonMember &item : member.items) {
            if (item.kind != "string" && item.kind != "null") {
                auto refused = type_refusal(item.kind, item.text, key.c_str(), "string");
                if (!refused) {
                    return std::unexpected(refused.error());
                }
            }
        }
    }
    FolderRechainJournal j;
    auto base = take_string(*parsed, "base", path);
    auto old_base = take_string(*parsed, "old_base", path);
    auto generation = take_string(*parsed, "generation", path);
    auto view = take_string(*parsed, "view", path);
    auto old_view = take_string(*parsed, "old_view", path);
    auto lowers = take_strings(*parsed, "lowers", path);
    auto started = take_string(*parsed, "started", path);
    if (!base || !old_base || !generation || !view || !old_view || !lowers || !started) {
        return bad(path, "rechain journal");
    }
    j.base = std::move(*base);
    j.old_base = std::move(*old_base);
    j.generation = std::move(*generation);
    j.view = std::move(*view);
    j.old_view = std::move(*old_view);
    j.lowers = std::move(*lowers);
    j.started = std::move(*started);
    return j;
}

std::expected<void, IoError> remove_folder_rechain_journal(const Layout &layout, std::string_view id) {
    return remove_exact(folder_rechain_path(layout, id));
}

std::expected<void, IoError> write_folder_restore_journal(const Layout &layout, std::string_view id,
                                                         const FolderRestoreJournal &journal) {
    Fields f;
    put_string(f, "why", journal.why, false);
    if (journal.restored) {
        f.emplace_back("restored", restored_json(*journal.restored));
    }
    return write_exact(folder_restore_path(layout, id), with_newline(json::Value::object(std::move(f)).dump()));
}

std::expected<FolderRestoreJournal, IoError> read_folder_restore_journal(const Layout &layout,
                                                                         std::string_view id) {
    const std::string path = folder_restore_path(layout, id);
    const std::string prefix = "folder " + std::string(id) + ": the restore journal " + path + " does not parse: ";
    auto bytes = read_exact(path);
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    std::vector<std::pair<std::string, JsonMember>> members;
    std::string decode_error;
    if (!go_json_members(*bytes, "engine.restoreJournal", members, decode_error)) {
        return std::unexpected(IoError{EINVAL, prefix + decode_error});
    }
    auto parsed = json::parse(*bytes);
    if (!parsed) {
        return std::unexpected(IoError{EINVAL, prefix + parsed.error()});
    }
    if (parsed->is_null()) {
        return FolderRestoreJournal{};
    }
    if (!parsed->is_object()) {
        return std::unexpected(IoError{EINVAL, prefix + "json: cannot unmarshal null into Go value of type engine.restoreJournal"});
    }
    const auto kind_name = [](const json::Value &v) -> std::string {
        switch (v.kind()) {
        case json::Value::Kind::Null:
            return "null";
        case json::Value::Kind::Bool:
            return "bool";
        case json::Value::Kind::Int:
            return "number";
        case json::Value::Kind::String:
            return "string";
        case json::Value::Kind::Array:
            return "array";
        case json::Value::Kind::Object:
            return "object";
        }
        return "value";
    };
    if (const json::Value *why = parsed->field("why");
        why != nullptr && !why->is_null() && why->kind() != json::Value::Kind::String) {
        return std::unexpected(IoError{EINVAL, prefix + "json: cannot unmarshal " + kind_name(*why) +
                                                  " into Go struct field restoreJournal.why of type string"});
    }
    if (const json::Value *restored = parsed->field("restored");
        restored != nullptr && !restored->is_null() && !restored->is_object()) {
        return std::unexpected(IoError{EINVAL, prefix + "json: cannot unmarshal " + kind_name(*restored) +
                                                  " into Go struct field restoreJournal.restored of type engine.folderRestored"});
    }
    FolderRestoreJournal j;
    auto why = take_string(*parsed, "why", path);
    if (!why) {
        return bad(path, "restore journal");
    }
    auto restored = optional_object<FolderRestored>(*parsed, "restored", path, restored_from);
    if (!restored) {
        return std::unexpected(restored.error());
    }
    j.why = std::move(*why);
    j.restored = std::move(*restored);
    return j;
}

std::expected<void, IoError> remove_folder_restore_journal(const Layout &layout, std::string_view id) {
    return remove_exact(folder_restore_path(layout, id));
}

std::string folder_record_compact_json(const FolderRecord &record) { return record_json(record).dump(); }

namespace {

// json.Unmarshal's field type check for folderRecord, with encoding/json's
// words. Go decodes a struct by walking the object's members in file order
// and reporting the first member whose value its field cannot take: the
// member's name is the JSON key as written, and the path through nested
// structs is joined with dots. Null is accepted for every field kind.
enum class FolderFieldKind { String, Int, Uint64, Bool, StringSlice, Struct };

struct FolderStruct;

struct FolderFieldDef {
    const char *name;
    FolderFieldKind kind;
    const char *go_type;
    const FolderStruct *nested;
};

struct FolderStruct {
    const FolderFieldDef *fields;
    std::size_t count;
};

const FolderFieldDef kFolderWaitingFields[] = {
    {"at", FolderFieldKind::String, "string", nullptr},
    {"reason", FolderFieldKind::String, "string", nullptr},
    {"stamp", FolderFieldKind::Int, "int64", nullptr},
    {"base", FolderFieldKind::String, "string", nullptr},
};
const FolderStruct kFolderWaitingSchema{kFolderWaitingFields, 4};

const FolderFieldDef kFolderCleanedFields[] = {
    {"base", FolderFieldKind::String, "string", nullptr},
    {"files", FolderFieldKind::Int, "int", nullptr},
    {"bytes", FolderFieldKind::Uint64, "uint64", nullptr},
};
const FolderStruct kFolderCleanedSchema{kFolderCleanedFields, 3};

const FolderFieldDef kFolderShadowFields[] = {
    {"commit", FolderFieldKind::String, "string", nullptr},
    {"taken", FolderFieldKind::String, "string", nullptr},
    {"checked", FolderFieldKind::String, "string", nullptr},
    {"stamp", FolderFieldKind::Int, "int64", nullptr},
    {"clean", FolderFieldKind::Bool, "bool", nullptr},
    {"ignored_work", FolderFieldKind::StringSlice, "[]string", nullptr},
    {"git_work", FolderFieldKind::StringSlice, "[]string", nullptr},
    {"gitstate", FolderFieldKind::String, "string", nullptr},
    {"bytes", FolderFieldKind::Uint64, "uint64", nullptr},
};
const FolderStruct kFolderShadowSchema{kFolderShadowFields, 9};

const FolderFieldDef kFolderShadowRefusedFields[] = {
    {"at", FolderFieldKind::String, "string", nullptr},
    {"bytes", FolderFieldKind::Uint64, "uint64", nullptr},
    {"cap", FolderFieldKind::Uint64, "uint64", nullptr},
    {"reason", FolderFieldKind::String, "string", nullptr},
};
const FolderStruct kFolderShadowRefusedSchema{kFolderShadowRefusedFields, 4};

const FolderFieldDef kFolderPendingFields[] = {
    {"op", FolderFieldKind::String, "string", nullptr},
    {"paths", FolderFieldKind::StringSlice, "[]string", nullptr},
    {"base", FolderFieldKind::String, "string", nullptr},
    {"old_base", FolderFieldKind::String, "string", nullptr},
    {"new_lowers", FolderFieldKind::StringSlice, "[]string", nullptr},
    {"dir", FolderFieldKind::String, "string", nullptr},
};
const FolderStruct kFolderPendingSchema{kFolderPendingFields, 6};

const FolderFieldDef kFolderSnapshotFields[] = {
    {"dir", FolderFieldKind::String, "string", nullptr},
    {"taken", FolderFieldKind::String, "string", nullptr},
    {"state", FolderFieldKind::String, "string", nullptr},
    {"entries", FolderFieldKind::Uint64, "uint64", nullptr},
    {"copied_bytes", FolderFieldKind::Uint64, "uint64", nullptr},
    {"reflinked_bytes", FolderFieldKind::Uint64, "uint64", nullptr},
    {"paused_us", FolderFieldKind::Int, "int64", nullptr},
    {"mapped_flushed", FolderFieldKind::Bool, "bool", nullptr},
    {"sockets", FolderFieldKind::StringSlice, "[]string", nullptr},
};
const FolderStruct kFolderSnapshotSchema{kFolderSnapshotFields, 9};

const FolderFieldDef kFolderSnapshotErrorFields[] = {
    {"at", FolderFieldKind::String, "string", nullptr},
    {"reason", FolderFieldKind::String, "string", nullptr},
};
const FolderStruct kFolderSnapshotErrorSchema{kFolderSnapshotErrorFields, 2};

const FolderFieldDef kFolderLostFields[] = {
    {"at", FolderFieldKind::String, "string", nullptr},
    {"reason", FolderFieldKind::String, "string", nullptr},
    {"store", FolderFieldKind::String, "string", nullptr},
};
const FolderStruct kFolderLostSchema{kFolderLostFields, 3};

const FolderFieldDef kFolderRestoredFields[] = {
    {"at", FolderFieldKind::String, "string", nullptr},
    {"shadow", FolderFieldKind::String, "string", nullptr},
    {"shadow_taken", FolderFieldKind::String, "string", nullptr},
    {"old_base", FolderFieldKind::String, "string", nullptr},
    {"base", FolderFieldKind::String, "string", nullptr},
    {"head", FolderFieldKind::String, "string", nullptr},
    {"written", FolderFieldKind::Int, "int", nullptr},
    {"conflicts", FolderFieldKind::StringSlice, "[]string", nullptr},
    {"kept", FolderFieldKind::StringSlice, "[]string", nullptr},
    {"lost", FolderFieldKind::StringSlice, "[]string", nullptr},
};
const FolderStruct kFolderRestoredSchema{kFolderRestoredFields, 10};

const FolderFieldDef kFolderLeaseFields[] = {
    {"pid", FolderFieldKind::Int, "int", nullptr},
    {"start", FolderFieldKind::Uint64, "uint64", nullptr},
    {"uid", FolderFieldKind::Int, "int", nullptr},
    {"label", FolderFieldKind::String, "string", nullptr},
    {"at", FolderFieldKind::String, "string", nullptr},
    {"renewed", FolderFieldKind::Int, "int64", nullptr},
};
const FolderStruct kFolderLeaseSchema{kFolderLeaseFields, 6};

const FolderFieldDef kFolderGitFields[] = {
    {"base", FolderFieldKind::String, "string", nullptr},
    {"gen_commit", FolderFieldKind::String, "string", nullptr},
    {"head", FolderFieldKind::String, "string", nullptr},
    {"materialized", FolderFieldKind::StringSlice, "[]string", nullptr},
    {"conflicts", FolderFieldKind::StringSlice, "[]string", nullptr},
    {"sent_objects", FolderFieldKind::String, "string", nullptr},
    {"repo", FolderFieldKind::String, "string", nullptr},
    {"repo_parent", FolderFieldKind::String, "string", nullptr},
    {"repo_mount", FolderFieldKind::String, "string", nullptr},
    {"empty_hooks", FolderFieldKind::String, "string", nullptr},
    {"canonical", FolderFieldKind::String, "string", nullptr},
    {"rechains", FolderFieldKind::Int, "int", nullptr},
    {"cleaned", FolderFieldKind::Struct, "engine.folderCleaned", &kFolderCleanedSchema},
    {"shadow", FolderFieldKind::Struct, "engine.folderShadow", &kFolderShadowSchema},
    {"shadow_refused", FolderFieldKind::Struct, "engine.folderShadowRefused", &kFolderShadowRefusedSchema},
    {"waiting", FolderFieldKind::Struct, "engine.folderWaiting", &kFolderWaitingSchema},
    {"waiting_rechain", FolderFieldKind::Struct, "engine.folderWaiting", &kFolderWaitingSchema},
};
const FolderStruct kFolderGitSchema{kFolderGitFields, 17};

const FolderFieldDef kFolderRecordFields[] = {
    {"id", FolderFieldKind::String, "string", nullptr},
    {"project", FolderFieldKind::String, "string", nullptr},
    {"owner_uid", FolderFieldKind::Int, "int", nullptr},
    {"owner_gid", FolderFieldKind::Int, "int", nullptr},
    {"kind", FolderFieldKind::String, "string", nullptr},
    {"generation", FolderFieldKind::String, "string", nullptr},
    {"lowers", FolderFieldKind::StringSlice, "[]string", nullptr},
    {"view", FolderFieldKind::String, "string", nullptr},
    {"views", FolderFieldKind::Int, "int", nullptr},
    {"mount", FolderFieldKind::String, "string", nullptr},
    {"parent", FolderFieldKind::String, "string", nullptr},
    {"path_in_container", FolderFieldKind::String, "string", nullptr},
    {"store", FolderFieldKind::String, "string", nullptr},
    {"max_upper_bytes", FolderFieldKind::Uint64, "uint64", nullptr},
    {"trash_max_bytes", FolderFieldKind::Uint64, "uint64", nullptr},
    {"created", FolderFieldKind::String, "string", nullptr},
    {"build_dirs", FolderFieldKind::StringSlice, "[]string", nullptr},
    {"ignored_work", FolderFieldKind::StringSlice, "[]string", nullptr},
    {"pending", FolderFieldKind::Struct, "engine.folderPending", &kFolderPendingSchema},
    {"lost", FolderFieldKind::Struct, "engine.folderLost", &kFolderLostSchema},
    {"restored", FolderFieldKind::Struct, "engine.folderRestored", &kFolderRestoredSchema},
    {"snapshot", FolderFieldKind::Struct, "engine.overlaySnapshot", &kFolderSnapshotSchema},
    {"snapshot_error", FolderFieldKind::Struct, "engine.overlaySnapshotError", &kFolderSnapshotErrorSchema},
    {"lease", FolderFieldKind::Struct, "engine.folderLease", &kFolderLeaseSchema},
    {"git", FolderFieldKind::Struct, "engine.folderGit", &kFolderGitSchema},
};
const FolderStruct kFolderRecordSchema{kFolderRecordFields, 25};

const FolderFieldDef kSnapshotAnswerFields[] = {
    {"ok", FolderFieldKind::Bool, "bool", nullptr},
    {"error", FolderFieldKind::String, "string", nullptr},
    {"entries", FolderFieldKind::Uint64, "uint64", nullptr},
    {"copied_bytes", FolderFieldKind::Uint64, "uint64", nullptr},
    {"reflinked_bytes", FolderFieldKind::Uint64, "uint64", nullptr},
    {"paused_us", FolderFieldKind::Int, "int64", nullptr},
    {"total_us", FolderFieldKind::Int, "int64", nullptr},
    {"mapped_flushed", FolderFieldKind::Bool, "bool", nullptr},
    {"sockets", FolderFieldKind::StringSlice, "[]string", nullptr},
};
const FolderStruct kSnapshotAnswerSchema{kSnapshotAnswerFields, 9};

std::string folder_json_value_word(const json::Value &value, bool number_with_text) {
    switch (value.kind()) {
    case json::Value::Kind::Null:
        return "null";
    case json::Value::Kind::Bool:
        return "bool";
    case json::Value::Kind::Int:
        return number_with_text ? "number " + value.number_text() : "number";
    case json::Value::Kind::String:
        return "string";
    case json::Value::Kind::Array:
        return "array";
    case json::Value::Kind::Object:
        return "object";
    }
    return "value";
}

bool folder_numeric_type(std::string_view go_type) {
    return go_type == "int" || go_type == "int64" || go_type == "uint64";
}

std::string folder_field_type_error(const json::Value &value, std::string_view root, std::string_view field_path,
                                    std::string_view go_type) {
    return "json: cannot unmarshal " + folder_json_value_word(value, folder_numeric_type(go_type)) +
           " into Go struct field " + std::string(root) + "." + std::string(field_path) + " of type " + std::string(go_type);
}

std::string folder_element_type_error(const json::Value &value, std::string_view root, std::string_view field_path,
                                      std::size_t index, std::string_view go_type) {
    return "json: cannot unmarshal " + folder_json_value_word(value, folder_numeric_type(go_type)) +
           " into " + std::string(root) + "." + std::string(field_path) + "." + std::to_string(index) + " of type " +
           std::string(go_type);
}

bool folder_uint64_takes(std::string_view text) {
    if (text.empty() || text[0] < '0' || text[0] > '9') {
        return false;
    }
    constexpr uint64_t kMax = ~uint64_t{0};
    uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
        const uint64_t digit = static_cast<uint64_t>(c - '0');
        if (value > (kMax - digit) / 10) {
            return false;
        }
        value = value * 10 + digit;
    }
    return true;
}

bool folder_key_matches(std::string_view key, std::string_view name) {
    if (key.size() != name.size()) {
        return false;
    }
    for (std::size_t i = 0; i < key.size(); ++i) {
        const char a = key[i] >= 'A' && key[i] <= 'Z' ? static_cast<char>(key[i] - 'A' + 'a') : key[i];
        if (a != name[i]) {
            return false;
        }
    }
    return true;
}

const FolderFieldDef *folder_find_field(const FolderStruct &schema, std::string_view key) {
    for (std::size_t i = 0; i < schema.count; ++i) {
        if (key == schema.fields[i].name) {
            return &schema.fields[i];
        }
    }
    for (std::size_t i = 0; i < schema.count; ++i) {
        if (folder_key_matches(key, schema.fields[i].name)) {
            return &schema.fields[i];
        }
    }
    return nullptr;
}

/// ROOT: the Go struct the document is decoded into, as its errors name it.
bool validate_folder_struct(const json::Value &obj, std::string_view root, const FolderStruct &schema,
                            const std::string &path, std::string &error) {
    for (const auto &[key, value] : obj.object()) {
        const FolderFieldDef *def = folder_find_field(schema, key);
        if (def == nullptr) {
            continue;
        }
        const std::string field_path = path.empty() ? key : path + "." + key;
        if (value.is_null()) {
            continue;
        }
        switch (def->kind) {
        case FolderFieldKind::String:
            if (value.kind() != json::Value::Kind::String) {
                error = folder_field_type_error(value, root, field_path, def->go_type);
                return false;
            }
            break;
        case FolderFieldKind::Int:
            if (value.kind() != json::Value::Kind::Int || !go_json_int64_takes(value.number_text())) {
                error = folder_field_type_error(value, root, field_path, def->go_type);
                return false;
            }
            break;
        case FolderFieldKind::Uint64:
            if (value.kind() != json::Value::Kind::Int || !folder_uint64_takes(value.number_text())) {
                error = folder_field_type_error(value, root, field_path, def->go_type);
                return false;
            }
            break;
        case FolderFieldKind::Bool:
            if (value.kind() != json::Value::Kind::Bool) {
                error = folder_field_type_error(value, root, field_path, def->go_type);
                return false;
            }
            break;
        case FolderFieldKind::StringSlice:
            if (value.kind() != json::Value::Kind::Array) {
                error = folder_field_type_error(value, root, field_path, def->go_type);
                return false;
            }
            for (std::size_t i = 0; i < value.array().size(); ++i) {
                const json::Value &item = value.array()[i];
                if (item.is_null()) {
                    continue;
                }
                if (item.kind() != json::Value::Kind::String) {
                    error = folder_element_type_error(item, root, field_path, i, "string");
                    return false;
                }
            }
            break;
        case FolderFieldKind::Struct:
            if (value.kind() != json::Value::Kind::Object) {
                error = folder_field_type_error(value, root, field_path, def->go_type);
                return false;
            }
            if (!validate_folder_struct(value, root, *def->nested, field_path, error)) {
                return false;
            }
            break;
        }
    }
    return true;
}

} // namespace

std::expected<FolderRecord, IoError> parse_folder_record_json(std::string_view bytes, std::string_view path) {
    // json.Unmarshal into folderRecord: the syntax and type failures in Go's
    // own words, through the decoder control_config.cpp carries.
    std::vector<std::pair<std::string, JsonMember>> members;
    std::string decode_error;
    if (!go_json_members(bytes, "engine.folderRecord", members, decode_error)) {
        return std::unexpected(IoError{EINVAL, decode_error});
    }
    auto parsed = json::parse(bytes);
    if (!parsed) {
        return std::unexpected(IoError{EINVAL, parsed.error()});
    }
    if (parsed->is_null()) {
        FolderRecord zero;
        zero.lowers_null = true;
        return zero;
    }
    if (!parsed->is_object()) {
        return std::unexpected(IoError{EINVAL, "json: cannot unmarshal " + folder_json_value_word(*parsed, false) +
                                                    " into Go value of type engine.folderRecord"});
    }
    std::string type_error;
    if (!validate_folder_struct(*parsed, "folderRecord", kFolderRecordSchema, "", type_error)) {
        return std::unexpected(IoError{EINVAL, type_error});
    }
    return record_from(*parsed, path);
}

std::expected<SnapshotAnswer, std::string> unmarshal_snapshot_answer(std::string_view bytes) {
    if (std::string syntax = control::json_syntax_error(bytes); !syntax.empty()) {
        return std::unexpected(std::move(syntax));
    }
    auto parsed = json::parse(bytes);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    SnapshotAnswer a;
    if (parsed->is_null()) {
        return a;
    }
    if (!parsed->is_object()) {
        return std::unexpected("json: cannot unmarshal " + folder_json_value_word(*parsed, false) +
                               " into Go value of type engine.snapshotAnswer");
    }
    std::string type_error;
    if (!validate_folder_struct(*parsed, "snapshotAnswer", kSnapshotAnswerSchema, "", type_error)) {
        return std::unexpected(std::move(type_error));
    }
    // The types are the schema's now. A key given twice: the last one counts.
    for (const auto &[key, value] : parsed->object()) {
        const FolderFieldDef *def = folder_find_field(kSnapshotAnswerSchema, key);
        if (def == nullptr || (value.is_null() && def->kind != FolderFieldKind::StringSlice)) {
            continue;
        }
        const std::string_view name = def->name;
        const auto number = [&] { return std::strtoull(value.number_text().c_str(), nullptr, 10); };
        if (name == "ok") {
            a.ok = value.boolean();
        } else if (name == "error") {
            a.error = value.str();
        } else if (name == "entries") {
            a.entries = number();
        } else if (name == "copied_bytes") {
            a.copied_bytes = number();
        } else if (name == "reflinked_bytes") {
            a.reflinked_bytes = number();
        } else if (name == "paused_us") {
            a.paused_us = std::strtoll(value.number_text().c_str(), nullptr, 10);
        } else if (name == "total_us") {
            a.total_us = std::strtoll(value.number_text().c_str(), nullptr, 10);
        } else if (name == "mapped_flushed") {
            a.mapped_flushed = value.boolean();
        } else {
            a.sockets.clear();
            for (const json::Value &item : value.array()) {
                a.sockets.push_back(item.str());
            }
        }
    }
    return a;
}

} // namespace ws

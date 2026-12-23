// SPDX-License-Identifier: GPL-2.0-or-later
//
// Folder journals (folder.go saveCreateJournal / saveJournal, folder_shadow.go
// removeFolder's journal write and saveRestoreJournal). The JSON is the Go
// struct's encoding/json: declaration order, omitempty on the fields Go
// marks, a trailing newline. Create and remove journals are the folder
// record; rechain and restore are their own documents. Paths:
//   state/folders/<id>.create
//   state/folders/<id>.remove
//   state/folders/<id>.rechain
//   state/folders/<id>.restore

#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/journal.hpp"
#include "core/json_go.hpp"

namespace ws {

struct FolderPending {
    std::string op;
    std::vector<std::string> paths;
    std::string base;
    std::string old_base;
    std::vector<std::string> new_lowers;
    /// The snapshot an overlay folder's snapshot job makes, or its restore job
    /// reads.
    std::string dir{};
    bool operator==(const FolderPending &) const = default;
};

/// overlaySnapshot (overlay_snapshot.go): the last copy of an overlay folder's
/// upper.
struct FolderSnapshot {
    std::string dir;
    std::string taken;
    std::string state;
    uint64_t entries = 0;
    uint64_t copied_bytes = 0;
    uint64_t reflinked_bytes = 0;
    int64_t paused_us = 0;
    /// false: stores into shared mappings may be missing.
    bool mapped_flushed = false;
    std::vector<std::string> sockets;
    bool operator==(const FolderSnapshot &) const = default;
};

/// snapshotAnswer: the JSON line `fuse-overlayfs --snapshot` prints.
struct SnapshotAnswer {
    bool ok = false;
    std::string error;
    uint64_t entries = 0;
    uint64_t copied_bytes = 0;
    uint64_t reflinked_bytes = 0;
    int64_t paused_us = 0;
    int64_t total_us = 0;
    bool mapped_flushed = false;
    std::vector<std::string> sockets;
};
/// json.Unmarshal into it; the error is encoding/json's text.
std::expected<SnapshotAnswer, std::string> unmarshal_snapshot_answer(std::string_view bytes);

/// overlaySnapshotError: the last snapshot's failure, until one succeeds.
struct FolderSnapshotError {
    std::string at;
    std::string reason;
    bool operator==(const FolderSnapshotError &) const = default;
};

struct FolderLost {
    std::string at;
    std::string reason;
    std::string store;
    bool operator==(const FolderLost &) const = default;
};

struct FolderRestored {
    std::string at;
    std::string shadow;
    std::string shadow_taken;
    std::string old_base;
    std::string base;
    std::string head;
    int64_t written = 0;
    std::vector<std::string> conflicts;
    std::vector<std::string> kept;
    std::vector<std::string> lost;
    bool operator==(const FolderRestored &) const = default;
};

struct FolderLease {
    int64_t pid = 0;
    int64_t start = 0;
    int64_t uid = 0;
    std::string label;
    std::string at;
    int64_t renewed = 0;
    bool operator==(const FolderLease &) const = default;
};

struct FolderCleaned {
    std::string base;
    int64_t files = 0;
    uint64_t bytes = 0;
    bool operator==(const FolderCleaned &) const = default;
};

struct FolderShadow {
    std::string commit;
    std::string taken;
    std::string checked;
    int64_t stamp = 0;
    bool clean = false;
    std::vector<std::string> ignored_work;
    std::vector<std::string> git_work;
    std::string gitstate;
    int64_t bytes = 0;
    bool operator==(const FolderShadow &) const = default;
};

struct FolderShadowRefused {
    std::string at;
    int64_t bytes = 0;
    int64_t cap = 0;
    std::string reason;
    bool operator==(const FolderShadowRefused &) const = default;
};

struct FolderWaiting {
    std::string at;
    std::string reason;
    int64_t stamp = 0;
    std::string base;
    bool operator==(const FolderWaiting &) const = default;
};

struct FolderGit {
    std::string base;
    std::string gen_commit;
    std::string head;
    std::vector<std::string> materialized;
    std::vector<std::string> conflicts;
    std::string sent_objects;
    std::string repo;
    std::string repo_parent;
    std::string repo_mount;
    std::string empty_hooks;
    std::string canonical;
    int64_t rechains = 0;
    std::optional<FolderCleaned> cleaned;
    std::optional<FolderShadow> shadow;
    std::optional<FolderShadowRefused> shadow_refused;
    std::optional<FolderWaiting> waiting;
    std::optional<FolderWaiting> waiting_rechain;
    bool operator==(const FolderGit &) const = default;
};

/// folderRecord (folder.go:63-105). git has no omitempty: an absent git
/// part is JSON null, not a missing key.
struct FolderRecord {
    std::string id;
    std::string project;
    int64_t owner_uid = 0;
    int64_t owner_gid = 0;
    std::string kind;
    std::string generation;
    std::vector<std::string> lowers;
    /// Go's nil slice: lowers is JSON null (a journal that omitted it or held
    /// null), not []. encoding/json writes nil as null and an empty slice as [].
    bool lowers_null = false;
    std::string view;
    int64_t views = 0;
    std::string mount;
    std::string parent;
    std::string path_in_container;
    std::string store;
    int64_t max_upper_bytes = 0;
    int64_t trash_max_bytes = 0;
    std::string created;
    std::vector<std::string> build_dirs;
    std::vector<std::string> ignored_work;
    std::optional<FolderPending> pending;
    std::optional<FolderLost> lost;
    std::optional<FolderRestored> restored;
    std::optional<FolderSnapshot> snapshot;
    std::optional<FolderSnapshotError> snapshot_error;
    std::optional<FolderLease> lease;
    std::optional<FolderGit> git;
    bool operator==(const FolderRecord &) const = default;
};

struct FolderRechainJournal {
    std::string base;
    std::string old_base;
    std::string generation;
    std::string view;
    std::string old_view;
    std::vector<std::string> lowers;
    std::string started;
    bool operator==(const FolderRechainJournal &) const = default;
};

struct FolderRestoreJournal {
    std::string why;
    std::optional<FolderRestored> restored;
    bool operator==(const FolderRestoreJournal &) const = default;
};

std::string folder_create_path(const Layout &layout, std::string_view id);
std::string folder_remove_path(const Layout &layout, std::string_view id);
std::string folder_rechain_path(const Layout &layout, std::string_view id);
std::string folder_restore_path(const Layout &layout, std::string_view id);

std::expected<void, IoError> write_folder_create_journal(const Layout &layout, const FolderRecord &record);
std::expected<FolderRecord, IoError> read_folder_create_journal(const Layout &layout, std::string_view id);
std::expected<void, IoError> remove_folder_create_journal(const Layout &layout, std::string_view id);

std::expected<void, IoError> write_folder_remove_journal(const Layout &layout, const FolderRecord &record);
std::expected<FolderRecord, IoError> read_folder_remove_journal(const Layout &layout, std::string_view id);
std::expected<void, IoError> remove_folder_remove_journal(const Layout &layout, std::string_view id);

std::expected<void, IoError> write_folder_rechain_journal(const Layout &layout, std::string_view id,
                                                         const FolderRechainJournal &journal);
std::expected<FolderRechainJournal, IoError> read_folder_rechain_journal(const Layout &layout,
                                                                         std::string_view id);
std::expected<void, IoError> remove_folder_rechain_journal(const Layout &layout, std::string_view id);

std::expected<void, IoError> write_folder_restore_journal(const Layout &layout, std::string_view id,
                                                         const FolderRestoreJournal &journal);
std::expected<FolderRestoreJournal, IoError> read_folder_restore_journal(const Layout &layout,
                                                                         std::string_view id);
std::expected<void, IoError> remove_folder_restore_journal(const Layout &layout, std::string_view id);

/// Compact encoding/json of a folder record, the bytes saveCreateJournal and
/// removeFolder's journal write emit, without the trailing newline those
/// writers append. Field order is the Go struct order.
/// overlaySnapshot and overlaySnapshotError as encoding/json writes them.
json::Value folder_snapshot_json(const FolderSnapshot &snapshot);
json::Value folder_snapshot_error_json(const FolderSnapshotError &error);

std::string folder_record_compact_json(const FolderRecord &record);

/// Parse those bytes, compact or indented. A missing "git" key is a null git
/// part. The pre-format refusal (loadFolder) is the caller's.
std::expected<FolderRecord, IoError> parse_folder_record_json(std::string_view bytes, std::string_view path);

} // namespace ws

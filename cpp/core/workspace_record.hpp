// SPDX-License-Identifier: GPL-2.0-or-later
//
// The container (workspace) record the `workspace` CLI writes and reads (port of
// internal/engine/workspace.go: workspaceRecord and its parts,
// workspaceStateHome / workspaceStateDir / workspaceRecordPath,
// loadWorkspaceRecord and saveWorkspaceRecord with workspaceSweepTemps).
// The record's directory is $XDG_STATE_HOME/overlayfs-pipeline/workspaces
// (else ~/.local/state/...), made 0700, and the file is <name>.json.
//
// The bytes are the Python client's json.dump(indent=1): the keys in struct
// order, omitempty keys dropped, one space per level, a final newline, and no
// HTML escaping (tests/formats/workspace-record.golden). The decoder ignores
// unknown keys (a record that still carries `file` and `folders` is read, and
// its rewrite does not write them back), and a missing key reads as its zero.

#pragma once

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"

namespace ws {

/// Go's workspaceAttachmentKinds. kind() below is `git` when the record predates
/// the overlay kind.
inline constexpr std::string_view kAttachmentGit = "git";
inline constexpr std::string_view kAttachmentOverlay = "overlay";

/// One base of the container: a git (`gits:`) or overlay (`overlays:`) base
/// bound at target. kind is omitempty, and empty means git in an old record.
struct WorkspaceAttachment {
    std::string kind;
    std::string git;
    std::string target;
    std::string folder;
    bool operator==(const WorkspaceAttachment &) const = default;

    /// The base's name. Field git holds it for both kinds (the records written
    /// before the overlay kind existed call it Git).
    std::string base_name() const { return git; }

    /// kind, or git when the record predates kinds.
    std::string effective_kind() const { return kind.empty() ? std::string(kAttachmentGit) : kind; }
};

/// One named cache socket, bound at target.
struct WorkspaceCache {
    std::string cache;
    std::string target;
    std::string socket;
    bool operator==(const WorkspaceCache &) const = default;
};

/// The record, in the Go struct's field order. native is the container's own
/// JSON document as a rewrite emits it: the indented text encoding/json prints
/// for a json.RawMessage (empty when the record names none, and omitempty then
/// drops it). attachments and caches are written as they are held: an empty
/// vector is `[]`, and only a null document loads as null, which the vector
/// cannot hold, so load turns it into an empty vector and a rewrite of such a
/// record writes `[]` where Go wrote `null`. control_socket is omitempty:
/// empty in a record of an earlier release, and the default applies then.
struct WorkspaceRecord {
    std::string name;
    int64_t uid = 0;
    std::string unit;
    std::string native;
    std::vector<WorkspaceAttachment> attachments;
    std::vector<WorkspaceCache> caches;
    /// Go's nil slice marshals as null. A record read back cannot tell null
    /// from an empty vector, so a rewrite keeps writing [] (D2b); only a fresh
    /// record (`workspace up`) sets these to write null, as Go's does.
    bool attachments_null = false;
    bool caches_null = false;
    std::string control_socket;
    bool operator==(const WorkspaceRecord &) const = default;
};

/// $XDG_STATE_HOME, else ~/.local/state (Go's os.UserHomeDir: $HOME).
std::expected<std::string, IoError> workspace_state_home();

/// <state home>/overlayfs-pipeline/workspaces, MkdirAll 0700.
std::expected<std::string, IoError> workspace_state_dir();

/// <state dir>/<name>.json.
std::expected<std::string, IoError> workspace_record_path(std::string_view name);

/// The record's JSON text as save writes it: json.dump(indent=1) with a final
/// newline. Exposed so a reader can compare the bytes without the filesystem.
std::string workspace_record_bytes(const WorkspaceRecord &rec);

/// loadWorkspaceRecord. A missing record is an empty optional, not an error.
/// A record that does not load is IoError{0, text} with Go's sentence:
///   workspace: container <name>: parse its record <path>: <why>
/// A filesystem failure of a stat, read or mkdir carries its errno with empty
/// text, as the rest of this core's syscall failures do.
std::expected<std::optional<WorkspaceRecord>, IoError> load_workspace_record(std::string_view name);

/// saveWorkspaceRecord: the stale temporaries of a killed save are removed
/// first (workspaceSweepTemps), then the bytes are replaced atomically
/// (writeAtomic: synced temporary, rename, directory fsync).
std::expected<void, IoError> save_workspace_record(const WorkspaceRecord &rec);

} // namespace ws

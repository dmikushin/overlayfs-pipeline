// SPDX-License-Identifier: GPL-2.0-or-later
//
// Rechain and materialize (internal/engine/folder_rechain_go.go runRechainGo,
// and the journal/kill lifecycle in folder.go folderRechain / finishRechain /
// rollBackRechain / recoverOne). The snapshot store is not this slice: the
// caller names the new lowers and the view directory. The journal is written
// before any of those steps, and a kill at each exported folder-rechain point
// is finished or undone by recover_rechain.

#pragma once

#include <expected>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/folder_fuse.hpp"
#include "core/journal_folder.hpp"

namespace ws {

class AuditRecordSink;

struct RechainReport {
    std::vector<std::string> written;
    std::vector<std::string> deleted;
    std::vector<std::string> skipped_gitlinks;
    std::vector<std::string> deleted_build_outputs;
    int64_t deleted_build_bytes = 0;
    std::vector<std::string> dropped_same_as_new_lower;
    std::vector<std::string> touched;

    /// encoding/json of a Go map: keys sorted, empty lists are [], never null.
    std::string json() const;
};

RechainReport rechain_report(std::vector<std::string> written, std::vector<std::string> deleted,
                             std::vector<std::string> skipped, std::vector<std::string> deleted_build,
                             std::vector<std::string> dropped_same, std::vector<std::string> touched,
                             uint64_t bytes);

/// The rechain's git run (git_capture): PROGRAM (git, or unshare wrapping
/// git) with ARGS, ENV added on top of the inherited environment (the same
/// additions ovl::sys::spawn_piped applied), INPUT on stdin and CWD. The
/// child is in a session of its own (R13). Tests pass a program of their
/// choosing to drive this call.
struct RechainGitOut {
    int code = 0;
    std::string out;
    std::string err;
};
std::expected<RechainGitOut, IoError> rechain_git_capture(const std::string &program, const std::vector<std::string> &args,
                                                   const std::vector<std::pair<std::string, std::string>> &env,
                                                   std::string_view input, std::string_view cwd);

/// fnmatchcase: '*' crosses '/'. Not filepath.Match.
bool glob_case(std::string_view pattern, std::string_view name);

std::vector<std::string> build_outputs(const std::vector<std::string> &ignored,
                                       const std::vector<std::string> &dirs,
                                       const std::vector<std::string> &work);

/// Files of the upper, not directories, not .git, not whiteouts. Sorted.
std::expected<std::vector<std::string>, IoError> upper_files(const std::string &upper);

/// Every file upper_files names, its mtime set to now (utimensat,
/// AT_SYMLINK_NOFOLLOW), except the paths in SKIP: the report's touched list,
/// in upper_files' order. Go's apply loop's last pass, shared with the
/// restore's apply_restore.
std::expected<std::vector<std::string>, IoError> touch_upper_files(const std::string &upper,
                                                                  const std::set<std::string> &skip);

/// emptyDir (folder.go:1891): every entry below DIR removed with os.RemoveAll
/// (recursive, a symlink is the link itself), DIR kept. The fork at
/// 0b11d53a8dab leaves every removed directory in the workdir as work/N and
/// restarts N at each mount, so a mkdir after a remount fails with EEXIST
/// (design D4); a workdir holds nothing between mounts. The directory is read
/// to the end before anything is removed, as Go's os.ReadDir does. One of
/// this function, not a copy per caller: rechain_apply, apply_restore and
/// start_folder_mount all empty the folder's workdir.
std::expected<void, IoError> empty_dir(const std::string &dir);

/// fuse-overlayfs -o OPTS TARGET. The parent exits when the mount is up.
std::expected<void, IoError> mount_view(const std::string &fuse, const std::string &folder_id,
                                        const std::string &target, const std::string &opts);

/// One path of a -z diff-tree: the mode and blob before and after, and the
/// status letter. Go has a rechainEntry for both the rechain's plan and the
/// restore's plan (folder_rechain_go.go:23).
struct RechainEntry {
    std::string path;
    std::string old_mode;
    std::string mode;
    std::string blob;
    std::string status;
    bool operator==(const RechainEntry &) const = default;
};

/// parseDiff (folder_rechain_go.go:176): a -z diff-tree's
/// ":<mode> <mode> <blob> <blob> <status>\0<path>\0". The input is the raw
/// bytes, never a trimmed copy.
std::expected<std::vector<RechainEntry>, IoError> parse_diff(const std::string &raw);

struct RechainRun {
    /// One JSON object plus a newline, as the Go job writes it.
    std::string json;
    bool waiting = false;
};

/// runRechainGo. MODE is "rechain" or "materialize". STORE is the object
/// directory git borrows from (the canonical objects). FUSE is the pinned
/// fork binary. The job mounts its private views through spawn_scrubbed and
/// unmounts them before it returns; a caller that is killed holds none of
/// them only if the kill point is one of the exported points, which sit
/// outside those mount windows.
std::expected<RechainRun, IoError> run_rechain(const FolderRecord &record, const std::string &fuse,
                                               std::string_view mode, const std::string &store,
                                               const std::vector<std::string> &old_lowers,
                                               const std::vector<std::string> &next_lowers,
                                               const std::string &base);

/// The live folder record, state/folders/<id>.json. save_folder_record IS
/// save_folder (folder_lifecycle.hpp): the daemon and the rechain/restore job
/// units write one byte form, json.MarshalIndent plus a newline. The read is
/// loadFolder's own parse.
std::expected<void, IoError> save_folder_record(const Layout &layout, const FolderRecord &record);
std::expected<FolderRecord, IoError> load_folder_record(const Layout &layout, std::string_view id);
std::string folder_record_path(const Layout &layout, std::string_view id);

/// What folderRechain needs besides the record. The view directories live
/// under views_root/<view>. A mount, when present, is the folder's tree
/// daemon started by start_folder_mount; stop and start go through that
/// supervisor.
struct RechainWorld {
    Layout layout;
    std::string fuse_bin;
    std::string views_root;
    std::string object_store;
    bool have_mount = false;
    SupervisedMount mount{};
    FolderMountRequest mount_request;
    /// recoverOne's folder-<id> lock is already held by the caller.
    bool folder_locked = false;
    /// Recovery's INFO records (Go's logger.Info in recoverOne).
    std::function<void(std::string_view message,
                       const std::vector<std::pair<std::string, std::string>> &attrs)>
        info_log;
    AuditRecordSink *audit = nullptr;
};

/// folderRechain's destructive sequence for a base the caller already
/// checked. Returns the job's JSON line. A waiting rechain is rolled back
/// and the record's waiting_rechain is set; the return is still the waiting
/// JSON, not an error (ruling F8).
std::expected<std::string, IoError> folder_rechain(RechainWorld &world, FolderRecord record, const std::string &base,
                                                   const std::string &generation,
                                                   const std::vector<std::string> &new_lowers);

/// recoverOne's rechain arm. Rolled back before the plan exists, rolled
/// forward from it, or finished when the record already names the new view.
std::expected<void, IoError> recover_rechain(RechainWorld &world, std::string_view id);

/// fusermount3 -u -z, ignored when the path is not a mount. The job and the
/// tests use this for the private views; a folder tree mount is stopped with
/// stop_folder_mount.
std::expected<void, IoError> unmount_quiet(const std::string &path);

} // namespace ws

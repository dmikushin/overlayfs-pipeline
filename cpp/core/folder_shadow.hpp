// SPDX-License-Identifier: GPL-2.0-or-later
//
// Folder shadow (CPPD-GIT S5): the folder's HEAD, index, working tree and refs
// as one commit under refs/overlayfs-pipeline/shadow/<id>, plus the cap, the
// refusal and the collection (folder_shadow.go folderShadowJob,
// folder_rechain_go.go runShadowGo / takeShadow).
//
// git stays an external program. Every argv this slice execs is the slice Go
// builds (serviceGit, shadowGit, noSymFollow). last_shadow_git_calls() is that
// list for the last run_shadow / folder_shadow_job, program name first.
//
// The git view and the shadow repository are folder_repo's. The mask, the
// view mount and the upper file list are folder_overlay / folder_rechain's.
// folderGitState is GitStateFn; a null function is "no git state".

#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/folder_restore_state.hpp"
#include "core/journal.hpp"
#include "core/journal_folder.hpp"

namespace ws {

/// dirBytes (folder_shadow.go): allocated blocks beneath ROOT, each inode once.
std::uint64_t dir_bytes(const std::string &root);

inline constexpr std::string_view kShadowRefPrefix = "refs/overlayfs-pipeline/shadow/";
inline constexpr std::string_view kShadowHeadRef = "refs/overlayfs-pipeline/head/";
inline constexpr std::string_view kGitStateRef = "refs/overlayfs-pipeline/gitstate/";

/// One git exec of the last shadow run. argv[0] is the program.
struct ShadowGitCall {
    std::vector<std::string> argv;
    std::string stdin_bytes;
};

/// What shadow_exec_capture read from the child. code is the exit status, or
/// -signal when a signal killed it, or -1 when the child was never started.
struct ShadowCaptured {
    int code = -1;
    std::string out;
    std::string err;
};

/// The process folder_shadow execs (git, unshare, fusermount3). ENV is the
/// child's entire environment. The child chdirs to / and leads its own session
/// (R13). exec_capture, which the job calls, is this function.
ShadowCaptured shadow_exec_capture(const std::vector<std::string> &argv, const std::vector<std::string> &env,
                                   std::string_view in);

/// shadowReport (folder_rechain_go.go). Lists are empty, never absent.
/// modes is sorted by path, as encoding/json sorts a map.
struct ShadowReport {
    std::string mode = "shadow";
    std::string head;
    std::string head_tree;
    std::string index_tree;
    std::string w_tree;
    bool clean = false;
    std::vector<std::string> ignored_work;
    std::vector<std::string> ignored_work_not_stored;
    int ignored_build = 0;
    std::vector<std::pair<std::string, std::string>> modes;
    std::string commit;
    bool unchanged = false;
    std::string taken;
    std::string waiting;
    double seconds = 0;
};

/// A shadow refused because the repository would exceed its cap (ruling F5).
struct ShadowRefused {
    std::uint64_t bytes = 0;
    std::uint64_t cap = 0;
    std::uint64_t after = 0;
};

/// folderGitState's answer. waiting non-empty rolls the refs back.
struct GitStateResult {
    std::vector<std::string> work;
    std::string commit;
    std::string waiting;
    bool unchanged = false;
};

using GitStateFn = std::function<std::expected<GitStateResult, IoError>(const FolderRecord &folder,
                                                                        std::string_view fuse_bin)>;

/// Inputs of runShadowGo. store is the canonical objects directory
/// (filepath.Join(canonical, "objects") when empty). base is the folder's own
/// base (the record). published is the pack boundary (Pending.Base).
struct ShadowRun {
    FolderRecord folder;
    std::string fuse_bin;
    std::string store;
    std::string base;
    std::string published;
};

/// folderShadowJob's combined report. waiting set means nothing else was
/// committed (the refs are the previous shadow). refused set means the refs
/// were rolled back and the repository collected.
struct ShadowJobReport {
    ShadowReport shadow;
    std::vector<std::string> git_work;
    std::string gitstate;
    std::string waiting;
    bool refused = false;
    ShadowRefused refusal;
    std::uint64_t shadow_bytes = 0;
    std::uint64_t shadow_cap = 0;
};

/// The git calls of the last run_shadow or folder_shadow_job, in order.
const std::vector<ShadowGitCall> &last_shadow_git_calls();

/// runShadowGo. The scratch is removed before return, including on error.
/// A waiting folder writes no shadow ref.
std::expected<ShadowReport, IoError> run_shadow(const ShadowRun &run);

/// folderShadowJob. With no test callback, it runs folder_git_state after the
/// tree shadow as Go's folderShadowJob does. A callback exists only for unit
/// tests of the job's rollback and cap handling. The cap, head ref, rollback
/// and collection are this function.
std::expected<ShadowJobReport, IoError> folder_shadow_job(const ShadowRun &run, const GitStateFn &git_state = {});

/// The exact JSON report folderShadowJob writes: field order and omission
/// follow Go's report map and encoding/json result.
std::string folder_shadow_job_json(const ShadowJobReport &report);

/// The commit, the record (message JSON, "taken" kept) and the commit's own
/// tree of refs/overlayfs-pipeline/shadow/<id>, or an error naming why it
/// cannot be used (shadowRecordOf / readShadowRecord).
/// body is the whole `git cat-file commit` output, header and subject line
/// included: read_restore_shadow splits it as Go's readRestoreShadow does
/// (strings.SplitN(body, "\n\n", 3) puts the record after the second blank
/// line), where record_json is only that record and tree only the header's
/// second word.
struct ShadowCommit {
    std::string commit;
    std::string tree;
    std::string record_json;
    std::string body;
};

/// readShadowRecord's message when LOST_REASON is true ("no shadow repository
/// <repo> (stat <repo>: ...): the folder was never shadowed"); readRestoreShadow's
/// short sentence otherwise.
std::expected<ShadowCommit, IoError> read_shadow_commit(const FolderRecord &folder, bool lost_reason = false);

/// readRestoreShadow (folder_restore_go.go:85-125): the shadow ref's commit
/// and the record of the folder's state restore reads, or the refusal naming
/// why the restore cannot use it. Over read_shadow_commit's body and
/// read_shadow_snapshot — no second git reader: the ref, cat-file and the
/// missing-object check are read_shadow_commit's. The refusal's wording is
/// Go's (measured 2026-12-13, go1.27.1, probe in slice w4i2):
///   no repo     "no shadow repository <repo>" (read_shadow_commit's)
///   no ref      "no shadow ref refs/overlayfs-pipeline/shadow/<id> in <repo>"
///   unreadable  "shadow <commit> unreadable: <git's error>"
///   body/record "shadow <commit>: its record does not parse (...)"
/// The "names no modes" refusal is read_shadow_snapshot's. A missing object
/// reached through the ref resolves to the no-ref sentence: `rev-parse
/// --verify <commit>` fails on it first (measured: probe, a shadow commit's
/// object removed -> the no-ref sentence). read_shadow_commit's own rev-list
/// check runs before read_shadow_snapshot, as Go's runs after the record's
/// modes check — a missing object behind a record that parses is refused
/// "unreadable" by both.
std::expected<ShadowSnapshot, RestoreRefusal> read_restore_shadow(const FolderRecord &folder);

/// folderJob(op=remove) and the snapshotter's view removal. Both live outside
/// this slice (folder.go folderRemove, the snapshot store). An empty function
/// is "already done": the kill points still fire in Go's order.
struct RemoveHost {
    std::function<std::expected<void, IoError>(const FolderRecord &)> folder_job;
    std::function<std::expected<void, IoError>(const FolderRecord &)> remove_view;
    /// An overlay folder's snapshots, removed with it after its store (ruling
    /// R24). Empty: a git folder, whose shadow repository goes at that point.
    std::string snapshots_dir;
};

/// removeFolder (folder_shadow.go). Idempotent. Kill points: folder-remove-journaled,
/// folder-remove-store-removed, folder-remove-record-removed.
std::expected<void, IoError> remove_folder(const Layout &layout, const FolderRecord &folder,
                                          const RemoveHost &host = {});

/// The snapshotter steps of folderRestoreLost. Empty prepare_view means this
/// call can only finish the lost path (no usable shadow).
struct RestoreHost {
    std::function<std::expected<void, IoError>(FolderRecord &)> prepare_view;
    std::function<std::expected<void, IoError>(const FolderRecord &)> start_mount;
};

/// folderRestoreLost's journal and kill points. Returns "lost" or "restored".
/// Kill points: folder-restore-journaled, folder-restore-view, folder-restore-recorded.
std::expected<std::string, IoError> restore_lost(const Layout &layout, FolderRecord &folder, std::string_view why,
                                                const RestoreHost &host = {});

} // namespace ws

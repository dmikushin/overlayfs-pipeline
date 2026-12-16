// SPDX-License-Identifier: GPL-2.0-or-later
//
// Git source import (CPPD-GIT S3): the canonical bare repository and the
// published line. Port of internal/engine/git_source.go
// createGitSourceRepository, fastForwardGitSource, importGitSourceModules,
// and of project.go receiveObjects/receiveObjectsFrom plus durable.go
// fsyncRef and journal.go sweepQuarantines.
//
// git is an external program. The argv is the Go sessionCommand argv
// ("git" plus the same arguments, in that order). The child is its own
// session (R13, Go's Setsid): ws::sysx::spawn_piped_session, not the fork's
// spawn_piped, which does not call setsid and which R9 forbids editing.

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/audit.hpp"
#include "sys/mod.hpp"

namespace ws {

/// refs/heads/published (project.go publishedRef). Not refs/pipeline/published:
/// that name is the submodule pin, not the project's line.
inline constexpr std::string_view kPublishedRef = "refs/heads/published";

/// core.fsync of every repository this slice creates (durable.go gitFsync).
inline constexpr std::string_view kGitFsync = "reference,loose-object,pack";

/// A kill of receiveObjectsFrom leaves objects/incoming-* this old
/// (journal.go gitLockAge). A live index-pack is younger and is kept.
inline constexpr std::chrono::hours kGitLockAge{1};

/// The project the import functions act on. PATH empty means the project file
/// has no build path, and submodule commits are not required (importGitSourceModules).
struct GitSourceProject {
    std::string name;
    std::string repo;
    std::string projects;
    std::string state;
    std::string path;
    /// modulesLock waits this long (config lockWait). Uncontended flock returns
    /// at once even when this is zero.
    std::chrono::milliseconds lock_wait{5000};
    /// stateLock waits this long (config lockTimeout). Taken only when the
    /// published line is about to move.
    std::chrono::milliseconds lock_timeout{5000};
    /// The request child's slog writer. fast_forward_git_source records the
    /// durable published-line advance before project_up prints "project up".
    std::function<void(std::string_view, std::vector<Attr>)> info;
};

/// One git invocation, argv[0] == "git". ENV is what was added on top of the
/// inherited environment (index-pack's GIT_OBJECT_DIRECTORY pair). Empty when
/// the call added nothing.
struct GitArgv {
    std::vector<std::string> argv;
    std::vector<std::pair<std::string, std::string>> env;
};

/// What git printed. CODE is 0 on success, the exit status when git exited,
/// and -1 when a signal killed it (ovl::sys::wait).
struct GitCaptured {
    int code = 0;
    std::string out;
    std::string err;
};

struct CancelContext;

/// sessionCommand("git", ARGS...). Records argv when git_argv_record is on.
/// MERGE_STDERR preserves stdout/stderr write order like exec.Cmd.CombinedOutput.
/// CTX, when non-null, is Go's exec.CommandContext: a done context kills the
/// child's session and the result carries ctx->error().
GitCaptured git_capture(const std::vector<std::string> &args, std::string_view stream = {},
                        const std::vector<std::pair<std::string, std::string>> &env = {}, bool merge_stderr = false,
                        const CancelContext *ctx = nullptr);

/// gitIn: git -C DIR ARGS, stdout with trailing newlines removed. The error
/// text is Go's "git -C DIR ARGS: exit status N: STDERR".
std::expected<std::string, IoError> git_in_dir(const std::string &dir, const std::vector<std::string> &args,
                                               const CancelContext *ctx = nullptr);

/// A git argv that must exit 0. The error text is "ARGS: exit status N: OUTPUT"
/// so a caller can prefix "receive submodules: git ".
std::expected<void, IoError> git_must(const std::vector<std::string> &args);

/// Tests turn this on around one call and read git_argv_log. Off, the runner
/// records nothing, so a long-lived process does not grow a log.
void git_argv_record(bool on);
void git_argv_clear();
std::vector<GitArgv> git_argv_log();

/// flock of state/locks/NAME (ops.go lockFile). The parent directory is created.
std::expected<ovl::sys::UniqueFd, IoError>
project_flock(const std::string &state, const std::string &file_name,
              std::chrono::milliseconds timeout, std::string_view what);

/// createGitSourceRepository. OBJECTS is the client's pack. MODULES is the tar
/// of submodule packs, or nullptr when the client sent none. A missing module
/// commit refuses before update-ref and before the staging directory is renamed
/// onto REPO, so a fresh project publishes nothing.
std::expected<void, IoError>
create_git_source_repository(const GitSourceProject &project, std::string_view objects,
                             const std::string *modules, std::string_view tip);

/// fastForwardGitSource. The bool is whether the published line moved. A same
/// tip does not receive OBJECTS and does not call update-ref; it still imports
/// MODULES, so a retry repairs mirrors without advancing the line. Module
/// import finishes before update-ref, so a kill at modules-ref-created leaves
/// the published line where it was.
std::expected<bool, IoError>
fast_forward_git_source(const GitSourceProject &project, std::string_view objects,
                        const std::string *modules, std::string_view tip);

/// receiveObjects / receiveObjectsFrom. STREAM is the pack bytes (the caller's
/// buffer; this function does not take a second copy of it beyond the pipe
/// write). The pack is indexed in objects/incoming-* and moved into objects/pack
/// only after index-pack exits 0, .idx last.
std::expected<void, IoError> receive_objects(const std::string &repo, std::string_view stream);

/// fsyncRef. A missing loose ref file is not an error (a packed ref).
std::expected<void, IoError> fsync_ref(const std::string &repo, std::string_view ref);

/// sweepQuarantines. PROJECTS empty is a no-op. Removes objects/incoming-* and
/// a pack without its .idx, in canonical *.git repositories and in submodule
/// mirrors, once nothing in them has changed for kGitLockAge. A second call
/// removes nothing further.
void sweep_quarantines(std::string_view projects);

} // namespace ws

// SPDX-License-Identifier: GPL-2.0-or-later
//
// Folder FUSE daemons (CPPD-PROCESS section 7, the first process slice).
//
// Go starts a folder's tree mount by execing the fork with the option string
// folderMountOptionsWith builds (internal/engine/folder.go, the join at
// 1911-1916 plus the classifier and trash_exclude) and argv
// {binary, "-o", options, mountpoint} (folderMount, folder.go:2007). This
// component builds that argv and is the process that does the fork+exec.
// It does not start the repository mount (folderGitMount) and it does not
// talk to systemd: the slice owns the daemon itself.
//
// Liveness is the lockfile pair the fork maintains (fork src/main.cpp:355-380,
// take_mount_lock at 62-80):
//   PATH.alive  flock LOCK_EX from before the mount until the daemon exits.
//               A non-blocking LOCK_SH tells whether a daemon still serves it.
//   PATH.busy   OFD write lock while a handle is open, queried with
//               F_OFD_GETLK (overlay.hpp BusyLock).
// A free .alive lock is a dead daemon. A mountpoint that is still in this
// namespace's mount table, or whose stat returns ENOTCONN, while the daemon
// is dead, is a stale mount (measured: SIGKILL leaves the fuse line in
// mountinfo and stat returns ENOTCONN 107; fusermount3 -u -z clears it).
//
// The pid in /proc/locks for .alive is the daemonize parent, which has
// already exited (measured on this host: parent 2454804 in /proc/locks, live
// daemon 2454807 holding the fd). The supervisor records the process that
// still has PATH.alive open, and its /proc/pid/stat starttime (the same field
// folderLease.Start uses, folder_lease.go:64-75).

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include <sys/types.h>

#include "core/atomic_write.hpp"

namespace ws {

/// The inputs folderMountOptionsWith reads. Paths are absolute, as the fork
/// requires of lockfile, trash and git_dir. An empty git_repo is a folder
/// with no repository: the classifier gets store/no-git and git_refs=HEAD
/// (folderClassifierOptions). A non-empty git_repo is the folder's repository
/// path; the shadow is Dir(Dir(repo))/shadows/<id>.git (folder_shadow.go).
struct FolderMountRequest {
    std::string id;
    /// The folder's kind. "overlay" gets control=<store>/control.sock
    /// (controlOption, overlay_snapshot.go): it turns the writeback cache and
    /// FUSE passthrough off, so a git folder does not.
    std::string kind;
    std::string store;
    std::vector<std::string> lowers;
    std::string mountpoint;
    int owner_uid = 0;
    int owner_gid = 0;
    std::uint64_t trash_max_bytes = 0;
    std::uint64_t max_upper_bytes = 0;
    std::vector<std::string> build_dirs;
    std::string git_repo;
};

/// folderClassifierOptions (folder.go). A leading comma, then git_dir and
/// git_refs. An empty git_repo is a folder without a repository: the classifier
/// gets store/no-git, which does not exist, and git_refs=HEAD. Ruling R4: without
/// a git_dir the fork reads the client's upper as git's, and a `.git` planted
/// there makes entries evictable. A repository path uses the shadow repository
/// and refs/overlayfs-pipeline/head/<id>.
std::string folder_classifier_options(std::string_view store, std::string_view git_repo, std::string_view id);

/// The -o string. Same bytes as Go's folderMountOptionsWith on the same inputs.
std::string folder_mount_options(const FolderMountRequest &request);

/// {binary, "-o", options, mountpoint}. argv[0] is the binary path, as
/// folderMount's unix.Exec uses, not the literal "fuse-overlayfs".
std::vector<std::string> folder_mount_argv(const std::string &binary,
                                           const FolderMountRequest &request);

/// What a non-blocking probe of the lockfile pair saw. The probe never keeps
/// a lock: a successful LOCK_SH is unlocked before the descriptor is closed,
/// so the probe does not itself become a holder.
struct LockfileView {
    bool alive_file = false;
    bool alive_held = false; ///< LOCK_SH|LOCK_NB returned EWOULDBLOCK
    bool busy_file = false;
    bool busy = false; ///< F_OFD_GETLK of F_WRLCK saw a conflicting lock
};

/// The mountpoint as this process's namespace sees it.
struct MountPointView {
    bool in_mountinfo = false;
    bool fuse = false;  ///< statfs succeeded and the type is FUSE_SUPER_MAGIC
    int stat_errno = 0; ///< 0 when stat succeeded; ENOTCONN on a dead connection
};

struct FolderMountHealth {
    LockfileView locks;
    MountPointView mount;
    bool dead_daemon = false; ///< .alive is not held (missing file, or lock free)
    bool stale_mount = false; ///< dead daemon, and the mountpoint is still a mount
                               ///< or stat returned ENOTCONN
};

/// The record a successor adopts. In memory only: this slice has no store.
struct SupervisedMount {
    std::string id;
    pid_t pid = -1;
    std::uint64_t start_ticks = 0; ///< /proc/<pid>/stat starttime, field 22
    std::string lockfile;          ///< store/lock, not the .alive path
    std::string mountpoint;
    int owner_uid = 0;
    std::string binary;
};

/// An *exec.ExitError's text: "exit status N", or "signal: NAME" for -N.
std::string go_exit_text(int exit_code);

struct SpawnResult {
    int exit_code = 0; ///< 0-255, or -signal if the child died by a signal
    std::string out;
    std::string err;
    std::string start_error; ///< run_session_command: why it did not start, as exec.Cmd.Start says it
};

/// fork+exec ARGV with scrub_env of this process's environment (folderMount's
/// unix.Exec third argument). The child chdirs to / before exec, matching
/// mountFork's Dir and the fork's own daemonize. Extra descriptors are closed.
/// Returns when the exec'd process exits. The fork daemonizes, so a successful
/// mount is exit 0 of that parent, not of the daemon.
std::expected<SpawnResult, IoError> spawn_scrubbed(const std::vector<std::string> &argv);

/// Go's sessionCommand(ARGV...).Run() with cmd.Env = scrubEnv(os.Environ()):
/// ARGV[0] without a slash is looked up in $PATH, the child has an empty stdin
/// and this process's working directory. COMBINED: stderr goes into OUT, as
/// CombinedOutput. A program that does not start is start_error, not an error
/// of this call.
std::expected<SpawnResult, IoError> run_session_command(const std::vector<std::string> &argv, bool combined = false);

/// The error that Run returned, "" for nil.
std::string go_run_error(const SpawnResult &ran);

/// Pids that have PATH open (an fd whose target is that inode). This is how
/// the live daemon is found: /proc/locks names the exited daemonize parent.
std::vector<pid_t> processes_holding(std::string_view path);

/// Start the folder's tree daemon. On a non-zero exit the error text is the
/// fork's own stderr (a second start is "held by another process ...").
/// A parent that does not exit is diagnosed from /proc/<pid>/stack and that
/// pid is killed; nothing else is signalled.
std::expected<SupervisedMount, IoError> start_folder_mount(const std::string &binary,
                                                           const FolderMountRequest &request);

std::expected<FolderMountHealth, IoError> folder_mount_health(std::string_view lockfile,
                                                              std::string_view mountpoint);

/// SIGTERM the recorded pid, and only if its starttime still matches, then
/// fusermount3 -u -z the mountpoint (the folder unit's ExecStopPost). A pid
/// that is already gone is not an error. A pid that ignores SIGTERM is
/// SIGKILL'd after its /proc/<pid>/stack has been read; no other pid is
/// signalled.
std::expected<void, IoError> stop_folder_mount(const SupervisedMount &mount);

} // namespace ws

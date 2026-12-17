// SPDX-License-Identifier: GPL-2.0-or-later
//
// Per-folder Git repository and the engine's git view (port of
// internal/engine/folder_repo.go and folder_gitview.go, CPPD-GIT S1).
//
// git stays an external program. service_git_argv / shadow_git_argv /
// unset_module_worktree_argv are the command lines Go builds; the runners
// exec those slices and nothing else.

#pragma once

#include <sys/file.h>
#include <unistd.h>

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/journal_folder.hpp"

namespace ws {

/// Where a sandbox finds the canonical repository, and what every folder
/// repository's objects/info/alternates names (folder_repo.go gitStore).
inline constexpr std::string_view kGitStore = "/git-store";

/// A name below objects/<dir> that no git ever creates (folder_gitview.go).
inline constexpr std::string_view kObjectsLinkGuard = ".overlayfs-pipeline-no-link";

/// <private>/<project>/shadows/<id>.git, derived from Git.Repo as Go does.
std::string shadow_repo(const FolderRecord &folder);

/// <private>/<project>/gitviews/<id>.git. Empty when repo is empty.
std::string git_view_path(const FolderRecord &folder);

/// store/upper.
std::string folder_upper(const FolderRecord &folder);

/// The engine's template of every folder repository's config
/// (folder_repo.go folderRepoConfig).
std::string folder_repo_config(std::string_view empty_hooks);

/// GIT_DIR and the scrubbed environment Go's folderGitEnv appends to.
std::vector<std::string> folder_git_env(std::string_view repo,
                                        const std::vector<std::string> &alternates = {});

/// Canonical objects, plus sent objects when the record names them.
std::vector<std::string> folder_alternates(const FolderRecord &folder);

/// argv after the program name "git", as serviceGit builds it.
std::vector<std::string> service_git_argv(const FolderRecord &folder,
                                          const std::vector<std::string> &args);

/// argv after "git", as shadowGit builds it.
std::vector<std::string> shadow_git_argv(const std::vector<std::string> &args);

/// argv after "git" for unsetModuleWorktrees' config --unset-all.
std::vector<std::string> unset_module_worktree_argv(std::string_view config_path);

/// The protect= patterns of the git mount (folderGitProtect).
std::vector<std::string> folder_git_protect();

/// Rewrite config and alternates, drop pointer files, refuse a symlink,
/// remove whiteouts (sanitizeFolderRepo).
std::expected<void, IoError> sanitize_folder_repo(std::string_view repo,
                                                  std::string_view empty_hooks);

/// Build <repo>.tmp, read-tree BASE, rename into place, write the upper's
/// `.git` file (buildFolderRepo).
std::expected<void, IoError> build_folder_repo(const FolderRecord &folder, std::string_view base);

/// Rebuild the git view from the repository's state only (buildFolderGitView).
std::expected<std::string, IoError> build_folder_git_view(const FolderRecord &folder);

/// The same at an explicit service-owned path (buildFolderGitViewAt).
std::expected<std::string, IoError> build_folder_git_view_at(const FolderRecord &folder,
                                                            std::string_view view);

/// Write HEAD, the index and new objects back, never through a symlink
/// (syncBackFolderGitView).
std::expected<void, IoError> sync_back_folder_git_view(const FolderRecord &folder,
                                                      std::string_view view);

/// The commit HEAD names, read from files only (folderRepoHead). Empty when
/// it does not resolve.
std::string folder_repo_head(std::string_view repo);

/// Create the shadow repository when it has none (ensureShadowRepo).
std::expected<void, IoError> ensure_shadow_repo(const FolderRecord &folder);

/// The bytes deliverClientPack writes as overlayfs-pipeline-folder-head:
/// the commits it kept, one per line, a trailing newline (empty join is one
/// newline). The pack import that chooses the commits is not this slice.
std::string folder_head_bytes(const std::vector<std::string> &oids);
std::expected<void, IoError> write_folder_head(const FolderRecord &folder,
                                              const std::vector<std::string> &oids);

/// git on GITDIR with service_git_argv. Trimmed stdout, or an error whose
/// text is Go's "folder ID: git ARGS: exit status N: STDERR".
std::expected<std::string, IoError> service_git_output(const FolderRecord &folder,
                                                      std::string_view gitdir,
                                                      const std::vector<std::string> &args);

/// The same run with the folder's alternates replaced by ALTERNATES (the
/// environment Go's folderGitEnv builds). Trimmed stdout, the error text
/// above.
/// service_git_output_at with an object directory (Go's gitEnv obj: the
/// restore's plan objects, where its commits and trees are written). Raw
/// stdout, not trimmed: Go's restoreRunner.git returns cmd.Output() as it is,
/// and a blob read through this call is content, whitespace included.
std::expected<std::string, IoError> service_git_output_at_objects(const FolderRecord &folder, std::string_view gitdir,
                                                                 const std::vector<std::string> &alternates,
                                                                 const std::string &object_dir,
                                                                 const std::vector<std::string> &args);

std::expected<std::string, IoError> service_git_output_at(const FolderRecord &folder,
                                                         std::string_view gitdir,
                                                         const std::vector<std::string> &alternates,
                                                         const std::vector<std::string> &args);

/// The same run that keeps the exit status, untrimmed, as Go's
/// restoreRunner.merge reads it (merge-tree exits 1 on a conflict and its
/// stdout is still the answer).
struct ServiceGitRun {
    int code = 0;
    std::string out;
    std::string err;
};
/// service_git_output_status with an object directory (GIT_OBJECT_DIRECTORY).
std::expected<ServiceGitRun, IoError> service_git_output_status_at_objects(const FolderRecord &folder,
                                                                          std::string_view gitdir,
                                                                          const std::vector<std::string> &alternates,
                                                                          const std::string &object_dir,
                                                                          const std::vector<std::string> &args);

std::expected<ServiceGitRun, IoError> service_git_output_status(const FolderRecord &folder,
                                                               std::string_view gitdir,
                                                               const std::vector<std::string> &alternates,
                                                               const std::vector<std::string> &args);

/// copyObjects: loose objects and packs, never info/ or a quarantine. Creates
/// DST when it is missing, as filepath.WalkDir needs.
std::expected<void, IoError> copy_objects_to(std::string_view src, std::string_view dst);

/// lockShadowObjects (folder_agent.go:865): <repo>.objects-lock held
/// exclusively, released by the destructor. removeShadowRepo unlinks the file
/// while holding it, so after the unbounded flock the locked inode is checked
/// to be the one at the path, and the lock is taken again on the new file when
/// it is not. The lock owns its descriptor and never copies: a copy would
/// close the fd twice, the second time closing whatever number another thread
/// has opened there since (the audit helper's stdout pipe, measured).
struct ObjectsLock {
    int fd = -1;
    ObjectsLock() = default;
    explicit ObjectsLock(int raw) : fd(raw) {}
    ObjectsLock(const ObjectsLock &) = delete;
    ObjectsLock &operator=(const ObjectsLock &) = delete;
    ObjectsLock(ObjectsLock &&other) noexcept : fd(other.fd) { other.fd = -1; }
    ObjectsLock &operator=(ObjectsLock &&other) noexcept {
        if (this != &other) {
            release();
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }
    ~ObjectsLock() { release(); }
    void release() {
        if (fd >= 0) {
            ::flock(fd, LOCK_UN);
            ::close(fd);
            fd = -1;
        }
    }
};
std::expected<ObjectsLock, IoError> lock_objects(const std::string &repo);

/// keepPlanObjects: the plan's objects into the folder's shadow repository,
/// under the shadow objects lock. Nothing when the plan has no objects.
std::expected<void, IoError> keep_plan_objects(const FolderRecord &folder);
/// run_git: git ARGV_AFTER with ENV as the whole environment and STDIN_BYTES
/// on stdin, in a session of its own (R13), from /. What the tests call to
/// observe the process the service starts.
struct GitRan {
    int code = -1;
    std::string out;
    std::string err;
};
GitRan service_git_run(const std::vector<std::string> &argv_after, const std::vector<std::string> &env,
                       std::string_view stdin_bytes);

/// The argv of the last git this process exec'd (program name first). Tests
/// compare it to the builder. Empty before any run.
const std::vector<std::string> &last_git_argv();

} // namespace ws

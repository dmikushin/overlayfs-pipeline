// SPDX-License-Identifier: GPL-2.0-or-later
//
// The libc calls of this repository that ovl::sys does not wrap.
//
// cpp/CMakeLists.txt says libc is reached only through ovl::sys. The fork has
// no clock_gettime, localtime_r, getpid or getenv wrapper, and no quotactl_fd,
// and R9 forbids editing the fork to add one. These live here, in this
// repository, so the audit writer and the quota measure do not call libc
// themselves. flock stays in lock.cpp, which already calls it.

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sys/process.hpp"

namespace ws::sysx {

int get_pid() noexcept;

/// The value of NAME, copied. Empty when unset. A later setenv cannot dangle it.
std::string get_env(std::string_view name);

struct Realtime {
    int64_t sec = 0;
    int32_t nsec = 0;
};

/// CLOCK_REALTIME. Zero when the call fails.
Realtime realtime_clock() noexcept;

struct LocalTime {
    int year = 1970;
    int month = 1;
    int day = 1;
    int hour = 0;
    int minute = 0;
    int second = 0;
    int offset_seconds = 0;
    bool ok = false;
};

/// localtime_r of a CLOCK_REALTIME second. ok is false when the conversion fails.
LocalTime local_time(int64_t sec) noexcept;

/// struct if_dqblk of <linux/quota.h>, the reply of Q_GETQUOTA. Meaning the
/// same block layout, spelled out rather than taken from the kernel header:
/// including <linux/quota.h> beside <sys/xattr.h> redefines the uapi types the
/// libc headers already declare (the note in sys/statx.hpp). The layout is
/// fixed at 72 bytes: eight uint64 fields, uint32 valid, uint32 pad.
struct Dqblk {
    uint64_t b_hard_limit = 0;
    uint64_t b_soft_limit = 0;
    uint64_t cur_space = 0;
    uint64_t i_hard_limit = 0;
    uint64_t i_soft_limit = 0;
    uint64_t cur_inodes = 0;
    uint64_t b_time = 0;
    uint64_t i_time = 0;
    uint32_t valid = 0;
    uint32_t pad = 0;
};
static_assert(sizeof(Dqblk) == 72, "struct if_dqblk");

/// quotactl_fd(2): Q_GETQUOTA for UID on the filesystem of the open
/// descriptor FD. It works for tmpfs, which has no block device for
/// quotactl(2) to name. Returns the errno: 0 on success, with Q filled;
/// ESRCH means the filesystem has no quota enabled.
int quotactl_fd_getquota(int fd, uint32_t uid, Dqblk &q) noexcept;

/// ovl::sys::spawn_piped plus setsid in the child before dup2/exec (R13).
/// Go's sessionCommand sets Setsid so a kill(0) from git never reaches this
/// process. The fork's spawn_piped does not, and R9 forbids editing the fork.
/// ENV_ADD is laid over the inherited environment (Command::env additions).
/// The status pipe is the same protocol: a failed setsid/chdir/exec writes
/// errno and _exit(127); a successful exec closes the pipe and the parent
/// reads EOF. Returns the same Spawned the fork's spawn returns.
/// git_source's git_run and folder_rechain's rechain_git_capture use this.
/// MERGE_STDERR makes child stderr share stdout's pipe, matching exec.Cmd.CombinedOutput.
std::expected<ovl::sys::Spawned, int>
spawn_piped_session(std::string_view program, const std::vector<std::string> &args,
                    const std::vector<std::pair<std::string, std::string>> &env_add,
                    std::string_view cwd, bool merge_stderr = false);

/// The same spawn with ENV as the child's entire environment (exec.Cmd.Env
/// set to the same list), not a merge with the inherited one. workspaceUserTool
/// runs systemctl with scrubEnv(os.Environ()) plus the runtime defaults.
std::expected<ovl::sys::Spawned, int>
spawn_piped_session_env(std::string_view program, const std::vector<std::string> &args,
                        const std::vector<std::string> &env, std::string_view cwd,
                        bool merge_stderr = false);

/// Start PROGRAM in a session of its own while retaining this process's stdin,
/// stdout and stderr. The child reports a setsid or exec failure over a private
/// status pipe before exiting 127; success returns its pid for waitpid.
std::expected<pid_t, int> spawn_inherited_session(std::string_view program,
                                                  const std::vector<std::string> &args);

/// folder_repo's service_git_run and folder_shadow's shadow_exec_capture.
/// ENV is the child's entire environment, not a merge with environ. CWD is
/// chdir'd when non-empty. stdin, stdout and stderr are pipes. setsid runs
/// before dup2/exec. A failed exec is the child's exit 127, not an error of
/// this call: the caller waits and reads stderr. PERROR_EXEC writes
/// perror("exec") to that stderr (folder_shadow). REQUIRE_CHDIR makes a
/// failed chdir _exit(127) before exec (folder_repo); otherwise a failed
/// chdir is ignored and exec continues (folder_shadow).
std::expected<ovl::sys::Spawned, int>
spawn_replaced_env_session(std::string_view program, const std::vector<std::string> &args,
                           const std::vector<std::string> &env, std::string_view cwd, bool perror_exec,
                           bool require_chdir);

/// folder_fuse's spawn_scrubbed. setsid, then the site's own sequence: dup2
/// stdout and stderr pipes, close those ends, close_range(3, ~0), chdir /,
/// execve with ENV as the entire environment (the caller's scrubbed list).
/// Stdin is the inherited descriptor. A failed exec writes
/// "folder_fuse: execve PATH failed (ERR)\n" to the stderr pipe and
/// _exit(127); this call still returns the child so the parent reads that line.
std::expected<ovl::sys::Spawned, int>
spawn_scrubbed_session(const std::vector<std::string> &argv, const std::vector<std::string> &env);

/// folder_lifecycle's capture_git. setsid, dup2 a pipe onto stdout, close both
/// ends, execv PROGRAM (no PATH search) with the inherited environment.
/// stdin and stderr stay inherited. A failed exec is exit 127; the caller
/// reads stdout_read and waits. Only stdout_read is set on the result.
std::expected<ovl::sys::Spawned, int>
spawn_stdout_exec_session(std::string_view program, const std::vector<std::string> &args);

} // namespace ws::sysx

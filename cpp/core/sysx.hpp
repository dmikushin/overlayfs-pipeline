// SPDX-License-Identifier: GPL-2.0-or-later
//
// The four libc calls the audit writer needs that ovl::sys does not wrap.
//
// cpp/CMakeLists.txt says libc is reached only through ovl::sys. The fork has
// no clock_gettime, localtime_r, getpid or getenv wrapper, and R9 forbids
// editing the fork to add one. These live here, in this repository, so the
// audit writer does not call libc itself. flock stays in lock.cpp, which
// already calls it.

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

/// ovl::sys::spawn_piped plus setsid in the child before dup2/exec (R13).
/// Go's sessionCommand sets Setsid so a kill(0) from git never reaches this
/// process. The fork's spawn_piped does not, and R9 forbids editing the fork.
/// ENV_ADD is laid over the inherited environment (Command::env additions).
/// The status pipe is the same protocol: a failed setsid/chdir/exec writes
/// errno and _exit(127); a successful exec closes the pipe and the parent
/// reads EOF. Returns the same Spawned the fork's spawn returns.
/// git_source's git_run and folder_rechain's rechain_git_capture use this.
std::expected<ovl::sys::Spawned, int>
spawn_piped_session(std::string_view program, const std::vector<std::string> &args,
                    const std::vector<std::pair<std::string, std::string>> &env_add,
                    std::string_view cwd);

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

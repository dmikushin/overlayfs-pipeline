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

/// How the child's descriptors are set up between fork and exec. setsid is
/// not part of it: every variant calls setsid first (R13).
struct SessionSpawn {
    /// Pipes of {read end, write end} created before the fork; -1 means none.
    int pipes[4][2] = {{-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}};
    /// The status pipe. Its write end is never dup2()ed and is closed on exec.
    int status_pipe[2] = {-1, -1};
    /// PIPES[dup2_in[0]] is the child's fd 0; -1 leaves the inherited fd 0
    /// alone (folder_fuse's daemon does not set stdin up).
    int dup2_in = -1;
    /// PIPES[dup2_out[0]][1] is the child's fd 1, PIPES[dup2_out[1]][1] its 2.
    int dup2_out[2] = {0, 1};
    /// close_range(3, ~0) before the dup2s (folder_fuse's daemon).
    bool close_all_fds = false;
    /// env_list is ENVIRON plus these entries (folder_fuse's scrub_env); an
    /// empty env_list means the inherited environ (the fork's env_with).
    bool env_is_list = false;
    /// chdir(CWD). An execvpe PATH search uses PROGRAM; execv needs PROGRAM to
    /// be a path (folder_fuse execs argv[0] as given).
    std::string cwd;
    bool search_path = true;
};

/// ovl::sys::spawn_piped plus setsid in the child before dup2/exec (R13).
/// Go's sessionCommand sets Setsid so a kill(0) from git never reaches this
/// process. The fork's spawn_piped does not, and R9 forbids editing the fork.
/// The status pipe is the same protocol: a failed setsid/chdir/exec writes
/// errno and _exit(127); a successful exec closes the pipe and the parent
/// reads EOF. Returns the same Spawned the fork's spawn returns.
std::expected<ovl::sys::Spawned, int>
spawn_piped_session(std::string_view program, const std::vector<std::string> &args,
                    const std::vector<std::pair<std::string, std::string>> &env_add,
                    std::string_view cwd);

/// The same fork as spawn_piped_session, for a child whose descriptors are
/// not the standard four pending pipes (folder_fuse's daemon: stderr and
/// stdout pipes, no stdin, close_range, a scrubbed environment list).
/// Returns once the child execs; a failed setsid, chdir or exec is the
/// unexpected errno and the child is already reaped.
std::expected<ovl::sys::Spawned, int>
spawn_session(std::string_view program, const std::vector<std::string> &args,
              const std::vector<std::string> &env_list, const SessionSpawn &spawn);

} // namespace ws::sysx

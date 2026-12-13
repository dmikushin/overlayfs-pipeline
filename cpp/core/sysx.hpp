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
#include <string>
#include <string_view>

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

} // namespace ws::sysx

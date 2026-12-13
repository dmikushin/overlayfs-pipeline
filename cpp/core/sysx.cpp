// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/sysx.hpp"

#include <time.h>
#include <unistd.h>

#include <cstdlib>

namespace ws::sysx {

int get_pid() noexcept { return ::getpid(); }

std::string get_env(std::string_view name) {
    const std::string key(name);
    const char *value = std::getenv(key.c_str());
    return value == nullptr ? std::string() : std::string(value);
}

Realtime realtime_clock() noexcept {
    struct timespec ts {};
    if (::clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return {};
    }
    return {static_cast<int64_t>(ts.tv_sec), static_cast<int>(ts.tv_nsec)};
}

LocalTime local_time(int64_t sec) noexcept {
    const time_t t = static_cast<time_t>(sec);
    struct tm local {};
    if (::localtime_r(&t, &local) == nullptr) {
        return {};
    }
    LocalTime out;
    out.year = local.tm_year + 1900;
    out.month = local.tm_mon + 1;
    out.day = local.tm_mday;
    out.hour = local.tm_hour;
    out.minute = local.tm_min;
    out.second = local.tm_sec;
    out.offset_seconds = static_cast<int>(local.tm_gmtoff);
    out.ok = true;
    return out;
}

} // namespace ws::sysx

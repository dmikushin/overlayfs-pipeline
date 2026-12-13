// SPDX-License-Identifier: GPL-2.0-or-later

#include "support.hpp"

#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <string>

#include <dlfcn.h>

namespace {

// The C library's definition of NAME, whoever else defines it.
//
// RTLD_DEFAULT (not RTLD_NEXT, from which glibc excludes the calling object)
// searches the global scope in load order, and this object is the program: a
// library loaded later (gtest) cannot win. The result is checked against the
// program itself: a definition in THIS object means the link or the headers
// redirected the name (see tests/support.hpp), not a library.
void *next_symbol(const char *name) {
    static const void *const program_base = [] {
        Dl_info info{};
        const int rc = ::dladdr(reinterpret_cast<const void *>(&next_symbol), &info);
        return rc != 0 ? static_cast<const void *>(info.dli_fbase) : nullptr;
    }();
    void *const p = ::dlsym(RTLD_DEFAULT, name);
    Dl_info info{};
    if (p != nullptr && ::dladdr(p, &info) != 0 && info.dli_fbase == program_base) {
        return nullptr;
    }
    return p;
}

} // namespace

int TestSetenv(const char *name, const char *value, bool overwrite) {
    static auto fn = reinterpret_cast<int (*)(const char *, const char *, int)>(next_symbol("setenv"));
    return fn != nullptr ? fn(name, value, overwrite ? 1 : 0) : -1;
}

int TestUnsetenv(const char *name) {
    static auto fn = reinterpret_cast<int (*)(const char *)>(next_symbol("unsetenv"));
    return fn != nullptr ? fn(name) : -1;
}

std::string TestGetenv(const char *name) {
    static auto fn = reinterpret_cast<char *(*)(const char *)>(next_symbol("getenv"));
    const char *value = fn != nullptr ? fn(name) : nullptr;
    return value == nullptr ? std::string() : std::string(value);
}

namespace ws::test {

std::string env_value(const char *name) {
    const std::string prefix = std::string(name) + "=";
    for (char **entry = ::environ; entry != nullptr && *entry != nullptr; ++entry) {
        if (std::strncmp(*entry, prefix.c_str(), prefix.size()) == 0) {
            return std::string(*entry + prefix.size());
        }
    }
    return {};
}

bool env_is(const char *name, const char *value) { return env_value(name) == value; }

bool environment_works() {
    const char *const name = "WSCORE_ENVIRONMENT_PROBE";
    ::setenv(name, "1", 1);
    const bool visible_to_getenv = ::getenv(name) != nullptr;
    const bool in_block = env_value(name) == "1";
    ::unsetenv(name);
    return visible_to_getenv && in_block;
}


std::vector<std::string> strings_of(const std::string &path) {
    const std::string bytes = read_file(path);
    std::vector<std::string> out;
    std::string run;
    for (const char c : bytes) {
        const bool printable = c >= 0x20 && c < 0x7f;
        if (printable) {
            run.push_back(c);
        } else {
            if (run.size() >= 4) {
                out.push_back(run);
            }
            run.clear();
        }
    }
    if (run.size() >= 4) {
        out.push_back(run);
    }
    return out;
}

uint32_t free_key(const std::map<uint32_t, std::string> &codes, uint32_t limit) {
    for (uint32_t key = 0; key < limit; ++key) {
        if (codes.find(key) == codes.end()) {
            return key;
        }
    }
    return limit;
}

} // namespace ws::test

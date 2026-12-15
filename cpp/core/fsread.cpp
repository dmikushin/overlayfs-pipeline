// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/fsread.hpp"

#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>

#include "core/json_go.hpp"

namespace ws::fsread {
namespace {

void write_all(int fd, const std::string &text) {
    const char *at = text.data();
    std::size_t left = text.size();
    while (left != 0) {
        const ssize_t n = ::write(fd, at, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return;
        at += n;
        left -= static_cast<std::size_t>(n);
    }
}

std::string stdin_text() {
    std::string in;
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(STDIN_FILENO, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return in;
        in.append(buf, static_cast<std::size_t>(n));
    }
}

std::string go_errno(int err) {
    std::string text = std::strerror(err);
    if (!text.empty() && text[0] >= 'A' && text[0] <= 'Z') text[0] = static_cast<char>(text[0] - 'A' + 'a');
    return text;
}

} // namespace

int main() {
    const std::string input = stdin_text();
    auto request = json::parse(input);
    if (!request || !request->is_object()) {
        write_all(STDERR_FILENO, "fs-read: read the request on stdin: invalid character\n");
        return 2;
    }
    const json::Value *group = request->field("group");
    const json::Value *path = request->field("config_path");
    if (group == nullptr || group->kind() != json::Value::Kind::String || path == nullptr ||
        path->kind() != json::Value::Kind::String) {
        write_all(STDERR_FILENO, "fs-read: read the request on stdin: invalid character\n");
        return 2;
    }
    if (group->str() != "config") {
        write_all(STDERR_FILENO, "fs-read: unknown group \"" + group->str() + "\"\n");
        return 2;
    }
    FILE *file = std::fopen(path->str().c_str(), "rb");
    std::string value;
    std::string error;
    if (file == nullptr) {
        error = "read " + path->str() + ": open " + path->str() + ": " + go_errno(errno);
    } else {
        char buf[4096];
        for (;;) {
            const std::size_t n = std::fread(buf, 1, sizeof buf, file);
            value.append(buf, n);
            if (n < sizeof buf) {
                if (std::ferror(file)) error = "read " + path->str() + ": read " + path->str() + ": " + go_errno(errno);
                break;
            }
        }
        std::fclose(file);
    }
    std::string reply = "{\"value\":" + json::Value::string(value).dump();
    if (!error.empty()) reply += ",\"error\":" + json::Value::string(error).dump();
    reply += "}\n";
    write_all(STDOUT_FILENO, reply);
    return 0;
}

} // namespace ws::fsread

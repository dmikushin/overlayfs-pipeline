// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/path_util.hpp"

#include <cctype>
#include <iostream>
#include <string>

namespace {

int hex_value(char byte) {
    if (byte >= '0' && byte <= '9') return byte - '0';
    byte = static_cast<char>(std::tolower(static_cast<unsigned char>(byte)));
    if (byte >= 'a' && byte <= 'f') return byte - 'a' + 10;
    return -1;
}

std::string decode_hex(const std::string &line) {
    std::string bytes;
    if (line.size() % 2 != 0) return bytes;
    bytes.reserve(line.size() / 2);
    for (std::size_t at = 0; at < line.size(); at += 2) {
        const int high = hex_value(line[at]);
        const int low = hex_value(line[at + 1]);
        if (high < 0 || low < 0) return {};
        bytes.push_back(static_cast<char>((high << 4) | low));
    }
    return bytes;
}

} // namespace

int main() {
    std::string line;
    while (std::getline(std::cin, line)) {
        std::cout << ws::go_quote(decode_hex(line)) << '\n';
    }
}

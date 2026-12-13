// SPDX-License-Identifier: GPL-2.0-or-later

#include "support.hpp"

#include <string>

namespace ws::test {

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

} // namespace ws::test

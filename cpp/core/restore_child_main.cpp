// SPDX-License-Identifier: GPL-2.0-or-later
//
// A fresh process for the restore's kill points. The test writes ROOT/world.txt
// and the folder record; this process runs run_restore. argv: run ROOT

#include <fstream>
#include <iostream>
#include <map>
#include <string>

#include "core/folder_rechain.hpp"
#include "core/folder_restore.hpp"

namespace {

std::map<std::string, std::string> load_world(const std::string &path) {
    std::ifstream in(path);
    std::map<std::string, std::string> out;
    std::string line;
    while (std::getline(in, line)) {
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        out.emplace(line.substr(0, eq), line.substr(eq + 1));
    }
    return out;
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 3 || std::string(argv[1]) != "run") {
        std::cerr << "restore_child: usage: run ROOT\n";
        return 2;
    }
    const std::string root = argv[2];
    const auto fields = load_world(root + "/world.txt");
    ws::Layout layout;
    layout.state = fields.at("state");
    auto record = ws::load_folder_record(layout, fields.at("id"));
    if (!record) {
        std::cerr << "load: " << record.error().to_string() << "\n";
        return 1;
    }
    auto ran = ws::run_restore_job(*record, fields.at("old_base"));
    if (!ran) {
        std::cerr << ran.error().text;
        return ran.error().status;
    }
    std::cout << *ran;
    return 0;
}

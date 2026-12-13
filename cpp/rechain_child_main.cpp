// SPDX-License-Identifier: GPL-2.0-or-later
//
// A fresh process for the rechain kill points. The test writes ROOT/world.txt
// and the folder record; this process runs folder_rechain or recover_rechain.
// argv: run ROOT | recover ROOT

#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "core/folder_rechain.hpp"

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

std::vector<std::string> split_colon(const std::string &text) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start < text.size()) {
        const auto colon = text.find(':', start);
        out.push_back(text.substr(start, colon == std::string::npos ? std::string::npos : colon - start));
        if (colon == std::string::npos) {
            break;
        }
        start = colon + 1;
    }
    return out;
}

ws::RechainWorld world_from(const std::map<std::string, std::string> &fields) {
    ws::RechainWorld world;
    world.layout.state = fields.at("state");
    world.fuse_bin = fields.at("fuse");
    world.views_root = fields.at("views");
    world.object_store = fields.at("objects");
    world.mount_request.store = fields.at("store");
    world.mount_request.id = fields.at("id");
    world.mount_request.mountpoint = fields.at("mountpoint");
    return world;
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 3) {
        std::cerr << "rechain_child: usage: run|recover ROOT\n";
        return 2;
    }
    const std::string mode = argv[1];
    const std::string root = argv[2];
    const auto fields = load_world(root + "/world.txt");
    auto world = world_from(fields);
    if (mode == "recover") {
        auto recovered = ws::recover_rechain(world, fields.at("id"));
        if (!recovered) {
            std::cerr << "recover: " << recovered.error().to_string() << "\n";
            return 1;
        }
        return 0;
    }
    if (mode != "run") {
        std::cerr << "rechain_child: unknown mode " << mode << "\n";
        return 2;
    }
    auto record = ws::load_folder_record(world.layout, fields.at("id"));
    if (!record) {
        std::cerr << "load: " << record.error().to_string() << "\n";
        return 1;
    }
    auto ran = ws::folder_rechain(world, *record, fields.at("base"), fields.at("generation"),
                                  split_colon(fields.at("new_lowers")));
    if (!ran) {
        std::cerr << "rechain: " << ran.error().to_string() << "\n";
        return 1;
    }
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
//
// Fresh process for the folder create/remove kill points.
// argv: create|remove|recover|release ROOT
// ROOT/world.txt is key=value lines. The snapshot store is ROOT/snaps.

#include <iostream>
#include <fstream>
#include <map>
#include <string>
#include <sys/stat.h>

#include "core/folder_lifecycle.hpp"
#include "core/folder_rechain.hpp"
#include "core/folder_restore.hpp"
#include "core/folder_shadow.hpp"
#include "core/folder_tick.hpp"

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

ws::LifecycleWorld world_from(const std::map<std::string, std::string> &fields, ws::SnapshotStore &snaps) {
    ws::LifecycleWorld world;
    world.layout.root = fields.at("root");
    world.layout.state = fields.at("state");
    world.folders_dir = fields.at("folders");
    world.fuse_bin = fields.at("fuse");
    world.snaps = &snaps;
    world.check_linger = fields.count("linger") == 0 || fields.at("linger") != "0";
    if (fields.count("config") != 0) {
        world.config_path = fields.at("config");
    }
    if (fields.count("self") != 0) {
        world.self_path = fields.at("self");
    }
    return world;
}

int finish_killed_restore(const ws::Layout &layout) {
    auto record = ws::load_folder_record(layout, "f");
    if (!record) {
        std::cerr << "load: " << record.error().to_string() << "\n";
        return 1;
    }
    struct stat plan {};
    if (::stat((record->store + "/rechain-plan/plan.json").c_str(), &plan) == 0) {
        const std::string old_base = record->pending ? record->pending->old_base : std::string();
        auto ran = ws::run_restore_job(*record, old_base);
        if (!ran) {
            std::cerr << ran.error().text;
            return ran.error().status;
        }
        return 0;
    }
    const std::string why = ws::folder_lost_reason(*record);
    auto ran = ws::restore_lost(layout, *record, why, {});
    if (!ran) {
        std::cerr << "restore_lost: " << ran.error().to_string() << "\n";
        return 1;
    }
    auto saved = ws::save_folder_record(layout, *record);
    if (!saved) {
        std::cerr << "save: " << saved.error().to_string() << "\n";
        return 1;
    }
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 3) {
        std::cerr << "lifecycle_child: usage: create|remove|recover|release|restore-run|restore-recover ROOT\n";
        return 2;
    }
    const std::string mode = argv[1];
    const std::string root = argv[2];
    const auto fields = load_world(root + "/world.txt");
    if (mode == "restore-run") {
        ws::Layout layout;
        layout.state = fields.count("state") != 0 ? fields.at("state") : root + "/state";
        auto record = ws::load_folder_record(layout, "f");
        if (!record) {
            std::cerr << "load: " << record.error().to_string() << "\n";
            return 1;
        }
        const std::string old_base = record->pending ? record->pending->old_base : std::string();
        auto ran = ws::run_restore_job(*record, old_base);
        if (!ran) {
            std::cerr << ran.error().text;
            return ran.error().status;
        }
        std::cout << *ran;
        return 0;
    }
    if (mode == "restore-recover") {
        ws::Layout layout;
        layout.state = fields.count("state") != 0 ? fields.at("state") : root + "/state";
        ws::LifecycleWorld restore_world;
        restore_world.layout = layout;
        restore_world.folders_dir = layout.state + "/folders";
        restore_world.fuse_bin = "";
        auto ticked = ws::folder_tick_one(restore_world, "f", 0, 0);
        if (!ticked) {
            std::cerr << "tick: " << ticked.error().to_string() << "\n";
            return 1;
        }
        return finish_killed_restore(layout);
    }
    const std::string snaps_path = fields.count("snaps") != 0 ? fields.at("snaps") : root + "/snaps";
    auto snaps = ws::SnapshotStore::open_meta(snaps_path);
    if (!snaps) {
        std::cerr << "lifecycle_child: open store: " << snaps.error().text << "\n";
        return 1;
    }
    auto world = world_from(fields, *snaps);
    if (mode == "recover") {
        auto ran = ws::recover_folder_journals(world, fields.at("id"));
        if (!ran) {
            std::cerr << "recover: " << ran.error().to_string() << "\n";
            snaps->close();
            return 1;
        }
        snaps->close();
        return 0;
    }
    if (mode == "create") {
        ws::FolderCreateSpec spec;
        spec.project = fields.at("project");
        spec.id = fields.at("id");
        spec.kind = fields.at("kind");
        spec.path_in_container = fields.at("path");
        spec.owner_uid = std::stoi(fields.at("uid"));
        spec.owner_gid = std::stoi(fields.at("gid"));
        spec.max_upper_bytes = 1 << 20;
        spec.trash_max_bytes = 1 << 20;
        spec.created = "2026-12-08T10:00:00Z";
        spec.generation = fields.at("generation");
        if (fields.count("base") != 0) {
            spec.base = fields.at("base");
        }
        if (fields.count("gen_commit") != 0) {
            spec.gen_commit = fields.at("gen_commit");
        }
        if (fields.count("canonical") != 0) {
            spec.canonical = fields.at("canonical");
        }
        if (fields.count("repo") != 0) {
            spec.repo = fields.at("repo");
        }
        if (fields.count("hooks") != 0) {
            spec.empty_hooks = fields.at("hooks");
        }
        auto ran = ws::folder_create(world, spec);
        if (!ran) {
            std::cerr << "create: " << ran.error().to_string() << "\n";
            snaps->close();
            return 1;
        }
        snaps->close();
        return 0;
    }
    if (mode == "remove") {
        auto record = ws::load_folder(world.layout, fields.at("id"));
        if (!record) {
            std::cerr << "load: " << record.error().to_string() << "\n";
            snaps->close();
            return 1;
        }
        auto ran = ws::finish_remove(world, *record);
        if (!ran) {
            std::cerr << "remove: " << ran.error().to_string() << "\n";
            snaps->close();
            return 1;
        }
        snaps->close();
        return 0;
    }
    if (mode == "release") {
        auto ran = ws::folder_release(world, std::stoi(fields.at("uid")), fields.at("id"));
        if (!ran) {
            std::cerr << "release: " << ran.error().to_string() << "\n";
            snaps->close();
            return 1;
        }
        std::cout << *ran;
        snaps->close();
        return 0;
    }
    std::cerr << "lifecycle_child: unknown mode " << mode << "\n";
    snaps->close();
    return 2;
}

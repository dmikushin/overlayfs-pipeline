// SPDX-License-Identifier: GPL-2.0-or-later
//
// A fresh process for the restore's kill points, and for the recovery a kill
// is finished by. The test seeds ROOT and the folder record (state=<ROOT>/state)
// and runs one of:
//   run ROOT      the restore job (ws::run_restore_job), the report on stdout
//   recover ROOT  what the next daemon start does (Go's recoverRestore): the
//                 folder restore journal rests -> the folder pass's recovery
//                 (ws::folder_tick_one, whose recover_restore runs
//                 restore_lost and its rerun with the plan left in place); the
//                 record still pending -> restore_lost itself, which journals
//                 and reruns.

#include <fstream>
#include <iostream>
#include <map>
#include <string>

#include "core/folder_lifecycle.hpp"
#include "core/folder_rechain.hpp"
#include "core/folder_restore.hpp"
#include "core/folder_shadow.hpp"
#include "core/folder_tick.hpp"
#include "core/folder_restore_state.hpp"
#include <cstdio>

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

// restore_lost_world: the recovery for a record still pending its restore. The
// host is empty, which restore_lost accepts (no view to prepare, no mount to
// start: the fixture has neither).
int recover_pending(const std::string &root) {
    ws::Layout layout;
    layout.state = root + "/state";
    auto record = ws::load_folder_record(layout, "f");
    if (!record) {
        std::cerr << "load: " << record.error().to_string() << "\n";
        return 1;
    }
    const std::string why = record->lost ? record->lost->reason : std::string();
    auto ran = ws::restore_lost(layout, *record, why);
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
        std::cerr << "restore_child: usage: run|recover ROOT\n";
        return 2;
    }
    const std::string command = argv[1];
    const std::string root = argv[2];
    const auto fields = load_world(root + "/world.txt");
    const std::string state = fields.count("state") != 0 ? fields.at("state") : root + "/state";
    ws::Layout layout;
    layout.state = state;
    if (command == "run") {
        {
            std::ifstream raw(state + "/folders/f.json");
            std::string text((std::istreambuf_iterator<char>(raw)), std::istreambuf_iterator<char>());
            fprintf(stderr, "PROBE record-file=%s\nPROBE record-text=%s\n", (state + "/folders/f.json").c_str(), text.c_str());
        }
        auto record = ws::load_folder_record(layout, "f");
        if (!record) {
            std::cerr << "load: " << record.error().to_string() << "\n";
            return 1;
        }
        // folderRestoreJob runs the job with r.Pending.OldBase.
        const std::string old_base = record->pending ? record->pending->old_base : (record->lost ? record->lost->store : std::string());
        {
            auto sh = ws::read_restore_shadow(*record);
            if (!sh) {
                fprintf(stderr, "PROBE read_restore_shadow: %s\n", sh.error().reason.c_str());
            } else {
                fprintf(stderr, "PROBE shadow commit=%s head=%s base=%s index_tree=%s w_tree=%s\n", sh->commit.c_str(), sh->head.c_str(), sh->base.c_str(), sh->index_tree.c_str(), sh->w_tree.c_str());
            }
            fprintf(stderr, "PROBE pending=%d base=%s old_base=%s git.base=%s\n", record->pending ? 1 : 0, record->pending ? record->pending->base.c_str() : "-", old_base.c_str(), record->git ? record->git->base.c_str() : "?");
        }
        auto ran = ws::run_restore_job(*record, old_base);
        if (!ran) {
            std::cerr << ran.error().text;
            return ran.error().status;
        }
        std::cout << *ran;
        return 0;
    }
    if (command == "recover") {
        ws::LifecycleWorld world;
        world.layout = layout;
        world.folders_dir = state + "/folders";
        world.fuse_bin = "";
        // No folder has a mount in the fixture, so the pass starts none; a
        // reap is never asked for (hours 0).
        auto ticked = ws::folder_tick_one(world, "f", 0, 0);
        if (!ticked) {
            std::cerr << "tick: " << ticked.error().to_string() << "\n";
            return 1;
        }
        auto record = ws::load_folder_record(layout, "f");
        if (!record) {
            std::cerr << "load: " << record.error().to_string() << "\n";
            return 1;
        }
        // recover_restore finishes from the journal without a job (the record
        // is no longer pending); a pending record is rerun as Go's
        // recoverRestore calls folderRestoreLost.
        if (!record->pending) {
            return 0;
        }
        return recover_pending(root);
    }
    std::cerr << "restore_child: unknown command " << command << "\n";
    return 2;
}

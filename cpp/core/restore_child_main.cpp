// SPDX-License-Identifier: GPL-2.0-or-later
//
// A fresh process for the restore's kill points, and for the recovery that
// finishes a kill. The test seeds ROOT and the folder record (state=<ROOT>/state,
// id f) and runs one of:
//   run ROOT      the restore job (ws::run_restore_job with the record's
//                 pending old_base, as folderRestoreJob runs it); the report
//                 goes to stdout.
//   recover ROOT  what the next daemon start does (Go's recoverRestore; the
//                 decisions are finish_a_killed_restore's, below).

#include <sys/stat.h>

#include <fstream>
#include <iostream>
#include <map>
#include <string>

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

// finish_a_killed_restore: what the next daemon start does for a restore a
// SIGKILL interrupted (Go's recoverRestore, folder_shadow.go:787, through
// folderRestoreLost). A plan in the store means the store-loss recovery
// reached the job and the job was killed inside it; the plan is that job's
// state, so the job is run again, which reads the plan and resumes it (the
// restore resumed is idempotent). The restore's three kill points all follow
// the plan's rename, so every one of them leaves it. With no plan nothing of
// the restore started; restore_lost then finds the store's upper gone (the
// fixture's store loss) and reports the folder lost, which writes no plan
// and leaves the record's pending in place. That report is the job's, which
// recoverRestore does not print; this child prints what it can and the test
// compares the folder's state, not a recovery report.
int finish_a_killed_restore(const ws::Layout &layout) {
    auto record = ws::load_folder_record(layout, "f");
    if (!record) {
        std::cerr << "load: " << record.error().to_string() << "\n";
        return 1;
    }
    struct stat plan_st {};
    if (::stat((record->store + "/rechain-plan/plan.json").c_str(), &plan_st) == 0) {
        // folderRestoreJob runs the job with r.Pending.OldBase; the plan is
        // resumed from the record's pending, which folderRestoreLost leaves in
        // place until the job returns.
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
        std::cerr << "restore_child: usage: run|recover ROOT\n";
        return 2;
    }
    const std::string command = argv[1];
    const std::string root = argv[2];
    const auto fields = load_world(root + "/world.txt");
    ws::Layout layout;
    layout.state = fields.count("state") != 0 ? fields.at("state") : root + "/state";
    if (command == "run") {
        auto record = ws::load_folder_record(layout, "f");
        if (!record) {
            std::cerr << "load: " << record.error().to_string() << "\n";
            return 1;
        }
        // folderRestoreJob runs the job with r.Pending.OldBase.
        const std::string old_base = record->pending ? record->pending->old_base : std::string();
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
        world.folders_dir = layout.state + "/folders";
        world.fuse_bin = "";
        // No folder has a mount in the fixture, so the pass starts none; a
        // reap is never asked for (hours 0).
        auto ticked = ws::folder_tick_one(world, "f", 0, 0);
        if (!ticked) {
            std::cerr << "tick: " << ticked.error().to_string() << "\n";
            return 1;
        }
        return finish_a_killed_restore(layout);
    }
    std::cerr << "restore_child: unknown command " << command << "\n";
    return 2;
}

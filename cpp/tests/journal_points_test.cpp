// SPDX-License-Identifier: GPL-2.0-or-later
//
// Option A scanner (CPPD-CRASH 1.2): every WS_KILL_POINT("literal") and every
// die_store("literal") in cpp/**/*.cpp is a point of the exported table. A
// store-channel literal must be the point of a row whose env column is the
// STORE variable, so a typo or a stale die_store call fails this test. The
// site column is not parsed out of the signature; the row states it, and a
// reviewer greps the function. A linker section (option B) would not fail
// this test when a new literal is added and forgotten in the table.

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include "core/journal_points.hpp"
#include "support.hpp"

#ifndef WS_CPP_DIR
#error "WS_CPP_DIR: the cpp/ source directory"
#endif

namespace {

// A hook is CALL("literal") outside a comment. Comments are skipped so a
// sentence that names the call form is not a hook; string arguments of the
// call itself are not skipped, or the literal would be gone before the match.
// CALL is WS_KILL_POINT (KILL_AT) or die_store (STORE_KILL_AT).
std::vector<std::string> call_literals(const std::string &text, const std::string &key) {
    std::vector<std::string> out;
    for (std::size_t i = 0; i < text.size();) {
        if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            i += 2;
            while (i < text.size() && text[i] != '\n') {
                ++i;
            }
            continue;
        }
        if (text[i] == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            i += 2;
            while (i + 1 < text.size() && !(text[i] == '*' && text[i + 1] == '/')) {
                ++i;
            }
            i = std::min(i + 2, text.size());
            continue;
        }
        if (i + key.size() < text.size() && text.compare(i, key.size(), key) == 0) {
            const bool ident = i > 0 && (std::isalnum(static_cast<unsigned char>(text[i - 1])) ||
                                         text[i - 1] == '_');
            if (!ident) {
                std::size_t j = i + key.size();
                while (j < text.size() && std::isspace(static_cast<unsigned char>(text[j]))) {
                    ++j;
                }
                if (j < text.size() && text[j] == '(') {
                    ++j;
                    while (j < text.size() && std::isspace(static_cast<unsigned char>(text[j]))) {
                        ++j;
                    }
                    if (j < text.size() && text[j] == '"') {
                        ++j;
                        std::string lit;
                        while (j < text.size() && text[j] != '"') {
                            lit.push_back(text[j]);
                            ++j;
                        }
                        out.push_back(lit);
                        i = j;
                        continue;
                    }
                }
            }
        }
        ++i;
    }
    return out;
}

std::vector<std::string> cpp_files() {
    std::vector<std::string> out;
    for (const auto &entry : std::filesystem::recursive_directory_iterator(WS_CPP_DIR)) {
        if (entry.is_regular_file() && entry.path().extension() == ".cpp") {
            out.push_back(entry.path().string());
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

TEST(JournalPoints, ExportMatchesGoColumnsAndOwnsEveryLiteral) {
    const std::string tsv = ws::format_journal_points();
    ASSERT_FALSE(tsv.empty());
    ASSERT_EQ(tsv.back(), '\n');

    const std::string env = ws::journal_point_kill_env();
    const std::string store = ws::journal_point_store_kill_env();
#if defined(WS_TESTHOOKS)
    EXPECT_EQ(env, "BUILD_SNAPSHOTTER_TEST_KILL_AT");
    EXPECT_EQ(store, "BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT");
#else
    EXPECT_EQ(env, "none-in-release");
    EXPECT_EQ(store, "none-in-release");
#endif

    // Subsequence of journalPoints(), in that function's order.
    // storeKillPoint rows carry STORE_KILL_AT; killPoint rows carry KILL_AT.
    const std::string want =
        "store-boot\tboot-reset\t" + store + "\tstore_loss.cpp:ws::reset_boot\n"
        "store-boot\tboot-id\t" + store + "\tstore_loss.cpp:ws::reset_boot\n"
        "store-adoption\tadopt-marked\t" + store + "\tstore_loss.cpp:ws::recover_store\n"
        "store-adoption\tadopted-id\t" + store + "\tstore_loss.cpp:ws::recover_store\n"
        "store-adoption\tadopt-recorded\t" + store + "\tcommands.cpp:ws::commands::check_adoption\n"
        "store-recovery\trecord\t" + store + "\tstore_loss.cpp:ws::recover_store\n"
        "store-recovery\treset\t" + store + "\tstore_loss.cpp:ws::recover_store\n"
        "store-recovery\tquota\t" + store + "\tstore_loss.cpp:ws::recover_store\n"
        "store-recovery\tid\t" + store + "\tstore_loss.cpp:ws::recover_store\n"
        "restore\trestore-started\t" + store + "\tcommands.cpp:ws::commands::run_check_runtimes\n"
        "daemon-purge\tstoreid-pending\t" + env + "\tstore_loss.cpp:ws::write_store_id\n"
        "daemon-purge\tstoreid-store\t" + env + "\tstore_loss.cpp:ws::write_store_id\n"
        "daemon-purge\tpurge-journaled\t" + env + "\tproject.cpp:ws::project_down\n"
        "daemon-purge\tpurge-removing\t" + env + "\tproject.cpp:ws::run_purge\n"
        "daemon-purge\tatomic-temp\t" + env + "\tatomic_write.cpp:ws::atomic_write\n"
        "daemon-project\tup-journaled\t" + env + "\tproject.cpp:ws::project_up\n"
        "daemon-project\tup-canonical\t" + env + "\tproject.cpp:ws::project_up\n"
        "daemon-project\tup-state-saved\t" + env + "\tproject.cpp:ws::project_up\n"
        "daemon-project\tcanonical-staged\t" + env + "\tgit_source.cpp:ws::create_git_source_repository\n"
        "daemon-project\tdown-state-saved\t" + env + "\tproject.cpp:ws::project_down\n"
        "daemon-project\tdown-released-one\t" + env + "\tproject.cpp:ws::release_project_snapshots\n"
        "daemon-up-existing\tup-seeded\t" + env + "\tproject.cpp:ws::project_up\n"
        "daemon-store\tsweep-removed\t" + env + "\tgc_sweep.cpp:ws::gc_sweep\n"
        "daemon-store\tprune-lease-removed\t" + env + "\tgc_sweep.cpp:ws::prune_leases\n"
        "daemon-store\tremove-snapshot-removed\t" + env + "\tgc_sweep.cpp:ws::gc_safe_remove\n"
        "daemon-store\tatomic-temp:<base>\t" + env + "\tatomic_write.cpp:ws::atomic_write\n"
        "daemon-pins\tmodules-ref-created\t" + env + "\tmodules.cpp:ws::receive_modules\n"
        "daemon-rejection\tlog-rotating\t" + env + "\taudit.cpp:ws::open_rotating_path\n"
        "folder-rechain\tfolder-journaled\t" + env + "\tfolder_rechain.cpp:ws::folder_rechain\n"
        "folder-rechain\tfolder-view\t" + env + "\tfolder_rechain.cpp:ws::folder_rechain\n"
        "folder-rechain\tfolder-stopped\t" + env + "\tfolder_rechain.cpp:ws::folder_rechain\n"
        "folder-rechain\tfolder-planned\t" + env + "\tfolder_rechain.cpp:ws::run_rechain folder_restore.cpp:ws::run_restore\n"
        "folder-rechain\tfolder-applying\t" + env + "\tfolder_rechain.cpp:rechain_apply folder_restore.cpp:apply_restore\n"
        "folder-rechain\tfolder-written\t" + env + "\tfolder_rechain.cpp:rechain_apply folder_restore.cpp:apply_restore\n"
        "folder-rechain\tfolder-applied\t" + env + "\tfolder_rechain.cpp:rechain_apply folder_restore.cpp:apply_restore\n"
        "folder-rechain\tfolder-recorded\t" + env + "\tfolder_rechain.cpp:finish_rechain\n"
        "folder-rechain\tfolder-old-view-removed\t" + env + "\tfolder_rechain.cpp:finish_rechain\n"
        "folder-create\tfolder-create-journaled\t" + env + "\tfolder_lifecycle.cpp:ws::folder_create\n"
        "folder-create\tfolder-create-view\t" + env + "\tfolder_lifecycle.cpp:ws::folder_create\n"
        "folder-create\tfolder-create-repo\t" + env + "\tfolder_repo.cpp:ws::build_folder_repo\n"
        "folder-create\tfolder-create-prepared\t" + env + "\tfolder_lifecycle.cpp:ws::folder_create\n"
        "folder-create\tfolder-create-mounted\t" + env + "\tfolder_lifecycle.cpp:ws::folder_create\n"
        "folder-remove\tfolder-remove-journaled\t" + env + "\tfolder_shadow.cpp:ws::remove_folder\n"
        "folder-remove\tfolder-remove-store-removed\t" + env + "\tfolder_shadow.cpp:ws::remove_folder\n"
        "folder-remove\tfolder-remove-job-store\t" + env + "\tfolder_lifecycle.cpp:ws::folder_remove_job\n"
        "folder-remove\tfolder-remove-record-removed\t" + env + "\tfolder_shadow.cpp:ws::remove_folder\n"
        "folder-restore\tfolder-restore-journaled\t" + env + "\tfolder_shadow.cpp:ws::restore_lost\n"
        "folder-restore\tfolder-restore-view\t" + env + "\tfolder_shadow.cpp:ws::restore_lost\n"
        "folder-restore\tfolder-restore-recorded\t" + env + "\tfolder_shadow.cpp:ws::restore_lost\n"
        "overlay-up\toverlay-record\t" + env + "\toverlay_base.cpp:ws::overlay_up\n"
        "overlay-up\toverlay-tar\t" + env + "\toverlay_base.cpp:ws::overlay_up\n"
        "overlay-up\toverlay-seeded\t" + env + "\toverlay_base.cpp:ws::overlay_up\n"
        "overlay-up\toverlay-version\t" + env + "\toverlay_base.cpp:ws::overlay_up\n";
    EXPECT_EQ(tsv, want);

    struct Exported {
        std::string point;
        std::string env;
    };
    std::vector<std::string> points;
    std::vector<Exported> exported;
    std::stringstream lines(tsv);
    std::string line;
    while (std::getline(lines, line)) {
        std::vector<std::string> fields;
        std::size_t i = 0;
        while (i <= line.size()) {
            const std::size_t tab = line.find('\t', i);
            if (tab == std::string::npos) {
                fields.push_back(line.substr(i));
                break;
            }
            fields.push_back(line.substr(i, tab - i));
            i = tab + 1;
        }
        ASSERT_EQ(fields.size(), 4u) << line;
        for (const std::string &field : fields) {
            EXPECT_FALSE(field.empty()) << line;
        }
        const bool store_family = fields[0].rfind("store-", 0) == 0 || fields[0] == "restore";
        EXPECT_EQ(fields[2], store_family ? store : env);
        points.push_back(fields[1]);
        exported.push_back(Exported{fields[1], fields[2]});
    }

    const auto on_channel = [&](const std::string &lit, const std::string &channel) {
        return std::find_if(exported.begin(), exported.end(), [&](const Exported &row) {
                   return row.point == lit && row.env == channel;
               }) != exported.end();
    };

    int literals = 0;
    int store_literals = 0;
    for (const std::string &file : cpp_files()) {
        const std::string text = ws::test::read_file(file);
        for (const std::string &lit : call_literals(text, "WS_KILL_POINT")) {
            ++literals;
            EXPECT_TRUE(on_channel(lit, env))
                << file << " has a KILL_AT point " << lit
                << " that is not exported with the KILL_AT env column";
        }
        for (const std::string &lit : call_literals(text, "die_store")) {
            ++store_literals;
            EXPECT_TRUE(on_channel(lit, store))
                << file << " has a store-channel point " << lit
                << " that is not exported with the STORE env column";
        }
    }
    EXPECT_GT(literals, 0) << "the scanner found no WS_KILL_POINT literal; it is not looking at cpp/";
    EXPECT_GT(store_literals, 0) << "the scanner found no die_store literal; a stale store point would pass";
}

} // namespace

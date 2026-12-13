// SPDX-License-Identifier: GPL-2.0-or-later
//
// Store-loss and boot-reset against the Go goldens (tests/formats, README
// normalization) and against a real SIGKILL at each exported point of this
// slice. The child is an exec of this binary, so the hook reads the
// environment execve installed.

#include <sys/stat.h>

#include <regex>
#include <string>

#include "core/json_go.hpp"
#include "core/killpoint.hpp"
#include "core/store_loss.hpp"
#include "support.hpp"

#ifndef WS_FORMATS_DIR
#error "WS_FORMATS_DIR: tests/formats of this source tree"
#endif
#ifndef WS_SELF
#error "WS_SELF: this test binary"
#endif
#ifndef WS_SAMPLES
#error "WS_SAMPLES: the sample binary of this configuration"
#endif

namespace {

std::string golden_body(const std::string &name) {
    const std::string path = std::string(WS_FORMATS_DIR) + "/" + name + ".golden";
    const std::string raw = ws::test::read_file(path);
    EXPECT_FALSE(raw.empty()) << "missing golden " << path;
    EXPECT_TRUE(raw.starts_with("# golden ")) << path;
    std::string_view rest = raw;
    while (rest.starts_with('#')) {
        const std::size_t nl = rest.find('\n');
        if (nl == std::string_view::npos) {
            return {};
        }
        rest.remove_prefix(nl + 1);
    }
    return std::string(rest);
}

// applyVolatileText rules the README names for these six goldens.
std::string normalize(const std::string &bytes, const std::string &rule) {
    if (rule == "random-line") {
        static const std::regex re("^[0-9a-f]{32}\n$");
        if (std::regex_match(bytes, re)) {
            return "<volatile:random>\n";
        }
    }
    if (rule == "boot-id") {
        if (!bytes.empty() && bytes.back() == '\n' && bytes.find('\n') == bytes.size() - 1 &&
            bytes != "<volatile:boot_id>\n") {
            return "<volatile:boot_id>\n";
        }
    }
    if (rule == "adopt-mark") {
        static const std::regex re("^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z [0-9a-f]{32}\n$");
        if (std::regex_match(bytes, re)) {
            return "<volatile:clock> <volatile:random>\n";
        }
    }
    return bytes;
}

void expect_golden(const std::string &name, const std::string &bytes, const std::string &rule) {
    EXPECT_EQ(normalize(bytes, rule), golden_body(name)) << name;
}

ws::Layout layout_of(const std::string &root) {
    ws::Layout layout;
    layout.root = root + "/root";
    layout.state = root + "/state";
    layout.projects = root + "/projects";
    return layout;
}

void make_layout(const ws::Layout &layout) {
    ASSERT_EQ(::mkdir(layout.root.c_str(), 0700), 0) << layout.root;
    ASSERT_EQ(::mkdir(layout.state.c_str(), 0700), 0) << layout.state;
    ASSERT_EQ(::mkdir(layout.projects.c_str(), 0700), 0) << layout.projects;
}

void write_text(const std::string &path, const std::string &bytes) {
    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out) << path;
    out << bytes;
}

std::string loss_text_of(const ws::Layout &layout) { return ws::test::read_file(ws::loss_journal_path(layout)); }

#if defined(WS_TESTHOOKS)

const char *kIdA = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
const char *kIdB = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
const char *kBootOld = "boot-old";
const char *kBootNew = "boot-new";

int run_store(const std::string &op, const ws::Layout &layout,
              const std::vector<std::pair<std::string, std::string>> &env) {
    return ws::test::Exec(WS_SELF, {"--store-loss", op, layout.root, layout.state}, env).wait();
}

void expect_ids_match(const ws::Layout &layout) {
    const std::string store = ws::test::read_file(ws::store_id_path(layout));
    const std::string recorded = ws::test::read_file(ws::recorded_id_path(layout));
    EXPECT_EQ(store, recorded);
    EXPECT_TRUE(std::regex_match(store, std::regex("^[0-9a-f]{32}\n$"))) << store;
    EXPECT_TRUE(ws::test::read_file(ws::pending_id_path(layout)).empty());
}

#endif

} // namespace

TEST(StoreLoss, Rfc3339MatchesGo) {
    EXPECT_EQ(ws::utc_rfc3339(1796724000), "2026-12-08T10:00:00Z");
    EXPECT_EQ(ws::utc_rfc3339(0), "1970-01-01T00:00:00Z");
}

TEST(StoreLoss, WritersMatchGoGoldens) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);

    ASSERT_TRUE(ws::write_store_id(layout));
    const std::string store = ws::test::read_file(ws::store_id_path(layout));
    const std::string recorded = ws::test::read_file(ws::recorded_id_path(layout));
    EXPECT_EQ(store, recorded);
    EXPECT_TRUE(ws::test::read_file(ws::pending_id_path(layout)).empty());
    expect_golden("store-id", store, "random-line");
    expect_golden("store-id-recorded", recorded, "random-line");

    ws::LossRecord first;
    first.time = "2026-12-08T10:00:00Z";
    first.cause = std::string(ws::kLossMismatch);
    first.recorded_id = std::string(32, '1');
    first.store_id = std::string(32, '2');
    first.projects = {"demo", "other"};
    ws::LossRecord second;
    second.time = "2026-12-08T09:00:00Z";
    second.cause = std::string(ws::kLossAdopted);
    second.store_id = std::string(32, '3');
    second.projects = {};
    second.adoption = "adopt-1";
    ASSERT_TRUE(ws::append_loss(layout, first));
    ASSERT_TRUE(ws::append_loss(layout, second));
    expect_golden("store-losses", loss_text_of(layout), "");
}

TEST(StoreLoss, BootIdGolden) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
#if defined(WS_TESTHOOKS)
    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", "11111111-1111-1111-1111-111111111111", 1), 0);
#endif
    ASSERT_TRUE(ws::reset_boot(layout));
    const std::string boot = ws::test::read_file(ws::boot_id_path(layout));
#if defined(WS_TESTHOOKS)
    EXPECT_EQ(boot, "11111111-1111-1111-1111-111111111111\n");
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
#else
    const std::string proc = ws::test::read_file("/proc/sys/kernel/random/boot_id");
    std::string trimmed = proc;
    while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r')) {
        trimmed.pop_back();
    }
    EXPECT_EQ(boot, trimmed + "\n") << "release reset_boot ignored the proc boot id";
#endif
    expect_golden("boot-id", boot, "boot-id");
}

#if defined(WS_TESTHOOKS)

TEST(StoreLoss, PendingGoldenIsTheKilledFirstWrite) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    const int status = run_store("write-id", layout, {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "storeid-pending"}});
    EXPECT_EQ(status, -SIGKILL);
    const std::string pending = ws::test::read_file(ws::pending_id_path(layout));
    expect_golden("store-id-pending", pending, "random-line");
    EXPECT_TRUE(ws::test::read_file(ws::store_id_path(layout)).empty());
    EXPECT_TRUE(ws::test::read_file(ws::recorded_id_path(layout)).empty());
}

TEST(StoreLoss, AdoptMarkGolden) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", "adopt-boot", 1), 0);
    ASSERT_TRUE(ws::recover_store(layout));
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
    expect_golden("adopt-pending", ws::test::read_file(ws::adopt_pending_path(layout)), "adopt-mark");
    expect_ids_match(layout);
}

TEST(StoreLoss, HookChannelsStaySeparate) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::boot_id_path(layout), std::string(kBootOld) + "\n");
    // KILL_AT does not fire a storeKillPoint, and STORE_KILL_AT does not fire
    // killPoint. A swapped channel would SIGKILL this child.
    EXPECT_EQ(run_store("reset-boot", layout,
                        {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "boot-reset"},
                         {"BUILD_SNAPSHOTTER_TEST_BOOT_ID", kBootNew}}),
              0);
    EXPECT_EQ(run_store("write-id", layout, {{"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "storeid-pending"}}), 0);
}

TEST(StoreLoss, KillAtBootResetThenRerunClearsAndKeepsStoreId) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::store_id_path(layout), std::string(kIdA) + "\n");
    write_text(ws::recorded_id_path(layout), std::string(kIdA) + "\n");
    write_text(ws::boot_id_path(layout), std::string(kBootOld) + "\n");
    write_text(layout.state + "/admissions", "7\n");
    ASSERT_EQ(::mkdir((layout.state + "/leases").c_str(), 0700), 0);
    ASSERT_EQ(::mkdir((layout.state + "/mnt").c_str(), 0700), 0);
    write_text(layout.state + "/leases/dead-boot-lease", "");
    ASSERT_EQ(::mkdir((layout.state + "/mnt/empty").c_str(), 0700), 0);
    ASSERT_EQ(::mkdir((layout.state + "/mnt/busy").c_str(), 0700), 0);
    write_text(layout.state + "/mnt/busy/held", "x");

    const auto env = std::vector<std::pair<std::string, std::string>>{
        {"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "boot-reset"},
        {"BUILD_SNAPSHOTTER_TEST_BOOT_ID", kBootNew},
    };
    EXPECT_EQ(run_store("recover", layout, env), -SIGKILL);
    EXPECT_EQ(ws::test::read_file(ws::boot_id_path(layout)), std::string(kBootOld) + "\n");
    EXPECT_TRUE(ws::test::read_file(layout.state + "/admissions").empty());
    EXPECT_TRUE(ws::test::read_file(layout.state + "/leases/dead-boot-lease").empty());
    EXPECT_FALSE(std::filesystem::exists(layout.state + "/mnt/empty"));
    EXPECT_TRUE(std::filesystem::exists(layout.state + "/mnt/busy/held"));
    EXPECT_EQ(ws::test::read_file(ws::store_id_path(layout)), std::string(kIdA) + "\n");

    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", kBootNew, 1), 0);
    ASSERT_TRUE(ws::recover_store(layout));
    EXPECT_EQ(ws::test::read_file(ws::boot_id_path(layout)), std::string(kBootNew) + "\n");
    EXPECT_EQ(ws::test::read_file(ws::store_id_path(layout)), std::string(kIdA) + "\n");
    EXPECT_EQ(ws::test::read_file(ws::recorded_id_path(layout)), std::string(kIdA) + "\n");
    EXPECT_TRUE(loss_text_of(layout).empty());
    EXPECT_TRUE(std::filesystem::exists(layout.state + "/mnt/busy/held"));
    ASSERT_TRUE(ws::recover_store(layout)) << "second pass must be a no-op while the boot id is unchanged";
    EXPECT_EQ(ws::test::read_file(ws::boot_id_path(layout)), std::string(kBootNew) + "\n");
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
}

TEST(StoreLoss, KillAtBootIdAlreadyWroteTheNewId) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::store_id_path(layout), std::string(kIdA) + "\n");
    write_text(ws::recorded_id_path(layout), std::string(kIdA) + "\n");
    write_text(ws::boot_id_path(layout), std::string(kBootOld) + "\n");
    write_text(layout.state + "/admissions", "7\n");
    EXPECT_EQ(run_store("recover", layout,
                        {{"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "boot-id"},
                         {"BUILD_SNAPSHOTTER_TEST_BOOT_ID", kBootNew}}),
              -SIGKILL);
    EXPECT_EQ(ws::test::read_file(ws::boot_id_path(layout)), std::string(kBootNew) + "\n");
    EXPECT_TRUE(ws::test::read_file(layout.state + "/admissions").empty());
    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", kBootNew, 1), 0);
    ASSERT_TRUE(ws::recover_store(layout));
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
    EXPECT_EQ(ws::test::read_file(ws::boot_id_path(layout)), std::string(kBootNew) + "\n");
    EXPECT_EQ(ws::test::read_file(ws::store_id_path(layout)), std::string(kIdA) + "\n");
}

TEST(StoreLoss, FirstBootKeepsALease) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    ASSERT_EQ(::mkdir((layout.state + "/leases").c_str(), 0700), 0);
    write_text(layout.state + "/leases/live-lease", "held");
    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", "first-start-boot", 1), 0);
    ASSERT_TRUE(ws::reset_boot(layout));
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
    EXPECT_EQ(ws::test::read_file(layout.state + "/leases/live-lease"), "held");
    EXPECT_EQ(ws::test::read_file(ws::boot_id_path(layout)), "first-start-boot\n");
}

TEST(StoreLoss, KillAtAdoptMarkedThenRerunAdoptsWithoutALoss) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::boot_id_path(layout), std::string("same-boot") + "\n");
    EXPECT_EQ(run_store("recover", layout,
                        {{"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "adopt-marked"},
                         {"BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot"}}),
              -SIGKILL);
    const std::string mark = ws::test::read_file(ws::adopt_pending_path(layout));
    EXPECT_FALSE(mark.empty());
    EXPECT_TRUE(ws::test::read_file(ws::store_id_path(layout)).empty());
    EXPECT_TRUE(loss_text_of(layout).empty());

    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot", 1), 0);
    ASSERT_TRUE(ws::recover_store(layout));
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
    expect_ids_match(layout);
    EXPECT_TRUE(loss_text_of(layout).empty());
    const std::string mark_after = ws::test::read_file(ws::adopt_pending_path(layout));
    EXPECT_FALSE(mark_after.empty());
    EXPECT_NE(mark_after, mark) << "a rerun discards the killed mark and writes a new one";
}

TEST(StoreLoss, KillAtAdoptedIdKeepsTheWrittenId) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::boot_id_path(layout), std::string("same-boot") + "\n");
    EXPECT_EQ(run_store("recover", layout,
                        {{"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "adopted-id"},
                         {"BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot"}}),
              -SIGKILL);
    const std::string store = ws::test::read_file(ws::store_id_path(layout));
    EXPECT_EQ(store, ws::test::read_file(ws::recorded_id_path(layout)));
    EXPECT_FALSE(ws::test::read_file(ws::adopt_pending_path(layout)).empty());
    EXPECT_TRUE(loss_text_of(layout).empty());

    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot", 1), 0);
    ASSERT_TRUE(ws::recover_store(layout));
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
    EXPECT_EQ(ws::test::read_file(ws::store_id_path(layout)), store);
    EXPECT_EQ(ws::test::read_file(ws::recorded_id_path(layout)), store);
    EXPECT_TRUE(loss_text_of(layout).empty());
}

TEST(StoreLoss, StaleAdoptionMarkIsDiscardedAtTheNextLoss) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::boot_id_path(layout), std::string("same-boot") + "\n");
    EXPECT_EQ(run_store("recover", layout,
                        {{"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "adopted-id"},
                         {"BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot"}}),
              -SIGKILL);
    ASSERT_EQ(::unlink(ws::store_id_path(layout).c_str()), 0);
    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot", 1), 0);
    ASSERT_TRUE(ws::recover_store(layout));
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
    EXPECT_TRUE(ws::test::read_file(ws::adopt_pending_path(layout)).empty());
    auto losses = ws::read_losses(layout);
    ASSERT_TRUE(losses);
    ASSERT_EQ(losses->size(), 1u);
    EXPECT_EQ(losses->front().cause, ws::kLossMismatch);
    expect_ids_match(layout);
}

TEST(StoreLoss, KillAtRecordThenRerunWritesNoSecondLoss) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::boot_id_path(layout), std::string("same-boot") + "\n");
    write_text(ws::recorded_id_path(layout), std::string(kIdA) + "\n");
    write_text(ws::store_id_path(layout), std::string(kIdB) + "\n");
    write_text(layout.state + "/head", "tip\n");
    EXPECT_EQ(run_store("recover", layout,
                        {{"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "record"},
                         {"BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot"}}),
              -SIGKILL);
    const std::string journal = loss_text_of(layout);
    EXPECT_EQ(ws::test::read_file(layout.state + "/head"), "tip\n");
    EXPECT_EQ(ws::test::read_file(ws::recorded_id_path(layout)), std::string(kIdA) + "\n");
    auto killed = ws::read_losses(layout);
    ASSERT_TRUE(killed);
    ASSERT_EQ(killed->size(), 1u);
    EXPECT_EQ(killed->front().recorded_id, kIdA);
    EXPECT_EQ(killed->front().store_id, kIdB);
    EXPECT_TRUE(killed->front().projects.empty());

    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot", 1), 0);
    ASSERT_TRUE(ws::recover_store(layout));
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
    EXPECT_EQ(loss_text_of(layout), journal) << "a rerun appended a second record";
    EXPECT_FALSE(std::filesystem::exists(layout.state + "/head"));
    expect_ids_match(layout);
    EXPECT_NE(ws::test::read_file(ws::store_id_path(layout)), std::string(kIdA) + "\n");
    EXPECT_NE(ws::test::read_file(ws::store_id_path(layout)), std::string(kIdB) + "\n");
}

TEST(StoreLoss, KillAtResetThenRerunWritesNoSecondLoss) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::boot_id_path(layout), std::string("same-boot") + "\n");
    write_text(ws::recorded_id_path(layout), std::string(kIdA) + "\n");
    write_text(ws::store_id_path(layout), std::string(kIdB) + "\n");
    write_text(layout.state + "/head", "tip\n");
    EXPECT_EQ(run_store("recover", layout,
                        {{"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "reset"},
                         {"BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot"}}),
              -SIGKILL);
    const std::string journal = loss_text_of(layout);
    EXPECT_FALSE(std::filesystem::exists(layout.state + "/head"))
        << "reset is after the head removal, unlike record";
    EXPECT_EQ(ws::test::read_file(ws::recorded_id_path(layout)), std::string(kIdA) + "\n");
    EXPECT_EQ(ws::test::read_file(ws::store_id_path(layout)), std::string(kIdB) + "\n")
        << "reset is before write_store_id, unlike id";
    EXPECT_TRUE(ws::test::read_file(ws::pending_id_path(layout)).empty());

    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot", 1), 0);
    ASSERT_TRUE(ws::recover_store(layout));
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
    EXPECT_EQ(loss_text_of(layout), journal) << "a rerun appended a second record";
    EXPECT_FALSE(std::filesystem::exists(layout.state + "/head"));
    expect_ids_match(layout);
    EXPECT_NE(ws::test::read_file(ws::store_id_path(layout)), std::string(kIdA) + "\n");
    EXPECT_NE(ws::test::read_file(ws::store_id_path(layout)), std::string(kIdB) + "\n");
    auto losses = ws::read_losses(layout);
    ASSERT_TRUE(losses);
    EXPECT_EQ(losses->size(), 1u);
}

TEST(StoreLoss, KillAtIdKeepsTheWrittenId) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::boot_id_path(layout), std::string("same-boot") + "\n");
    write_text(ws::recorded_id_path(layout), std::string(kIdA) + "\n");
    write_text(ws::store_id_path(layout), std::string(kIdB) + "\n");
    write_text(layout.state + "/head", "tip\n");
    EXPECT_EQ(run_store("recover", layout,
                        {{"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "id"},
                         {"BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot"}}),
              -SIGKILL);
    const std::string journal = loss_text_of(layout);
    const std::string written = ws::test::read_file(ws::store_id_path(layout));
    EXPECT_FALSE(std::filesystem::exists(layout.state + "/head"));
    EXPECT_EQ(written, ws::test::read_file(ws::recorded_id_path(layout)));
    EXPECT_TRUE(std::regex_match(written, std::regex("^[0-9a-f]{32}\n$"))) << written;
    EXPECT_NE(written, std::string(kIdA) + "\n");
    EXPECT_NE(written, std::string(kIdB) + "\n");
    EXPECT_TRUE(ws::test::read_file(ws::pending_id_path(layout)).empty());
    auto killed = ws::read_losses(layout);
    ASSERT_TRUE(killed);
    ASSERT_EQ(killed->size(), 1u);
    EXPECT_EQ(killed->front().recorded_id, kIdA);
    EXPECT_EQ(killed->front().store_id, kIdB);

    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot", 1), 0);
    ASSERT_TRUE(ws::recover_store(layout));
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
    EXPECT_EQ(loss_text_of(layout), journal) << "a finished id write was taken for a second loss";
    EXPECT_EQ(ws::test::read_file(ws::store_id_path(layout)), written);
    EXPECT_EQ(ws::test::read_file(ws::recorded_id_path(layout)), written);
    EXPECT_TRUE(ws::test::read_file(ws::pending_id_path(layout)).empty());
}

TEST(StoreLoss, KillAtQuotaThenRerunWritesNoSecondLoss) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::boot_id_path(layout), std::string("same-boot") + "\n");
    write_text(ws::recorded_id_path(layout), std::string(kIdA) + "\n");
    write_text(ws::store_id_path(layout), std::string(kIdB) + "\n");
    write_text(layout.state + "/head", "tip\n");
    EXPECT_EQ(run_store("recover", layout,
                        {{"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "quota"},
                         {"BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot"}}),
              -SIGKILL);
    const std::string journal = loss_text_of(layout);
    EXPECT_FALSE(std::filesystem::exists(layout.state + "/head"));
    EXPECT_EQ(ws::test::read_file(ws::recorded_id_path(layout)), std::string(kIdA) + "\n");
    EXPECT_EQ(ws::test::read_file(ws::store_id_path(layout)), std::string(kIdB) + "\n");

    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot", 1), 0);
    ASSERT_TRUE(ws::recover_store(layout));
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
    EXPECT_EQ(loss_text_of(layout), journal);
    expect_ids_match(layout);
    auto losses = ws::read_losses(layout);
    ASSERT_TRUE(losses);
    EXPECT_EQ(losses->size(), 1u);
}

TEST(StoreLoss, KillAtStoreIdPendingRollsBackAndKeepsAdmissions) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::boot_id_path(layout), std::string("same-boot") + "\n");
    write_text(layout.state + "/admissions", "7\n");
    EXPECT_EQ(run_store("recover", layout,
                        {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "storeid-pending"},
                         {"BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot"}}),
              -SIGKILL);
    const std::string pending = ws::test::read_file(ws::pending_id_path(layout));
    EXPECT_TRUE(std::regex_match(pending, std::regex("^[0-9a-f]{32}\n$"))) << pending;
    EXPECT_TRUE(ws::test::read_file(ws::store_id_path(layout)).empty());
    EXPECT_EQ(ws::test::read_file(layout.state + "/admissions"), "7\n");
    EXPECT_TRUE(loss_text_of(layout).empty());

    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot", 1), 0);
    ASSERT_TRUE(ws::recover_store(layout));
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
    expect_ids_match(layout);
    EXPECT_NE(ws::test::read_file(ws::store_id_path(layout)), pending);
    EXPECT_EQ(ws::test::read_file(layout.state + "/admissions"), "7\n");
    EXPECT_TRUE(loss_text_of(layout).empty());
}

TEST(StoreLoss, KillAtStoreIdStoreRollsForward) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::boot_id_path(layout), std::string("same-boot") + "\n");
    write_text(layout.state + "/admissions", "7\n");
    EXPECT_EQ(run_store("recover", layout,
                        {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "storeid-store"},
                         {"BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot"}}),
              -SIGKILL);
    const std::string store = ws::test::read_file(ws::store_id_path(layout));
    EXPECT_EQ(store, ws::test::read_file(ws::pending_id_path(layout)));
    EXPECT_TRUE(ws::test::read_file(ws::recorded_id_path(layout)).empty());
    EXPECT_EQ(ws::test::read_file(layout.state + "/admissions"), "7\n");

    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot", 1), 0);
    ASSERT_TRUE(ws::recover_store(layout));
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
    EXPECT_EQ(ws::test::read_file(ws::store_id_path(layout)), store);
    EXPECT_EQ(ws::test::read_file(ws::recorded_id_path(layout)), store);
    EXPECT_TRUE(ws::test::read_file(ws::pending_id_path(layout)).empty());
    EXPECT_EQ(ws::test::read_file(layout.state + "/admissions"), "7\n");
    EXPECT_TRUE(loss_text_of(layout).empty());
}

TEST(StoreLoss, QuotaFailureDoesNotStopRecovery) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::boot_id_path(layout), std::string("same-boot") + "\n");
    write_text(ws::recorded_id_path(layout), std::string(kIdA) + "\n");
    ASSERT_EQ(::rmdir(layout.root.c_str()), 0);
    ASSERT_EQ(::setenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID", "same-boot", 1), 0);
    ASSERT_TRUE(ws::recover_store(layout)) << "statfs failure is logged, not fatal";
    ::unsetenv("BUILD_SNAPSHOTTER_TEST_BOOT_ID");
    expect_ids_match(layout);
    auto losses = ws::read_losses(layout);
    ASSERT_TRUE(losses);
    EXPECT_EQ(losses->size(), 1u);
}

#else

TEST(StoreLoss, ReleaseIgnoresBootAndKillHooks) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    const std::string proc = ws::test::read_file("/proc/sys/kernel/random/boot_id");
    std::string trimmed = proc;
    while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r')) {
        trimmed.pop_back();
    }
    ASSERT_FALSE(trimmed.empty());
    const int status = ws::test::Exec(WS_SELF, {"--store-loss", "reset-boot", layout.root, layout.state},
                                      {{"BUILD_SNAPSHOTTER_TEST_BOOT_ID", "not-the-proc-boot"},
                                       {"BUILD_SNAPSHOTTER_TEST_STORE_KILL_AT", "boot-id"},
                                       {"BUILD_SNAPSHOTTER_TEST_KILL_AT", "boot-id"}})
                           .wait();
    EXPECT_EQ(status, 0);
    EXPECT_EQ(ws::test::read_file(ws::boot_id_path(layout)), trimmed + "\n");
    const std::vector<std::string> strings = ws::test::strings_of(WS_SAMPLES);
    const bool boot_name = std::any_of(strings.begin(), strings.end(), [](const std::string &s) {
        return s.find("BUILD_SNAPSHOTTER_TEST_BOOT_ID") != std::string::npos;
    });
    EXPECT_FALSE(boot_name) << "the release sample binary contains BUILD_SNAPSHOTTER_TEST_BOOT_ID";
}

#endif

TEST(StoreLoss, ProjectsUpOmitsDownAndBrokenJson) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(layout.projects + "/up.json",
               "{\"file\":\"project: up\\nversion: 1\\npath: /srv/up\\n\",\"down\":false}\n");
    write_text(layout.projects + "/stopped.json",
               "{\"file\":\"project: stopped\\nversion: 1\\npath: /srv/stopped\\n\",\"down\":true}\n");
    write_text(layout.projects + "/broken.json", "{not-json");
    EXPECT_EQ(ws::projects_up(layout), std::vector<std::string>{"up"});
}

TEST(StoreLoss, TornLossLineIsSkippedAndRotationKeepsOneThousand) {
    ws::test::TempDir dir;
    ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(ws::loss_journal_path(layout), "{\"time\":\n{\"time\":\"2026-12-08T10:00:00Z\",\"cause\":\"store id mismatch\",\"recorded_id\":\"aa\",\"store_id\":\"bb\",\"projects\":[]}\n");
    auto first = ws::read_losses(layout);
    ASSERT_TRUE(first);
    ASSERT_EQ(first->size(), 1u);
    EXPECT_EQ(first->front().recorded_id, "aa");

    for (int i = 0; i < ws::kLossJournalKeep; ++i) {
        ws::LossRecord rec;
        rec.time = "2026-12-08T10:00:00Z";
        rec.cause = std::string(ws::kLossMismatch);
        rec.recorded_id = std::to_string(i);
        rec.store_id = "s";
        rec.projects = {};
        ASSERT_TRUE(ws::append_loss(layout, rec)) << i;
    }
    auto kept = ws::read_losses(layout);
    ASSERT_TRUE(kept);
    ASSERT_EQ(kept->size(), static_cast<std::size_t>(ws::kLossJournalKeep));
    // 1 valid line was already there. The 1000th append (recorded_id 999) is
    // the one that rotates: it keeps the previous 999 (0..998) and appends
    // itself, so the original line and the torn line are gone.
    EXPECT_EQ(kept->front().recorded_id, "0");
    EXPECT_EQ(kept->back().recorded_id, "999");
}

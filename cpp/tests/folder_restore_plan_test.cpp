// SPDX-License-Identifier: GPL-2.0-or-later
//
// plan.json against Go's own output: restorePlan's Marshal, measured on this
// host (go1.27.1, probes 2026-12-13: internal/engine/z_probe_w4i2plan_test.go
// in this worktree, deleted after the measurement, whose output is kept at
// /home/marcusmae/scratch/overlayfs-pipeline/swarm/w4i2/probe/w4i2-plan-probe.log):
// field order as declared in folder_restore_go.go, no
// spaces, a map's keys sorted, a nil map or slice as null, no trailing
// newline (os.WriteFile writes exactly the Marshal bytes).

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "core/folder_restore_plan.hpp"
#include "support.hpp"

namespace {

// The probe's plan value: every field set, a map whose keys sort away from
// insertion order, and an entry of each status shape.
ws::RestorePlan probe_plan() {
    ws::RestorePlan p;
    p.mode = "restore";
    p.head_before = "hb";
    p.base = "bb";
    p.shadow = "sh";
    p.shadow_taken = "2026-12-08T10:00:00Z";
    p.modes = std::vector<std::pair<std::string, std::string>>{
        {"b/c", "100755"}, {"a", "100644"}, {"z\"q", "100700"}};
    p.I = "ii";
    p.i_tree = "it";
    p.W = "ww";
    p.w_tree = "wt";
    p.m_tree = "mt";
    p.head_conflicts = std::vector<std::string>{};
    p.conflicts = std::vector<std::string>{};
    p.head = "hh";
    p.t_tree = "tt";
    p.index_tree = "ix";
    p.entries = std::vector<ws::RestorePlanEntry>{
        {"d/e", "100644", "100755", "bl", "M"},
        {"g", "120000", "0", "bz", "D"},
    };
    p.gitlinks = std::vector<std::string>{};
    return p;
}

} // namespace

// Go's bytes for the same value (PROBE plan).
TEST(FolderRestorePlan, MarshalEqualsGo) {
    const char *kGo =
        "{\"mode\":\"restore\",\"head_before\":\"hb\",\"base\":\"bb\",\"shadow\":\"sh\","
        "\"shadow_taken\":\"2026-12-08T10:00:00Z\","
        "\"modes\":{\"a\":\"100644\",\"b/c\":\"100755\",\"z\\\"q\":\"100700\"},"
        "\"I\":\"ii\",\"I_tree\":\"it\",\"W\":\"ww\",\"W_tree\":\"wt\",\"M_tree\":\"mt\","
        "\"head_conflicts\":[],\"conflicts\":[],\"head\":\"hh\",\"T_tree\":\"tt\",\"index_tree\":\"ix\","
        "\"entries\":[{\"path\":\"d/e\",\"old_mode\":\"100644\",\"mode\":\"100755\",\"blob\":\"bl\",\"status\":\"M\"},"
        "{\"path\":\"g\",\"old_mode\":\"120000\",\"mode\":\"0\",\"blob\":\"bz\",\"status\":\"D\"}],"
        "\"gitlinks\":[]}";
    EXPECT_EQ(ws::marshal_restore_plan(probe_plan()), std::string(kGo));
}

// A zero restorePlan and the two shapes that differ only in nil versus empty
// (PROBE planzero, planempty, plannilmodes-emptyslices).
TEST(FolderRestorePlan, MarshalNilIsNullAndEmptyIsEmpty) {
    EXPECT_EQ(ws::marshal_restore_plan(ws::RestorePlan{}),
              "{\"mode\":\"\",\"head_before\":\"\",\"base\":\"\",\"shadow\":\"\",\"shadow_taken\":\"\","
              "\"modes\":null,\"I\":\"\",\"I_tree\":\"\",\"W\":\"\",\"W_tree\":\"\",\"M_tree\":\"\","
              "\"head_conflicts\":null,\"conflicts\":null,\"head\":\"\",\"T_tree\":\"\",\"index_tree\":\"\","
              "\"entries\":null,\"gitlinks\":null}");
    ws::RestorePlan p;
    p.modes = std::vector<std::pair<std::string, std::string>>{};
    p.head_conflicts = std::vector<std::string>{};
    p.entries = std::vector<ws::RestorePlanEntry>{};
    EXPECT_EQ(ws::marshal_restore_plan(p),
              "{\"mode\":\"\",\"head_before\":\"\",\"base\":\"\",\"shadow\":\"\",\"shadow_taken\":\"\","
              "\"modes\":{},\"I\":\"\",\"I_tree\":\"\",\"W\":\"\",\"W_tree\":\"\",\"M_tree\":\"\","
              "\"head_conflicts\":[],\"conflicts\":null,\"head\":\"\",\"T_tree\":\"\",\"index_tree\":\"\","
              "\"entries\":[],\"gitlinks\":null}");
}

// The reader: Go's marshaled bytes read back into the same value (a map's
// keys come back sorted, as Go holds them), and a rerun's own properties (a
// field the document omits is the zero value, as runRestoreGoWith's
// json.Unmarshal into a zero plan, and null is nil).
TEST(FolderRestorePlan, ReadsBackWhatItWrote) {
    ws::RestorePlan p = probe_plan();
    std::sort(p.modes->begin(), p.modes->end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    auto back = ws::unmarshal_restore_plan(ws::marshal_restore_plan(p));
    ASSERT_TRUE(back) << back.error();
    EXPECT_EQ(*back->modes, *p.modes);
    EXPECT_EQ(*back->entries, *p.entries);
    EXPECT_EQ(back->mode, p.mode);
    EXPECT_EQ(back->head_before, p.head_before);
    EXPECT_EQ(back->shadow_taken, p.shadow_taken);
    EXPECT_EQ(back->i_tree, p.i_tree);
    EXPECT_EQ(back->index_tree, p.index_tree);
    EXPECT_TRUE(back->head_conflicts.has_value());
    EXPECT_TRUE(back->gitlinks.has_value());

    auto absent = ws::unmarshal_restore_plan("{\"mode\":\"restore\"}");
    ASSERT_TRUE(absent) << absent.error();
    EXPECT_EQ(absent->mode, "restore");
    EXPECT_EQ(absent->head, "") << "a field the document omits is the zero value";
    EXPECT_FALSE(absent->gitlinks.has_value()) << "likewise the slices";
    auto nulled = ws::unmarshal_restore_plan("{\"head\":null,\"head_conflicts\":null}");
    ASSERT_TRUE(nulled);
    EXPECT_EQ(nulled->head, "");
    EXPECT_FALSE(nulled->head_conflicts.has_value());
    // A document's key order is not kept: Go holds a map's keys sorted.
    auto unsorted = ws::unmarshal_restore_plan("{\"modes\":{\"b\":\"1\",\"a\":\"2\"}}");
    ASSERT_TRUE(unsorted);
    ASSERT_EQ(unsorted->modes->size(), 2u);
    EXPECT_EQ((*unsorted->modes)[0].first, "a");
    EXPECT_EQ((*unsorted->modes)[1].first, "b");
}

// Go's UnmarshalTypeError where the type is wrong (measured with the record
// probe of the same host's Go).
TEST(FolderRestorePlan, RefusesWrongTypes) {
    auto num = ws::unmarshal_restore_plan("{\"head\":1}");
    ASSERT_FALSE(num);
    EXPECT_EQ(num.error(), "json: cannot unmarshal number into Go struct field restorePlan.head of type string");
    auto list = ws::unmarshal_restore_plan("{\"conflicts\":{}}");
    ASSERT_FALSE(list);
    EXPECT_EQ(list.error(), "json: cannot unmarshal object into Go struct field restorePlan.conflicts of type []string");
    auto elem = ws::unmarshal_restore_plan("{\"gitlinks\":[1]}");
    ASSERT_FALSE(elem);
    EXPECT_EQ(elem.error(), "json: cannot unmarshal number into restorePlan.gitlinks.0 of type string");
    auto modes = ws::unmarshal_restore_plan("{\"modes\":[]}");
    ASSERT_FALSE(modes);
    EXPECT_EQ(modes.error(),
              "json: cannot unmarshal array into Go struct field restorePlan.modes of type map[string]string");
    auto entry = ws::unmarshal_restore_plan("{\"entries\":[{\"path\":true}]}");
    ASSERT_FALSE(entry);
    EXPECT_EQ(entry.error(), "json: cannot unmarshal bool into Go struct field restorePlan.entries.0.path of type string");
    auto zero = ws::unmarshal_restore_plan("{\"entries\":[{\"path\":\"p\",\"status\":3}]}");
    ASSERT_FALSE(zero);
    EXPECT_EQ(zero.error(),
              "json: cannot unmarshal number into Go struct field restorePlan.entries.0.status of type string");
}

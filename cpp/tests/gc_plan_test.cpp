// SPDX-License-Identifier: GPL-2.0-or-later
//
// planSweep's pure planning core against internal/engine/gc.go.
//
// Ported Go cases (the pure-function fixtures of the gc tests):
// - gc_folder_view_test.go TestFolderViewIsASweepRootByName: a view a folder
//   record names is a root BY NAME with the folder in the reason, a view no
//   record names falls to the default branch ("unmanaged ..."), and the plan
//   removes neither. The fixture and its two assertions are that test's; the
//   sweep it also applies is gc.go's removal loop, which this slice does not
//   port.
// - overlay_base_test.go TestOverlayUpPinsSnapshotThroughPublication's plan
//   assertion: its store holds "ov.1.dir-1" and the plan's reason for it is
//   "lease held" until publication, "root ov.1.dir-1" after. The same fixture
//   is "held lease keeps a snapshot and its ancestors" below.
//
// Cases without a Go counterpart are built from planSweep's own branches
// (gc.go:17-207). Most expectations are the plan the real Go planSweep
// produced on the same in-memory facts (swarm slice W5B1 called planSweep
// with an in-memory Snapshotter on each fixture and pasted its output here),
// except the two RootChain cases: Go's roots list there also held the
// generation, added by projectGenerations, which this slice does not port
// (see RootChainKeptWithReasonsTheRestLeafFirst).
//
// The lease facts of the fixtures are written by hand (GcLease). One test
// produces them from the kernel instead: a real flock, taken the way a
// builder and probeLease take one, must yield the fact the fixture assumed.
// A fixture with the wrong fact would fail there, not silently pass.

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include <cstdio>

#include "core/gc_plan.hpp"
#include "core/lock.hpp"
#include "core/json_go.hpp"
#include "support.hpp"

namespace {

using ws::GcLease;
using ws::GcLeaseFact;
using ws::GcPlan;
using ws::GcWorld;
using ws::SnapInfo;
using ws::SnapKind;

const std::string kA = "p.1.git-" + std::string(40, 'a');
const std::string kB = "p.1.git-" + std::string(40, 'b');
const std::string kC = "p.1.git-" + std::string(40, 'c');
const std::string kD = "p.1.git-" + std::string(40, 'd');
const std::string kE = "p.1.git-" + std::string(40, 'e');
const std::string kF = "p.1.git-" + std::string(40, 'f');
SnapInfo rec(const std::string &name, SnapKind kind, std::string parent = "") {
    return SnapInfo{name, std::move(parent), kind, 0, 0};
}

/// A plan as text: "keep <name> <reason>" per name in order, then
/// "remove <name>". Both the Go probe and the C++ side write this.
std::string dump(const GcPlan &plan) {
    std::string out;
    for (const auto &[name, reason] : plan.keep) {
        out += "keep " + ws::json::Value::string(name).dump() + " " +
               ws::json::Value::string(reason).dump() + "\n";
    }
    for (const std::string &name : plan.order) {
        out += "remove " + ws::json::Value::string(name).dump() + "\n";
    }
    return out;
}

/// A world from a fixture: FACTS is what its probe answers, everything else
/// a free lease.
GcWorld world_of(std::map<std::string, SnapInfo> records, std::map<std::string, std::string> views,
                 std::vector<std::string> generations, std::map<std::string, GcLease> facts) {
    GcWorld world;
    world.records = std::move(records);
    world.views = std::move(views);
    world.generations = std::move(generations);
    world.probe = [facts = std::move(facts)](std::string_view key) {
        const auto it = facts.find(std::string(key));
        return it == facts.end() ? GcLeaseFact{GcLease::Free} : GcLeaseFact{it->second};
    };
    return world;
}

using Outcome = std::tuple<std::string, std::string>; // (dump of the plan, the refusal)

void expect(const GcWorld &world, std::vector<std::string> roots, bool everything,
            const Outcome &want) {
    const auto got = ws::gc_plan_sweep(world, roots, everything);
    if (std::get<1>(want).empty()) {
        ASSERT_TRUE(got.has_value()) << "refused with " << got.error() << ", Go planned";
        EXPECT_EQ(dump(*got), std::get<0>(want));
    } else {
        ASSERT_FALSE(got.has_value()) << "planned where Go refused:\n" << dump(*got);
        EXPECT_EQ(got.error(), std::get<1>(want));
    }
}

std::string keep_reason(const GcPlan &plan, const std::string &name) {
    const auto it = plan.keep.find(name);
    EXPECT_NE(it, plan.keep.end()) << "the plan does not keep " << name;
    return it == plan.keep.end() ? std::string("<absent>") : it->second;
}

/// Go: fmt.Sprintf("root %s", root).
std::string root_reason(const std::string &root) { return "root " + root; }

// ---------------------------------------------------------------------------
// gc_folder_view_test.go TestFolderViewIsASweepRootByName
// ---------------------------------------------------------------------------

// The reason a view a folder record names is kept for, by name, with the
// folder in it. Before the change the reason was "unmanaged View": the
// protection was an accident of not understanding the snapshot.
TEST(GcPlan, FolderViewIsASweepRootByName) {
    GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)},
                              {kB, rec(kB, SnapKind::Committed)},
                              {"folder-f-1", rec("folder-f-1", SnapKind::View, kA)},
                              {"nobodys-view-1", rec("nobodys-view-1", SnapKind::View, kA)}},
                             {{"folder-f-1", "f"}}, {}, {});
    const auto plan = ws::gc_plan_sweep(world, {kA}, false);
    ASSERT_TRUE(plan.has_value()) << plan.error();
    EXPECT_EQ(keep_reason(*plan, "folder-f-1"), "folder f view")
        << "the view folder-f-1 a folder record names has another reason: a sweep would keep it only by the "
           "default branch it Warns about";
    EXPECT_EQ(keep_reason(*plan, "nobodys-view-1"), "unmanaged View")
        << "a view NO record names must fall to the default branch's reason";
    for (const std::string &name : plan->order) {
        EXPECT_NE(name, "folder-f-1");
        EXPECT_NE(name, "nobodys-view-1");
    }
    EXPECT_EQ(dump(*plan), "keep \"folder-f-1\" \"folder f view\"\n"
                           "keep \"nobodys-view-1\" \"unmanaged View\"\n"
                           "keep \"" + kA + "\" \"" + root_reason(kA) + "\"\n"
                           "remove \"" + kB + "\"\n");
}

// The view protection is by name only while the store still holds the record:
// a folder record naming a view the store lost is not a root.
TEST(GcPlan, FolderViewMissingFromTheStoreIsNotARefusal) {
    GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)}}, {{"folder-f-1", "f"}}, {}, {});
    expect(world, {kA}, false, {std::string("keep \"") + kA + "\" \"" + root_reason(kA) + "\"\n", ""});
}

// ---------------------------------------------------------------------------
// overlay_base_test.go TestOverlayUpPinsSnapshotThroughPublication
// ---------------------------------------------------------------------------

// While the publication holds the caller's lease on the committed snapshot,
// the plan says "lease held"; once publication released it, the snapshot is
// "root ov.1.dir-1". "ov.1.dir-1" is not a managed name, so it is its own
// lease key.
//
// The root of the assertion is not modelled here: Go's plan call passed no
// -root either, and the protection came from the publication's lease on the
// root name (the overlay base "ov" records generation "ov.1.dir-1", so the
// baseRoots proposal makes it a root too). This port takes roots as given;
// after a release the same facts have no root, and planSweep refuses.
TEST(GcPlan, OverlayUpPinsSnapshotThroughPublication) {
    const std::string key = "ov.1.dir-1";
    GcWorld world = world_of({{key, rec(key, SnapKind::Committed)}}, {}, {}, {{key, GcLease::Held}});
    ASSERT_EQ(ws::gc_lease_key(key), key);
    // The seed's lease keeps the snapshot "lease held" and is the only root
    // of the pass: without it the same facts have none.
    auto plan = ws::gc_plan_sweep(world, {}, true);
    ASSERT_TRUE(plan.has_value()) << plan.error();
    EXPECT_EQ(keep_reason(*plan, key), "lease held");

    world.probe = [](std::string_view) { return GcLeaseFact{GcLease::Free}; };
    plan = ws::gc_plan_sweep(world, {}, false);
    EXPECT_FALSE(plan.has_value()) << "with no root and no lease the plan must be refused";
    plan = ws::gc_plan_sweep(world, {key}, false);
    ASSERT_TRUE(plan.has_value()) << plan.error();
    EXPECT_EQ(keep_reason(*plan, key), "root " + key);
}

// ---------------------------------------------------------------------------
// planSweep's branches, against Go's answers
// ---------------------------------------------------------------------------

// RootChainKeptWithReasonsTheRestLeafFirst: the roots hold the generation kC
// alone, and it resolves to its flat checkpoint (gc.go:19-24). planSweep
// protects the resolved checkpoint, "root kC", not kC itself, and stops: a
// resolvable flat-kC has no parent, so neither it nor kC, kB, kA is kept and
// all three are removed leaf first (gc.go:96-104). The Go probe recorded
// earlier kept the chain because its roots list also held kC, added by
// projectGenerations, which this slice does not port; with this roots list
// this is Go's plan.
TEST(GcPlan, RootChainKeptWithReasonsTheRestLeafFirst) {
    const std::string flat = "flat-" + kC;

    GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)},
                              {kB, rec(kB, SnapKind::Committed, kA)},
                              {kC, rec(kC, SnapKind::Committed, kB)},
                              {flat, rec(flat, SnapKind::Committed)}},
                             {}, {kC}, {});
    expect(world, {kC}, false,
           {std::string("keep \"") + flat + "\" \"" + root_reason(kC) + "\"\n"
            "remove \"" + kC + "\"\n"
            "remove \"" + kB + "\"\n"
            "remove \"" + kA + "\"\n",
            ""});
}

// The same roots, with an active build whose parent is kA. Since the plan
// keeps only the resolved checkpoint, nothing is an ancestor of anything
// kept, and the build is removed first, then kA's line leaf first. (With kC
// also a root, as Go's projectGenerations makes it, the build would be kept
// "ancestor of build-<id>"; that root source is the next slice's.)
TEST(GcPlan, AnActiveChildOfAnAncestorIsKeptAndGoesLast) {
    const std::string build = "build-" + std::string(32, '1');
    const std::string flat = "flat-" + kC;
    GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)},
                              {build, rec(build, SnapKind::Active, kA)},
                              {kB, rec(kB, SnapKind::Committed, kA)},
                              {kC, rec(kC, SnapKind::Committed, kB)},
                              {flat, rec(flat, SnapKind::Committed)}},
                             {}, {kC}, {});
    expect(world, {kC}, false,
           {std::string("keep \"") + flat + "\" \"" + root_reason(kC) + "\"\n"
            "remove \"" + build + "\"\n"
            "remove \"" + kC + "\"\n"
            "remove \"" + kB + "\"\n"
            "remove \"" + kA + "\"\n",
            ""});
}


// A held lease on a committed snapshot keeps it, "lease held", and its
// ancestors "ancestor of" it (the same case as the pin above, with the
// ancestor).
TEST(GcPlan, HeldLeaseKeepsASnapshotAndItsAncestors) {
    GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)},
                              {kD, rec(kD, SnapKind::Committed, kA)},
                              {kE, rec(kE, SnapKind::Committed, kD)}},
                             {}, {}, {{kE, GcLease::Held}});
    expect(world, {kA}, false,
           {std::string("keep \"") + kA + "\" \"" + root_reason(kA) + "\"\n"
            "keep \"" + kD + "\" \"ancestor of " + kE + "\"\n"
            "keep \"" + kE + "\" \"lease held\"\n",
            ""});
}

// gc.go:144-157: a checkpoint (flat-<base>) is the same generation as <base>,
// so a pin on <base> keeps it, "lease held", though its own lease is free.
TEST(GcPlan, APinOnTheNameKeepsItsFlatCheckpoint) {
    GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)},
                              {kF, rec(kF, SnapKind::Committed)},
                              {"flat-" + kF, rec("flat-" + kF, SnapKind::Committed)}},
                             {}, {}, {{kF, GcLease::Held}});
    expect(world, {kA}, false,
           {std::string("keep \"flat-") + kF + "\" \"lease held\"\n"
            "keep \"" + kA + "\" \"" + root_reason(kA) + "\"\n"
            "keep \"" + kF + "\" \"lease held\"\n",
            ""});
}

// A managed transient (^(build|ckpt|arch|rest)-[0-9a-f]{32}, anchored at the
// start, lowercase hex only) is eligible even non-committed; anything else
// non-committed is "unmanaged <Kind>". build-<32 A's> is not managed.
TEST(GcPlan, ManagedTransientsAreEligibleAnUnmanagedActiveIsKept) {
    const std::string b = "build-" + std::string(32, '2');
    const std::string ck = "ckpt-" + std::string(32, '3') + "-view";
    const std::string ar = "arch-" + std::string(32, '4') + "-view";
    const std::string re = "rest-" + std::string(32, '5') + "-root";
    const std::string upper = "build-" + std::string(32, 'A');
    GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)},
                              {b, rec(b, SnapKind::Active, kA)},
                              {ck, rec(ck, SnapKind::View)},
                              {ar, rec(ar, SnapKind::View)},
                              {re, rec(re, SnapKind::View)},
                              {upper, rec(upper, SnapKind::Active)},
                              {"loose-active", rec("loose-active", SnapKind::Active)}},
                             {}, {}, {});
    expect(world, {kA}, false,
           {std::string("keep \"build-AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\" \"unmanaged Active\"\n"
                        "keep \"loose-active\" \"unmanaged Active\"\n"
                        "keep \"") + kA + "\" \"" + root_reason(kA) + "\"\n"
            "remove \"arch-44444444444444444444444444444444-view\"\n"
            "remove \"build-22222222222222222222222222222222\"\n"
            "remove \"ckpt-33333333333333333333333333333333-view\"\n"
            "remove \"rest-55555555555555555555555555555555-root\"\n",
            ""});
}

// ops.go:278-288: a managed transient carries its owner's lease, so a held
// lease on ckpt-<id> keeps ckpt-<id>-view; the match is anchored, so
// x-build-<id> is not managed and stays "unmanaged Active". Both facts were
// measured against Go's leaseKey/planSweep by the W5B1 review (go1.27.1).
TEST(GcPlan, ATransientCarriesItsOwnersLeaseAndTheMatchIsAnchored) {
    const std::string owner = "ckpt-" + std::string(32, '7');
    const std::string view = owner + "-view";
    const std::string prefixed = "x-build-" + std::string(32, '2');
    GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)},
                              {view, rec(view, SnapKind::View)},
                              {prefixed, rec(prefixed, SnapKind::Active)}},
                             {}, {}, {{owner, GcLease::Held}});
    expect(world, {kA}, false,
           {std::string("keep \"") + view + "\" \"lease held\"\n"
            "keep \"" + kA + "\" \"" + root_reason(kA) + "\"\n"
            "keep \"" + prefixed + "\" \"unmanaged Active\"\n",
            ""});
}

// gc.go:78-80: with no root at all, the plan refuses unless everything.
TEST(GcPlan, NoRootRefusesUnlessEverything) {
    const GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)}}, {}, {}, {});
    expect(world, {}, false,
           {"", "sweep has no roots (no head, no config protect, no project generation, no arguments); refusing to "
                "reclaim every unleased snapshot without -everything"});
}

TEST(GcPlan, EverythingWithNoRootMakesEveryUnleasedNameEligible) {
    const GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)}}, {}, {}, {});
    expect(world, {}, true, {"remove \"" + kA + "\"\n", ""});
}

// gc.go:96-104: a root that is not committed refuses the plan (fail closed).
TEST(GcPlan, ARootThatIsNotCommittedRefuses) {
    const GcWorld world = world_of({{"loose-active", rec("loose-active", SnapKind::Active)}}, {}, {}, {});
    expect(world, {"loose-active"}, false,
           {"", "protected root \"loose-active\" is not committed or missing; refusing deletion"});
}

TEST(GcPlan, ARootTheStoreDoesNotHaveRefuses) {
    const GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)}}, {}, {}, {});
    expect(world, {"absent"}, false,
           {"", "protected root \"absent\" is not committed or missing; refusing deletion"});
}

// gc.go:19-24: a committed parentless flat-<name> supersedes <name>, so a root
// with no record of its own is protected under its checkpoint's name. The
// ancestor chain of the root is not walked (resolveRoot returns the
// checkpoint, and the checkpoint has no parent): kB stays eligible.
TEST(GcPlan, ARootsFlatCheckpointStandsInForIt) {
    const GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)},
                                    {kB, rec(kB, SnapKind::Committed, kA)},
                                    {"flat-" + kF, rec("flat-" + kF, SnapKind::Committed)}},
                                   {}, {}, {});
    expect(world, {kF}, false,
           {std::string("keep \"flat-") + kF + "\" \"" + root_reason(kF) + "\"\n"
            "remove \"" + kB + "\"\n"
            "remove \"" + kA + "\"\n",
            ""});
}

// A flat-<name> whose record has a parent does not supersede: resolveRoot
// wants a parentless checkpoint.
TEST(GcPlan, AFlatWithAParentDoesNotSupersede) {
    EXPECT_EQ(ws::gc_resolve_root({{kF, rec(kF, SnapKind::Committed)},
                                   {"flat-" + kF, rec("flat-" + kF, SnapKind::Committed, kA)},
                                   {kA, rec(kA, SnapKind::Committed)}},
                                  kF),
              kF);
    EXPECT_EQ(ws::gc_resolve_root({{kF, rec(kF, SnapKind::Committed)},
                                   {"flat-" + kF, rec("flat-" + kF, SnapKind::Active)}},
                                  kF),
              kF);
    EXPECT_EQ(ws::gc_resolve_root({{kF, rec(kF, SnapKind::Committed)},
                                   {"flat-" + kF, rec("flat-" + kF, SnapKind::Committed)}},
                                  kF),
              "flat-" + kF);
}

// gc.go:176-205: a record whose parent the store does not have refuses; a
// parent cycle cannot be ordered and refuses.
TEST(GcPlan, AMissingParentRefuses) {
    const GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)},
                                    {kC, rec(kC, SnapKind::Committed, "absent")}},
                                   {}, {}, {});
    expect(world, {kA}, false, {"", "snapshot \"" + kC + "\" has missing parent \"absent\""});
}

TEST(GcPlan, ACycleCannotBeOrderedAndRefuses) {
    const GcWorld world = world_of({{kC, rec(kC, SnapKind::Committed, kB)},
                                    {kB, rec(kB, SnapKind::Committed, kC)}},
                                   {}, {}, {});
    expect(world, {}, true, {"", "cannot resolve leaf-first removal order"});
}

// A held lease on kA is a plan decision like a root; the root itself is what
// makes the plan legal (no root refuses), so kA is both. Its eligible child
// kB, whose parent is kept, orders normally.
TEST(GcPlan, AKeptAncestorLeavesItsEligibleChildRemovable) {
    const GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)},
                                    {kB, rec(kB, SnapKind::Committed, kA)}},
                                   {}, {}, {{kA, GcLease::Held}});
    expect(world, {kA}, false,
           {"keep \"" + kA + "\" \"" + root_reason(kA) + "\"\n"
            "remove \"" + kB + "\"\n",
            ""});
}

// A lease the caller did not observe (GcLease::Unknown) is not held: the
// decisions read "not held" for it, as Go's probe map does for a key it never
// saw held.
TEST(GcPlan, AnUnobservedLeaseIsNotHeld) {
    const GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)}}, {}, {}, {{kA, GcLease::Unknown}});
    expect(world, {}, true, {"remove \"" + kA + "\"\n", ""});
}

// ---------------------------------------------------------------------------
// The lease helpers
// ---------------------------------------------------------------------------

// ops.go managedName is ^(build|ckpt|arch|rest)-[0-9a-f]{32}, anchored at the
// start; leaseKey is its FindString: only the prefix and 32 hex digits, else
// the name itself. Measured against Go by the W5B1 review (go1.27.1).
TEST(GcLeaseKey, ManagedPrefixElseTheName) {
    const std::string id = std::string(32, '0');
    const std::string long_id = std::string(33, '0');
    const std::vector<std::tuple<std::string, std::string, bool>> cases = {
        {"ov.1.dir-1", "ov.1.dir-1", false},
        {"x", "x", false},
        {"", "", false},
        {kA, kA, false},
        {"build-" + id, "build-" + id, true},
        {"build-" + id + "-suffix", "build-" + id, true},
        {"x-build-" + id, "x-build-" + id, false},
        {"ckpt-" + id + "-view", "ckpt-" + id, true},
        {"arch-" + id + "-view", "arch-" + id, true},
        {"rest-" + id + "-root", "rest-" + id, true},
        {"build-" + long_id, "build-" + id, true},
        {"build-" + std::string(32, 'A'), "build-" + std::string(32, 'A'), false},
        {"Build-" + id, "Build-" + id, false},
        {"build" + id, "build" + id, false},
        {"flat-build-" + id, "flat-build-" + id, false}, // anchored: no match after "flat-"
    };
    for (const auto &[name, key, managed] : cases) {
        EXPECT_EQ(ws::gc_lease_key(name), key) << name;
        EXPECT_EQ(ws::gc_managed_name(name), managed) << name;
    }
}

// The "lease held" facts of the fixtures above stand for a real held lease.
// This test produces them from the kernel: it locks a lease file the way a
// builder does (exclusive, ops.go acquireLease) and probes it the way
// probeLease does (a non-blocking shared lock that succeeds means free: the
// builder's exclusive lock makes it fail, or the wait times out). With the
// fact that lock produces the planner keeps the snapshot "lease held"; with
// the same file unlocked the planner removes it. A fixture that assumed the
// opposite would fail here against the kernel, not silently pass.
TEST(GcPlan, LeaseFactsAgreeWithARealFlock) {
    ws::test::TempDir dir;
    const std::string path = dir("lease.lease");

    // probeLease's read: a shared non-blocking lock, and with the ten-second
    // wait Go's probeLease uses when the first try fails.
    auto probe = [&]() -> GcLeaseFact {
        const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            return GcLeaseFact{GcLease::Free};
        }
        int rc = ::flock(fd, LOCK_SH | LOCK_NB);
        if (rc != 0) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (rc != 0 && std::chrono::steady_clock::now() < deadline) {
                ::usleep(ws::kPollInterval.count() * 1000);
                rc = ::flock(fd, LOCK_SH | LOCK_NB);
            }
        }
        ::close(fd);
        return GcLeaseFact{rc == 0 ? GcLease::Free : GcLease::Held};
    };

    GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)}}, {}, {}, {});

    const GcLeaseFact unlocked = probe();
    ASSERT_EQ(unlocked.state, GcLease::Free) << "a missing lease file was seen held: " << path;
    world.probe = [fact = unlocked](std::string_view) { return fact; };
    auto plan = ws::gc_plan_sweep(world, {}, true);
    ASSERT_TRUE(plan.has_value()) << plan.error();
    EXPECT_EQ(plan->keep.count(kA), 0u) << "a free lease kept " << kA;
    EXPECT_EQ(plan->order, std::vector<std::string>{kA});

    const auto lease = ws::lock_verified(path, ws::LockMode::Exclusive, std::chrono::seconds(1), "test lease");
    ASSERT_TRUE(lease.has_value()) << lease.error().text;
    const GcLeaseFact locked = probe();
    EXPECT_EQ(locked.state, GcLease::Held) << "a lease this process holds exclusively was seen free: " << path;
    world.probe = [fact = locked](std::string_view) { return fact; };
    plan = ws::gc_plan_sweep(world, {}, true);
    ASSERT_TRUE(plan.has_value()) << plan.error();
    EXPECT_EQ(keep_reason(*plan, kA), "lease held");
    EXPECT_TRUE(plan->order.empty());
}

} // namespace

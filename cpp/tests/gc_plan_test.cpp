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
// with an in-memory Snapshotter on each fixture and pasted its output here).
// The two RootChain cases below pass the generation alone as the roots, as
// W5B1 did: what planSweep does with THAT roots list. W5B2 ported
// projectGenerations, so the sweep's real roots come from the projects; the
// same fixtures with those roots, and Go's end-to-end plan, are in the
// GcProjectRoots cases at the end of this file.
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
#include <fstream>
#include <map>
#include <string>
#include <tuple>
#include <utility>
#include <vector>
#include <cstdio>

#include "core/gc_plan.hpp"
#include "core/lock.hpp"
#include "core/json_go.hpp"
#include "core/overlay_base.hpp"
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
// projectGenerations (W5B2 ports it); with this roots list this is what
// planSweep does.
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
    // gc.go:144-157: the flat second probe closes its file and stores nothing
    // in plan.leases. A world whose probe answers the same fact every time
    // (world_of) therefore cannot say what Go's second probe saw for a KEY a
    // record of this plan also probes; gc_sweep's probe reads the kernel each
    // time, as Go's does, and the same fixture there keeps the flat record
    // (GcSweep.AFlatCheckpointOfAPinnedNameIsKeptAndThePinProtectsOnlyIt).
    // Here the pin is given to the second probe only: kF itself is Free, so
    // it falls to the unmanaged branch, and the flat still keeps it.
    GcWorld world = world_of({{kA, rec(kA, SnapKind::Committed)},
                              {kF, rec(kF, SnapKind::Committed)},
                              {"flat-" + kF, rec("flat-" + kF, SnapKind::Committed)}},
                             {}, {}, {});
    world.probe_base = [](std::string_view base) {
        return GcLeaseFact{base == std::string_view(kF) ? GcLease::Held : GcLease::Free};
    };
    expect(world, {kA}, false,
           {std::string("keep \"flat-") + kF + "\" \"lease held\"\n"
            "keep \"" + kA + "\" \"" + root_reason(kA) + "\"\n"
            "keep \"" + kF + "\" \"unmanaged View\"\n",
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

// ---------------------------------------------------------------------------
// projectGenerations (project.go:906): the roots a sweep takes from the
// projects. The fixtures are Go's; every expectation below is what the real Go
// projectGenerations and planSweep printed on this host for the same fixture
// (the W5B2 probe; its output is in the W5B2 report).
// ---------------------------------------------------------------------------

namespace {

/// root, state, projects and the trees under one private directory; the
/// trees sit beside the pipeline's own directories, as config project_paths
/// asks (project.go pathProblems), so a stored file naming one loads.
ws::OverlayConfig sweep_config(const ws::test::TempDir &dir) {
    ws::OverlayConfig cfg;
    cfg.layout.root = dir("root");
    cfg.layout.state = dir("state");
    cfg.layout.projects = dir("projects");
    cfg.project_paths = {dir("trees")};
    for (const std::string &made : {cfg.layout.root, cfg.layout.state, cfg.layout.projects, dir("trees"),
                                    ws::folder_state_dir(cfg.layout)}) {
        std::filesystem::create_directories(made);
    }
    return cfg;
}

void write_bytes(const std::string &path, std::string_view bytes) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    out << bytes;
}

/// A stored project as up leaves it: a record whose file loads (or FILE), and
/// a canonical repository with nothing published (its generation is none).
void store_project(const ws::OverlayConfig &cfg, const std::string &name, std::string_view file = {}) {
    std::string text(file);
    if (text.empty()) {
        text = "version: 1\nproject: " + name + "\npath: " + cfg.project_paths.at(0) + "/" + name + "\n";
    }
    const std::string record =
        ws::json::Value::object({{"file", ws::json::Value::string(text)},
                                 {"epoch", ws::json::Value::integer(1)},
                                 {"down", ws::json::Value::boolean(false)}})
            .dump();
    write_bytes(cfg.layout.projects + "/" + name + ".json", record);
    ASSERT_EQ(::system(("git init -q --bare " + cfg.layout.projects + "/" + name + ".git").c_str()), 0);
}

/// The record of an overlay base: the file names no kind, the record does.
void store_overlay_project(const ws::OverlayConfig &cfg, const std::string &name) {
    const std::string text = "version: 1\nproject: " + name + "\npath: " + cfg.project_paths.at(0) + "/" + name + "\n";
    const std::string record =
        ws::json::Value::object({{"file", ws::json::Value::string(text)},
                                 {"epoch", ws::json::Value::integer(1)},
                                 {"kind", ws::json::Value::string("overlay")}})
            .dump();
    write_bytes(cfg.layout.projects + "/" + name + ".json", record);
}

std::map<std::string, ws::SnapInfo> records_of(const std::vector<std::string> &names, ws::SnapKind kind,
                                               const std::vector<std::pair<std::string, std::string>> &parents = {}) {
    std::map<std::string, ws::SnapInfo> records;
    for (const std::string &name : names) {
        records[name] = ws::SnapInfo{name, "", kind, 0, 0};
    }
    for (const auto &[name, parent] : parents) {
        records.at(name).parent = parent;
    }
    return records;
}

/// The plan as text, each name as Go's probe printed it (%q): keep "<name>"
/// "<reason>" in name order, then remove "<name>".
std::string text_of(const ws::GcPlan &plan) {
    std::string out;
    for (const auto &[name, reason] : plan.keep) {
        out += "keep \"" + name + "\" \"" + reason + "\"\n";
    }
    for (const std::string &name : plan.order) {
        out += "remove \"" + name + "\"\n";
    }
    return out;
}

} // namespace

// brokenproject_test.go TestBrokenProjectSnapshotsProtectedBySweep: p's file
// loads, q's carries the retired landing: section, so it does not. A broken
// project cannot name its generation, so each committed snapshot of it (flat-
// or not) is a root; the active one is not, and qq's is not q's. Go's roots:
// ["flat-q.1.git-bbbb", "q.1.git-aaaa"].
TEST(GcProjectRoots, BrokenProjectSnapshotsProtectedBySweep) {
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = sweep_config(dir);
    store_project(cfg, "p");
    store_project(cfg, "q", "version: 1\nproject: q\nlanding:\n  verify: tools/pipeline-verify.sh\nworktree:\n  root: /srv/wt\n");
    const std::string qa = "q.1.git-aaaa";
    const std::string qflat = "flat-q.1.git-bbbb";
    auto records = records_of({qa, qflat, "q.1.git-cccc", "qq.1.git-dddd", "p.1.git-eeee"}, ws::SnapKind::Committed);
    records.at("q.1.git-cccc").kind = ws::SnapKind::Active;
    auto roots = ws::project_root_generations(cfg, records);
    ASSERT_TRUE(roots.has_value()) << roots.error();
    EXPECT_EQ(*roots, (std::vector<std::string>{qflat, qa}));
}

// A stored project whose name loadProject refuses (usage error, not
// ErrNotExist) is broken in loadProjectsForPass, so its committed snapshots
// are roots. Go's roots, measured by the W5B2 review: ["UPPER.1.git-aaaa"].
TEST(GcProjectRoots, AnInvalidlyNamedStoredProjectIsBroken) {
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = sweep_config(dir);
    store_project(cfg, "UPPER");
    const auto records = records_of({"UPPER.1.git-aaaa"}, ws::SnapKind::Committed);
    auto roots = ws::project_root_generations(cfg, records);
    ASSERT_TRUE(roots.has_value()) << roots.error();
    EXPECT_EQ(*roots, (std::vector<std::string>{"UPPER.1.git-aaaa"}));
}

// overlay_base_test.go TestProjectGenerationsForAnOverlayBase: an overlay
// base's roots are the versions its kind names, the current one alone here -
// not every committed snapshot whose name starts with the project's, which is
// what an unloadable project gets. The unreferenced older version is eligible.
TEST(GcProjectRoots, OverlayBaseAddsTheCurrentVersionAlone) {
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = sweep_config(dir);
    store_overlay_project(cfg, "ov");
    ws::OverlayVersions versions;
    versions.versions_null = false;
    versions.versions.push_back({1, "ov.1.dir-1", "", 0});
    versions.versions.push_back({2, "ov.1.dir-2", "", 0});
    ASSERT_TRUE(ws::save_overlay_versions(cfg, "ov", versions).has_value());
    auto roots = ws::project_root_generations(cfg, records_of({"ov.1.dir-1", "ov.1.dir-2"}, ws::SnapKind::Committed));
    ASSERT_TRUE(roots.has_value()) << roots.error();
    EXPECT_EQ(*roots, std::vector<std::string>{"ov.1.dir-2"});
}

// overlay_base_test.go TestOverlayRoots, through projectGenerations: a folder
// record of the base on version 1 keeps that version too; a git-kind folder
// and a folder of another project naming it do not.
TEST(GcProjectRoots, OverlayFolderPinsAnOlderVersion) {
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = sweep_config(dir);
    store_overlay_project(cfg, "ov");
    ws::OverlayVersions versions;
    versions.versions_null = false;
    versions.versions.push_back({1, "ov.1.dir-1", "", 0});
    versions.versions.push_back({2, "ov.1.dir-2", "", 0});
    ASSERT_TRUE(ws::save_overlay_versions(cfg, "ov", versions).has_value());
    const std::string folders = ws::folder_state_dir(cfg.layout);
    write_bytes(folders + "/f1.json", "{\"id\":\"f1\",\"project\":\"ov\",\"kind\":\"overlay\",\"generation\":\"ov.1.dir-1\"}\n");
    write_bytes(folders + "/g1.json", "{\"id\":\"g1\",\"project\":\"ov\",\"kind\":\"git\",\"generation\":\"ov.1.dir-1\"}\n");
    write_bytes(folders + "/f2.json", "{\"id\":\"f2\",\"project\":\"other\",\"kind\":\"overlay\",\"generation\":\"ov.1.dir-1\"}\n");
    auto roots = ws::project_root_generations(cfg, records_of({"ov.1.dir-1", "ov.1.dir-2"}, ws::SnapKind::Committed));
    ASSERT_TRUE(roots.has_value()) << roots.error();
    EXPECT_EQ(*roots, (std::vector<std::string>{"ov.1.dir-1", "ov.1.dir-2"}));
}

// A record naming a kind this release does not know refuses the roots
// (kindOf, project.go:924) rather than planning on roots it cannot derive.
TEST(GcProjectRoots, AnUnknownKindRefuses) {
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = sweep_config(dir);
    write_bytes(cfg.layout.projects + "/x.json",
                ws::json::Value::object({{"file", ws::json::Value::string("version: 1\nproject: x\npath: " + cfg.project_paths.at(0) + "/x\n")},
                                         {"epoch", ws::json::Value::integer(1)},
                                         {"kind", ws::json::Value::string("tar")}})
                    .dump());
    auto roots = ws::project_root_generations(cfg, {});
    ASSERT_FALSE(roots.has_value()) << "an unknown kind planned roots";
    EXPECT_EQ(roots.error(), "project x: its record names kind \"tar\", and this release knows \"git\" and \"overlay\"");
}

// gc_folder_view_test.go viewSweepFixture, end to end: the project publishes
// nothing, so projectGenerations adds no root and the caller's kA decides. The
// view the folder record names is kept by name, the view no record names by
// the default branch, and kB is removed. Go's plan for the same fixture.
TEST(GcProjectRoots, ViewFixturePlanMatchesGo) {
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = sweep_config(dir);
    store_project(cfg, "p");
    write_bytes(ws::folder_state_dir(cfg.layout) + "/f.json",
                "{\"id\":\"f\",\"project\":\"p\",\"kind\":\"git\",\"generation\":\"" + kA +
                    "\",\"view\":\"folder-f-1\",\"views\":1,\"base\":\"" + std::string(40, 'a') + "\"}\n");
    auto records = records_of({kA, kB, "folder-f-1", "nobodys-view-1"}, ws::SnapKind::Committed,
                              {{"folder-f-1", kA}, {"nobodys-view-1", kA}});
    records.at("folder-f-1").kind = ws::SnapKind::View;
    records.at("nobodys-view-1").kind = ws::SnapKind::View;
    auto roots = ws::project_root_generations(cfg, records);
    ASSERT_TRUE(roots.has_value()) << roots.error();
    EXPECT_TRUE(roots->empty()) << "a project with nothing published has no generation";
    GcWorld world = world_of(records, {{"folder-f-1", "f"}}, *roots, {});
    const auto plan = ws::gc_plan_sweep(world, {kA}, false);
    ASSERT_TRUE(plan.has_value()) << plan.error();
    EXPECT_EQ(text_of(*plan), "keep \"folder-f-1\" \"folder f view\"\n"
                              "keep \"nobodys-view-1\" \"unmanaged View\"\n"
                              "keep \"" + kA + "\" \"root " + kA + "\"\n"
                              "remove \"" + kB + "\"\n");
}

// W5B1's RootChain plan (gc_plan_test.cpp: RootChainKeptWithReasonsTheRestLeafFirst)
// gave planSweep the generation alone. With the roots Go actually passes - the
// project's record is broken, so every committed snapshot of it is a root -
// Go's plan keeps the chain (flat-kC, kA, kB) and removes only kC, which its
// flat checkpoint supersedes. planSweep is unchanged: its roots argument is
// what moved.
TEST(GcProjectRoots, RootChainWithABrokenProjectKeepsTheChain) {
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = sweep_config(dir);
    store_project(cfg, "p", "version: 1\nproject: p\nlanding:\n  verify: x\n");
    const auto records = records_of({kA, kB, kC, "flat-" + kC}, ws::SnapKind::Committed, {{kB, kA}, {kC, kB}});
    auto roots = ws::project_root_generations(cfg, records);
    ASSERT_TRUE(roots.has_value()) << roots.error();
    EXPECT_EQ(*roots, (std::vector<std::string>{"flat-" + kC, kA, kB, kC}));
    GcWorld world = world_of(records, {}, *roots, {});
    const auto plan = ws::gc_plan_sweep(world, {kC}, false);
    ASSERT_TRUE(plan.has_value()) << plan.error();
    EXPECT_EQ(text_of(*plan), "keep \"flat-" + kC + "\" \"root " + kC + "\"\n"
                              "keep \"" + kA + "\" \"root " + kA + "\"\n"
                              "keep \"" + kB + "\" \"root " + kB + "\"\n"
                              "remove \"" + kC + "\"\n");
}

// The same, with an active build whose parent is kA: the active snapshot is
// not committed, so the broken project does not root it, and it is removed
// first; the chain goes as above. Go's plan for the same fixture.
TEST(GcProjectRoots, RootChainWithABrokenProjectAndABuild) {
    const std::string build = "build-" + std::string(32, '1');
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = sweep_config(dir);
    store_project(cfg, "p", "version: 1\nproject: p\nlanding:\n  verify: x\n");
    auto records = records_of({kA, kB, kC, "flat-" + kC, build}, ws::SnapKind::Committed,
                              {{kB, kA}, {kC, kB}, {build, kA}});
    records.at(build).kind = ws::SnapKind::Active;
    auto roots = ws::project_root_generations(cfg, records);
    ASSERT_TRUE(roots.has_value()) << roots.error();
    GcWorld world = world_of(records, {}, *roots, {});
    const auto plan = ws::gc_plan_sweep(world, {kC}, false);
    ASSERT_TRUE(plan.has_value()) << plan.error();
    EXPECT_EQ(text_of(*plan), "keep \"flat-" + kC + "\" \"root " + kC + "\"\n"
                              "keep \"" + kA + "\" \"root " + kA + "\"\n"
                              "keep \"" + kB + "\" \"root " + kB + "\"\n"
                              "remove \"" + build + "\"\n"
                              "remove \"" + kC + "\"\n");
}

} // namespace

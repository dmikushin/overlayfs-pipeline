// SPDX-License-Identifier: GPL-2.0-or-later
//
// The pure planning part of the sweep (internal/engine/gc.go planSweep): from
// an in-memory description of the store's records, the roots a sweep protects,
// the folder names, the lease state and the project roots, it decides what the
// sweep keeps (name -> reason) and the leaf-first order it removes the rest in.
// Nothing here takes a lock or removes a snapshot: the caller's world
// (GcWorld) supplies the store, the views, the generations and the lease facts,
// and the removal loop of gc.go (sweep) is not part of this file. The one
// reader is project_root_generations (projectGenerations, gc.go:73), which
// reads the projects directory and the git lines; nothing writes.
//
// Every decision and every refusal reproduces planSweep's, in its order:
//   1. resolveRoot: a committed flat-<name> supersedes <name> (gc.go:17-24).
//   2. Roots join the project generations; no root at all is refused unless
//      everything is set (gc.go:77-80).
//   3. protect(name, reason) keeps name and its whole ancestor chain, each
//      ancestor "ancestor of <name>"; a missing record refuses the plan
//      (gc.go:82-95). A root that is not committed after resolveRoot refuses
//      it (gc.go:97-100).
//   4. The views folder records name are roots too, by name, reason
//      "folder <id> view", only when the store still has the record
//      (gc.go:113-124).
//   5. Names sorted; a held lease (or a probe that opened the file) keeps the
//      name with "lease held"; a flat-<base> checkpoint is held when the lease
//      of <base> is (gc.go:125-162).
//   6. Committed records are eligible; managed transients
//      (^(build|ckpt|arch|rest)-[0-9a-f]{32}) are eligible; a view no folder
//      record names is kept "unmanaged <Kind>" (gc.go:163-174).
//   7. A missing parent refuses the plan; the removal order is leaves first,
//      ties in name order, an unresolved cycle refuses it (gc.go:176-205).
//
// The lease facts are given per lease key (leaseKey: the managed prefix when
// the name has one, else the name), as Go's plan.leases map holds them.

#pragma once

#include <expected>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "core/overlay_base.hpp"
#include "core/snapstore.hpp"

namespace ws {

/// leaseKey (ops.go:284): the managed transient prefix of NAME
/// (^(build|ckpt|arch|rest)-[0-9a-f]{32}), else NAME itself.
std::string gc_lease_key(std::string_view name);

/// managedName.MatchString (ops.go:282).
bool gc_managed_name(std::string_view name);

/// What a lease probe says (probeLease's (held, file, err) reduced to a fact).
enum class GcLease { Unknown, Free, Held };

/// What the sweep knows about a lease key: a live holder (Go's nil file: Held),
/// a free lease it opened (Free), or nothing observed at all (Unknown; Go's
/// "not probed" is never fetched by the loop, so it is Free for the decisions
/// below - see GcWorld::probe).
struct GcLeaseFact {
    GcLease state = GcLease::Free;
};

/// resolveRoot (gc.go:19): a committed flat-<name> with no parent supersedes
/// the layered chain under NAME for every root that asks for NAME.
///
/// When a root resolves, planSweep (gc.go:19-24, 96-104) protects the resolved
/// checkpoint, not the root's original chain, and stops there because a
/// resolvable checkpoint has no parent; gc_plan_sweep does exactly that. The
/// roots list is rootNames' (the caller's), extended by
/// project_root_generations or by GcWorld::generations.
std::string gc_resolve_root(const std::map<std::string, SnapInfo> &records, std::string_view name);

/// projectGenerations (project.go:906): the roots a sweep takes from the
/// projects, appended to the caller's roots by planSweep (gc.go:77).
///
///  - A stored project whose RECORD, or the file that record stores, does not
///    load cannot name its generation and its up state is unknown: every
///    committed snapshot whose name without a leading "flat-" starts with
///    "<name>." is a root. Those come first, sorted (a map walk in Go).
///  - A project that loads and is not down adds what its base kind names
///    (base_kind.go Roots): a git base its generation (the nearest committed
///    snapshot of the published line's first-parent history in its epoch),
///    which is none without a canonical repository or a published line; an
///    overlay base overlay_roots. A record whose kind this build does not
///    know, or whose overlay versions/pins fail to read, is a refusal, as in
///    Go.
///
/// A record that cannot be listed as a project name (a file named outside
/// projectName's pattern) is not a project, as in Go.
std::expected<std::vector<std::string>, std::string>
project_root_generations(const OverlayConfig &cfg, const std::map<std::string, SnapInfo> &records);

struct GcWorld {
    /// plan.records: every record the store holds, by name.
    std::map<std::string, SnapInfo> records;
    /// projectGenerations' answer (gc.go:73), appended to the roots before the
    /// no-root check; project_root_generations computes it from the projects
    /// directory.
    std::vector<std::string> generations;
    /// folderViews (gc.go:113): view name -> folder id.
    std::map<std::string, std::string> views;
    /// probeLease for a lease key (gc.go:132-142). GcLeaseFact has no error
    /// channel; a caller whose probe can fail (gc_sweep's kernel probe)
    /// reports the failure out of band and makes this return the fact as if
    /// the probe had not failed.
    std::function<GcLeaseFact(std::string_view lease_key)> probe;
    /// probeLease(leasePath(cfg, base)) (gc.go:147), the SECOND probe of a
    /// flat-<base> name: BASE is the name without its leading "flat-" and
    /// leaseKey applies to it (gc_lease_key). Empty means no second probe:
    /// the key probe of gc.go:132 already answered for that key.
    std::function<GcLeaseFact(std::string_view base)> probe_base;
};

/// The planSweep outcome that is pure: keep (name -> reason) and order
/// (leaf-first removal). Go's leases map (open files) and records map are the
/// caller's to own; the removal loop rebuilds what it needs.
struct GcPlan {
    std::map<std::string, std::string> keep;
    std::vector<std::string> order;
};

/// planSweep (gc.go:60) without the lock, the walk, the lease files and the
/// removal. ROOTS is what the caller collected (rootNames' answer); the
/// generations of WORLD join it as planSweep appends them. Missing roots and
/// ancestors, a non-committed root, a missing parent and an unresolvable order
/// are refusals whose text is Go's.
std::expected<GcPlan, std::string> gc_plan_sweep(const GcWorld &world, std::vector<std::string> roots,
                                                 bool everything);

} // namespace ws

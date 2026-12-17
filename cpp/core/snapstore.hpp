// SPDX-License-Identifier: GPL-2.0-or-later
//
// The snapshot store (port of internal/engine/snapstore.go and
// snapstore_txn.go). It replaces containerd's overlay snapshotter: each
// process opens the store itself. On disk, under the root:
//
//   metadata.db    one JSON document, replaced by atomic_write
//   metadata.lock  flock held for every inspect and reclaim
//   boot.lock      shared from open_shared until close
//   snapshots/<id>/fs
//   snapshots/<id>/work   active snapshots only
//
// The document is the transaction. txn is written before the directory
// exists or the name is dropped. Recovery, under metadata.lock, deletes a
// directory only when txn names that id, and clears txn only after that
// delete succeeds. next is never lowered; recovery sets next to at least
// txn.id before clearing txn. A directory the document does not account for
// is refused: nothing is rewritten and nothing is deleted.
//
// Kill points of this store are the two writeAtomic points save_meta reaches
// (ops.go:392-393, journalpoints.go daemon-purge "atomic-temp" and
// daemon-store "atomic-temp:<base>"): a kill leaves the previous document or
// the new one. snapstore.go has no killPoint call of its own, so this file
// adds none.

#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"
#include "sys/mod.hpp"

namespace ws {

enum class SnapKind { Unknown, View, Active, Committed };

/// containerd's Kind.String values, the ones logs and `list` print.
std::string_view snap_kind_label(SnapKind kind);

enum class SnapErrKind { Other, NotFound, AlreadyExists, FailedPrecondition };

/// A store failure. kind is what errors.Is matches in Go (not a substring of
/// text): a missing upper is Other, so backend_usage does not count it as zero.
struct SnapError {
    SnapErrKind kind = SnapErrKind::Other;
    int errno_value = 0;
    std::string text;

    bool is_not_found() const { return kind == SnapErrKind::NotFound; }
    bool is_already_exists() const { return kind == SnapErrKind::AlreadyExists; }
    bool is_failed_precondition() const { return kind == SnapErrKind::FailedPrecondition; }
};

/// What Stat and Walk report. Callers read name, parent and kind.
struct SnapInfo {
    std::string name;
    std::string parent;
    SnapKind kind = SnapKind::Unknown;
    int64_t created_ns = 0;
    int64_t updated_ns = 0;
};

/// Size is 512-byte blocks, the unit containerd's DiskUsage reported.
struct SnapUsage {
    int64_t inodes = 0;
    int64_t size = 0;
};

/// One mount. JSON names, when a caller marshals this, are the Go names
/// Type, Source, Target, Options (the mount worker unmarshals that struct).
struct SnapMount {
    std::string type;
    std::string source;
    std::string target;
    std::vector<std::string> options;
};

/// encoding/json of one Mount: field order Type, Source, Target, Options.
/// A nil Options slice is null; an empty one is [].
std::string marshal_mount(const SnapMount &mount, bool options_nil = false);

struct SnapRecord {
    std::string id;
    std::string name;
    std::string parent;
    std::string kind;
    int64_t size = 0;
    int64_t inodes = 0;
    int64_t created = 0;
    int64_t updated = 0;
};

struct TxnRecord {
    std::string op;
    std::string id;
    std::string name;
    std::string parent;
    std::string kind;
};

/// metadata.db. snaps_nil is Go's nil slice (null), not an empty one ([]).
/// save_meta forces version to 1.
struct MetaDoc {
    int64_t version = 1;
    int64_t next = 0;
    bool snaps_nil = true;
    std::vector<SnapRecord> snaps;
    bool has_txn = false;
    TxnRecord txn;
};

/// The bytes save_meta writes, without the trailing newline atomic_write's
/// caller appends. Field order is the Go struct order.
std::string marshal_meta(const MetaDoc &doc);

/// Test injection at the two sides of the metadata rename, the Go variables
/// atomicFaultBeforeRename and atomicFaultAfterRename (ops.go). A null hook
/// is the production value. A hook returns "" to continue, or the error text
/// writeAtomic would return. save_meta wraps that text the same way it wraps
/// a writeAtomic failure. The hooks exist in every build: Go's variables do
/// too, and the tests that set them are not kill points.
using SnapFaultFn = std::string (*)(std::string_view path);
extern SnapFaultFn snap_fault_before_rename;
extern SnapFaultFn snap_fault_after_rename;

/// metadata.lock held exclusive by someone else (Go metadataLockBusy). An
/// unopenable lock file is not busy.
bool metadata_lock_busy(std::string_view root);

/// lostMetadata / checkMetadata: a directory the document does not name, and
/// that is not the in-flight transaction, is refused. Nothing is rewritten.
std::expected<void, SnapError> check_metadata(std::string_view root);

/// backendUsage (space.go): committed size frozen at commit, active size
/// scanned. A not-found snapshot is skipped. Any other Usage error fails the
/// sum, including a registered active snapshot whose upper is gone.
std::expected<uint64_t, SnapError> backend_usage(class SnapshotStore &store);

class SnapshotStore {
public:
    SnapshotStore() = default;
    SnapshotStore(SnapshotStore &&) noexcept = default;
    SnapshotStore &operator=(SnapshotStore &&) noexcept = default;
    SnapshotStore(const SnapshotStore &) = delete;
    SnapshotStore &operator=(const SnapshotStore &) = delete;

    /// openMeta: load, roll back one in-flight transaction, and initialize a
    /// missing or blank document only when no snapshot directory is unexplained.
    static std::expected<SnapshotStore, SnapError> open_meta(std::string root);

    /// openStoreShared: boot.lock shared until close, then open_meta. A
    /// successor's exclusive open waits on that shared lock.
    static std::expected<SnapshotStore, SnapError> open_shared(std::string root);

    /// serveOn's open: boot.lock exclusive through open_meta and cleanup, then
    /// downgraded shared until close so a successor waits for this server.
    static std::expected<SnapshotStore, SnapError> open_plugin(
        std::string root, const std::function<bool()> &before_open = [] { return true; },
        const std::function<bool()> &stop = [] { return false; });

    /// Close releases the boot lock. open_meta holds none; close is then a no-op.
    void close();

    std::expected<SnapInfo, SnapError> stat(std::string_view key);

    /// usage is Go's store.Usage(ctx, key). With a CTX carrying a deadline or
    /// a cancellation it runs the store call on its own thread and returns
    /// when CTX ends (Go's ctx.Err() text: "context deadline exceeded" /
    /// "context canceled", errno ETIMEDOUT for a deadline), so a store
    /// blocked in flock or on a hung filesystem cannot hold the caller past
    /// the bound. Inside the call, as in Go's Usage and diskUsage, CTX is
    /// checked at entry and per walked entry. A null CTX is the unbounded
    /// call the Go callers that pass a deadline-less context make.
    std::expected<SnapUsage, SnapError> usage(std::string_view key, const struct CancelContext *ctx = nullptr);
    std::expected<std::vector<SnapMount>, SnapError> mounts(std::string_view key);
    std::expected<std::vector<SnapMount>, SnapError> prepare(std::string_view key, std::string_view parent);
    std::expected<std::vector<SnapMount>, SnapError> view(std::string_view key, std::string_view parent);
    std::expected<void, SnapError> commit(std::string_view name, std::string_view key);
    std::expected<void, SnapError> remove(std::string_view key);

    /// Walk yields every snapshot. A non-empty filters list is an error: no
    /// caller passes one (Go returns that sentence).
    using WalkFn = std::function<std::expected<void, SnapError>(const SnapInfo &)>;
    std::expected<void, SnapError> walk(const WalkFn &fn, const std::vector<std::string> &filters = {});

    /// Cleanup retries a transaction whose directory delete failed. It does
    /// not delete a directory the document does not account for.
    std::expected<void, SnapError> cleanup();

    /// readDocLocked / saveMeta, without taking the lock. The format corpus
    /// calls these from the test the way the Go test calls the unexported
    /// methods (same package). A caller that races with Prepare must use the
    /// locked operations instead.
    std::expected<MetaDoc, SnapError> read_doc() const;
    std::expected<void, SnapError> save_doc(MetaDoc doc);

    const std::string &root() const { return root_; }

private:
    std::string root_;
    ovl::sys::UniqueFd boot_;
    std::vector<std::string> options_;

    std::expected<SnapUsage, SnapError> usage_impl(std::string_view key, const struct CancelContext *ctx);
    std::expected<void, SnapError> with_lock(const std::function<std::expected<void, SnapError>()> &fn);
    std::expected<void, SnapError> refuse_unexplained(const MetaDoc &doc) const;
    std::expected<void, SnapError> recover_txn();
    std::expected<std::vector<SnapMount>, SnapError> finish_create(SnapKind kind, std::string_view key,
                                                                   std::string_view parent);
    std::expected<void, SnapError> finish_remove(std::string_view key);
    std::expected<std::string, SnapError> alloc_id(MetaDoc &doc) const;
    std::expected<void, SnapError> place_dir(std::string_view id, SnapKind kind) const;
    std::expected<void, SnapError> discard_dir(std::string_view id) const;
    std::expected<std::vector<SnapMount>, SnapError> mount_of(const MetaDoc &doc, const SnapRecord &rec) const;
    std::expected<std::vector<std::string>, SnapError> parent_paths(const MetaDoc &doc,
                                                                    std::string_view parent) const;
    std::string upper(std::string_view id) const;
    std::string work(std::string_view id) const;

    friend std::expected<void, SnapError> check_metadata(std::string_view root);
};

} // namespace ws

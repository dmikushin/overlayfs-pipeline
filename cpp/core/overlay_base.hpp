// SPDX-License-Identifier: GPL-2.0-or-later
//
// Overlay base (internal/engine/overlay_base.go, archive.go finishArchives).
// The client streams a tar; the request declares its byte count and sha256.
// Both are checked before a version is recorded. A version is
// <name>.<epoch>.dir-<N>, N = current+1, and the number is never reused.
// <projects>/<name>.overlay/<N>.tar is the bytes received (R7: uncompressed).
// <N>.seeded is the sha256 the snapshot was made from.
//
// Snapshot creation (overlaySeed's run -commit extract) is not this slice.
// overlay_up calls the seed function the store slice supplies, then writes
// the marker itself. archiveSnapshot (the export of a committed snapshot) is
// not this slice either; finish_archives is the recovery of the journal that
// export writes (archive.go finishArchives).

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/audit.hpp"
#include "core/journal.hpp"
#include "sys/mod.hpp"

namespace ws {

/// Go maxSpoolBytes (modules.go): one request may carry this many tar bytes.
inline constexpr int64_t kMaxSpoolBytes = 16LL << 30;

/// Two maximum transfers fit, so an update can sit beside the previous archive.
inline constexpr int64_t kOverlayArchiveByteLimit = 2 * kMaxSpoolBytes;

/// Directories and payload files, including interrupted staging files.
inline constexpr int kOverlayArchiveEntryLimit = 4096;

inline constexpr std::string_view kOverlayKind = "overlay";
inline constexpr std::string_view kSnapshotCommitted = "Committed";

struct OverlayVersion {
    int64_t n = 0;
    std::string key;
    std::string sha256;
    int64_t bytes = 0;
};

/// versions.json. versions_null is Go's nil slice (marshals as null), as
/// distinct from an empty slice (marshals as []).
struct OverlayVersions {
    std::vector<OverlayVersion> versions;
    bool versions_null = true;

    const OverlayVersion *current() const;
    const OverlayVersion *get(int64_t n) const;
};

struct OverlayProject {
    std::string name;
    int64_t epoch = 1;
    int64_t owner = 0;
    std::string kind;
    bool down = false;
    /// The project file text stored in the record (projectState.File).
    std::string file;
    /// Path from the project file. Empty when the caller did not parse one.
    std::string path;
};

/// What Stat reports. kind is Go's Kind.String ("Committed", "View", ...).
struct SnapshotView {
    std::string name;
    std::string kind;
};

/// The store slice fills this. stat returns ENOENT when the key is absent
/// (Go's errNotFound). Any other error stops reclamation; it does not delete.
class Snapshotter {
public:
    virtual ~Snapshotter() = default;
    virtual std::expected<SnapshotView, IoError> stat(std::string_view key) = 0;
};

struct OverlayConfig {
    Layout layout;
    /// config project_paths: where a project file's path may be
    /// (project.go pathProblems). A file's path outside them does not load.
    std::vector<std::string> project_paths;
    /// Go's lockTimeout, carried in milliseconds: a sub-second timeout is the
    /// wait the caller asked for, not a zero wait. Truncated to seconds, 200ms
    /// became one try, which is Go's upLock, not upLockWithin.
    std::chrono::milliseconds lock_timeout{0};
    std::chrono::seconds request_timeout{5};
    /// Empty shadow_root uses Go's default: projects, or <dir(root)>/shadow
    /// when root is not a tmpfs.
    std::string shadow_root;
    /// The request child's slog writer. overlay_seed emits publication's
    /// lifecycle records through this callback, in the same order as Go.
    std::function<void(std::string_view, std::vector<Attr>)> info;
};

std::string overlay_base_dir(const OverlayConfig &cfg, std::string_view name);
std::string overlay_versions_path(const OverlayConfig &cfg, std::string_view name);
std::string overlay_tar_path(const OverlayConfig &cfg, std::string_view name, int64_t n);
std::string overlay_seeded_path(const OverlayConfig &cfg, std::string_view name, int64_t n);
std::string overlay_version_key(std::string_view name, int64_t epoch, int64_t n);

/// Missing file is an empty nil list (a create killed before its first version).
/// A file that will not parse is an error naming versions.json. It is not an
/// empty list.
std::expected<OverlayVersions, IoError> load_overlay_versions(const OverlayConfig &cfg,
                                                              std::string_view name);

/// encoding/json MarshalIndent(v, "", " ") plus a newline. The bytes are the
/// overlay-versions.golden body when the fields are that case's.
std::expected<void, IoError> save_overlay_versions(const OverlayConfig &cfg, std::string_view name,
                                                   const OverlayVersions &versions);

/// True when <N>.seeded trims to SHA, ignoring case. Absent or a different
/// hash is false: a committed snapshot without this proof is a killed attempt.
bool overlay_seeded_from(const OverlayConfig &cfg, std::string_view name, int64_t n,
                         std::string_view sha256_hex);

/// The version a create with HASH becomes. The current one when the hash is
/// its own (a no-op); otherwise current+1, or 1 when the base has none.
struct NextVersion {
    int64_t n = 1;
    bool noop = false;
};
NextVersion next_overlay_version(const OverlayVersions &versions, std::string_view hash);

/// Declared length and a 64-digit hex sha, and not more than kMaxSpoolBytes.
/// Checked before any archive capacity is taken.
std::expected<void, IoError> validate_overlay_declaration(int64_t declared, std::string_view sha256_hex);

/// Copies FD into DST until EOF. More than LIMIT is "longer than"; no byte for
/// IDLE is the idle refusal; a short read against DECLARED is "truncated"; a
/// hash mismatch names both digests. DST is not rewound.
std::expected<void, IoError> receive_overlay_tar(const OverlayConfig &cfg, int fd, int64_t declared,
                                                 std::string_view sha256_hex, int dst_fd);

/// Regular files, directories and symlinks at local paths only. Anything else
/// is named, with the member path, and nothing is extracted.
std::expected<void, IoError> validate_overlay_tar(std::string_view path);

/// A member read_tar_members reports: its name, with a '0' typeflag that a
/// trailing '/' turns into '5' as archive/tar does.
struct TarMember {
    std::string name;
    char typeflag = '0';
};

/// The same pass as validate_overlay_tar's, reading FD from its current
/// position. 'x'/'X' (pax) and 'L'/'K' (GNU long name, long link) are header
/// metadata and are never yielded; 'g' is a member.
std::expected<std::vector<TarMember>, IoError> read_tar_members_fd(int fd);

/// The member a header describes: name as read_tar_members reports it, type
/// flag ('0' for NUL), mode (parse_numeric of the mode field, 0 when the
/// field will not parse), the size field as archive/tar parses it, and the
/// link (the long link a preceding 'K' named, else the header's). The header
/// is one read_tar_members_fd read, which has already refused a checksum and a
/// size it cannot parse.
struct TarHeader {
    TarMember member;
    unsigned mode = 0;
    int64_t size = 0;
    std::string link;
};
TarHeader tar_member_header(const char header[512], std::optional<std::string> long_link);

struct StageFile {
    ovl::sys::UniqueFd fd;
    std::string path;
};

/// Admission lock, reap of abandoned stages, budget check, then a leased
/// staging file truncated to DECLARED (the reservation counts before a byte
/// arrives). The admission lock is released before return; the stage holds
/// LOCK_EX until FD is closed. BYTE_LIMIT and ENTRY_LIMIT are arguments so a
/// test can hit the boundary without a 32 GiB file. overlay_up passes the
/// constants.
std::expected<StageFile, IoError> stage_overlay_archive(const OverlayConfig &cfg, int64_t declared,
                                                        int64_t byte_limit, int entry_limit);

std::expected<void, IoError> check_overlay_archive_budget(const OverlayConfig &cfg, int64_t declared,
                                                          int64_t byte_limit, int entry_limit);

/// Rename STAGE onto the version tar under the admission lock, so a scan
/// cannot miss a file that moves between the two directories.
std::expected<void, IoError> publish_overlay_archive(const OverlayConfig &cfg, std::string_view name,
                                                     std::string_view stage, std::string_view tar);

/// Versions a folder of this base references. .json, .create and .remove in
/// the folder state dir. A file that will not parse fails the whole read: the
/// caller must not delete on that error.
std::expected<std::map<std::string, bool>, IoError> overlay_pinned(const OverlayConfig &cfg,
                                                                   std::string_view name);

/// Store listing the caller already has. kind is Go's Kind.String.
using SnapshotRecords = std::map<std::string, std::string>;

/// Current version's key when the store lists it as Committed, else "".
std::expected<std::string, IoError> overlay_generation(const OverlayConfig &cfg, const OverlayProject &project,
                                                       const SnapshotRecords &records);

/// Current committed version, plus every committed version a folder pins.
/// When pins cannot be parsed, every committed snapshot of this base is a
/// root (flat- stripped). Nothing is deleted on that path.
std::expected<std::vector<std::string>, IoError> overlay_roots(const OverlayConfig &cfg,
                                                               const OverlayProject &project,
                                                               const SnapshotRecords &records);

/// Caller holds the base up lock. Drops registry rows whose snapshot is gone
/// and that no folder pins, except the current version. Then unlinks only an
/// unpinned tar or marker whose snapshot is gone. An invalid version row fails
/// before any unlink. Unreadable pins fail before any unlink.
std::expected<void, IoError> reclaim_overlay_base(const OverlayConfig &cfg, Snapshotter &store,
                                                  std::string_view name);

/// Every overlay project, skipping a base whose up lock is busy. A project
/// record that will not parse is skipped (loadProjectsForPass), not deleted.
std::expected<void, IoError> reclaim_overlay_archives(const OverlayConfig &cfg, Snapshotter &store);

/// Seed into the store. This slice does not extract a tar. The function is
/// called only after the tar is published. overlay_up writes <N>.seeded after
/// a successful return, so the store slice must not rely on the marker already
/// naming this attempt.
using OverlaySeedFn = std::function<std::expected<void, IoError>(
    const OverlayProject &project, std::string_view key, int64_t n, std::string_view sha256_hex)>;

struct OverlayUpResult {
    bool noop = false;
    int64_t version = 0;
    std::string sha256;
    std::string message;
};

/// `up` for an overlay base, up to the seed call. FILE_FD and TAR_FD are closed
/// before return, taken or refused. A record that will not parse is not an
/// absent base: nothing is recorded and the file is left untouched.
/// A purge journal for the project is a refusal: this slice does not run
/// runPurge, and skipping a recorded purge would hide it.
std::expected<OverlayUpResult, IoError> overlay_up(const OverlayConfig &cfg, int file_fd, int tar_fd,
                                                   int64_t declared, std::string_view hash,
                                                   const OverlaySeedFn &seed);

/// Paths an overlay purge removes. No canonical repository and no modules dir.
std::vector<std::string> overlay_purge_paths(const OverlayConfig &cfg, const OverlayProject &project);

/// Re-seed the current version and every pinned version. When pins cannot be
/// parsed, every registered version is restored and none is skipped. A missing
/// tar is ENOENT, not a skipped version. A versions.json that will not parse
/// is an error naming that file.
std::expected<void, IoError> overlay_reseed(const OverlayConfig &cfg, const OverlayProject &project,
                                            const OverlaySeedFn &seed);

/// finishArchives (archive.go). A journal whose lease is held is left. A free
/// lease with a partial named <output>.partial-<id>, absolute, is removed and
/// then the journal. An unreadable journal is left and named on stderr.
void finish_archives(const Layout &layout);

/// state/leases/<leaseKey>.lease, Go's leasePath.
std::string lease_path(const Layout &layout, std::string_view name);

/// Exclusive flock on the up lock and the runtime marker. Destruction drops
/// the flock and unlinks the marker. A busy lock is ETIMEDOUT with Go's
/// refusal text when the marker can be read.
///
/// acquire_up_lock waits 0 (Go's upLock). reclaim_overlay_archives uses that
/// so a busy base is skipped, not stalled for lock_timeout. overlay_up uses
/// acquire_up_lock_within with lock_timeout (Go's upLockWithin).
class UpLock {
public:
    UpLock() = default;
    ~UpLock();
    UpLock(UpLock &&other) noexcept;
    UpLock &operator=(UpLock &&other) noexcept;
    UpLock(const UpLock &) = delete;
    UpLock &operator=(const UpLock &) = delete;

    bool held() const noexcept { return fd_.is_valid(); }

private:
    friend std::expected<UpLock, IoError> acquire_up_lock_within(const OverlayConfig &cfg, std::string_view name,
                                                                 std::string_view what,
                                                                 std::chrono::milliseconds timeout);
    ovl::sys::UniqueFd fd_;
    std::string marker_;
};

std::expected<UpLock, IoError> acquire_up_lock_within(const OverlayConfig &cfg, std::string_view name,
                                                      std::string_view what, std::chrono::milliseconds timeout);

/// upLock: wait 0. A busy base is a refusal now, not after lock_timeout.
std::expected<UpLock, IoError> acquire_up_lock(const OverlayConfig &cfg, std::string_view name,
                                               std::string_view what);

} // namespace ws

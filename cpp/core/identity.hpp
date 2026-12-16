// SPDX-License-Identifier: GPL-2.0-or-later
//
// Daemon identity writers (port of internal/engine/identity.go): the daemon's
// own record in <state>/daemon.json (writeDaemonRecord), the state format
// record <state>/format_version (migrateState, identity.go:158) and the
// migration journal <state>/format_migrations.log (journalFormat,
// identity.go:169).
//
// Not this slice: migrateStateTo (the migration ladder that calls
// journal_format and writes the format), release
// discovery through debug.ReadBuildInfo, and daemonFacts.

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "core/atomic_write.hpp"
#include "core/journal.hpp"

namespace ws {

/// Go's stateFormatVersion (identity.go:64): the format of the state directory
/// this release reads and writes.
inline constexpr int kStateFormatVersion = 1;

/// Go's default of migrationsLogMaxBytes (config.go:199-205): the bound of
/// <state>/format_migrations.log; past it the journal rotates to .1.
inline constexpr int64_t kMigrationsLogMaxBytes = 1 << 20;

std::string daemon_record_path(const Layout &layout);
std::string format_version_path(const Layout &layout);
std::string format_journal_path(const Layout &layout);

/// Go's daemonRecord: field order is the Go struct order.
struct DaemonRecord {
    int pid = 0;
    std::string started;
    std::string release;
};

/// The release stamp the C port carries: <12 hex>{+dirty} or "unknown".
/// Release builds pass 12 hex (the Go install.sh -ldflags value) and leave
/// dirty empty; a plain build leaves both empty and the stamp is "unknown".
/// A value longer than 12 characters is cut to 12, as Go releaseID does.
std::string release_id(std::string_view commit, bool dirty = false);

/// time.RFC3339Nano of a Unix time in Go's layout: whole seconds when nsec is
/// zero, otherwise ".%09d" with trailing zeros removed. The zone is UTC, so the
/// offset is Z.
std::string rfc3339_nano(int64_t sec, int32_t nsec);

/// writeDaemonRecord (identity.go:200-204): one compact JSON object and "\n",
/// replaced atomically. The caller passes the pid, the release and the clock:
/// the writers here hold no process or clock state of their own.
std::expected<void, IoError> write_daemon_record(const Layout &layout, const DaemonRecord &record);

/// The body writeDaemonRecord marshals for RECORD. Public so a test can pin the
/// field order and shape without a clock.
std::string daemon_record_body(const DaemonRecord &record);

/// writeAtomic(formatVersionPath, strconv.Itoa(V)+"\n") as identity.go:148 and
/// identity.go:158 call it.
std::expected<void, IoError> write_format_version(const Layout &layout, int version);

/// checkStateFormat (identity.go:102-112), used by each non-daemon command.
/// The result carries the recorded version; incompatibility is an IoError with
/// the Go refusal exit class.
std::expected<int, IoError> check_state_format(const Layout &layout);

/// readStateFormat / migrateState (identity.go:83-160), at the daemon start.
/// A missing record means format 1 and migrate_state records it. This release
/// has no older migration steps, so a recorded format above 1 is refused
/// without changing the state.
std::expected<int, std::string> read_state_format(const Layout &layout);
std::expected<void, std::string> migrate_state(const Layout &layout);

/// journalFormat (identity.go:169-186): rotate to "<path>.1" when the journal
/// is at least max_bytes (Go's os.Stat: a stat failure skips the rotation),
/// then append one line
/// "<RFC3339 UTC> release=<release> from=FROM to=FROM+1 <what>\n",
/// fsync the file and close it. An fsync failure is reported after the line
/// was written, as Go's errors.Join(werr, f.Sync(), f.Close()).
std::expected<void, IoError> journal_format(const Layout &layout, int from, std::string_view what,
                                            std::string_view release,
                                            int64_t max_bytes = kMigrationsLogMaxBytes);

} // namespace ws

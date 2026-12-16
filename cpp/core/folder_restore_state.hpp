// SPDX-License-Identifier: GPL-2.0-or-later
//
// Persisted state of a project's restore series, and the plan of which folders
// a restore of that project rebuilds (internal/engine/storeloss.go
// restoreState / restoreRecord / persistRestore / loadRestores, and
// folder_restore_go.go readRestoreShadow, the check a folder passes before its
// restore is planned).
//
// Measured reasons kept, not re-decided:
// - restore-state.golden (tests/formats, writer storeloss.go:513
//   persistRestore): json.Marshal field order since, failed, attempts, next;
//   failed is omitted when empty; one trailing newline. The record is written
//   with atomic_write under state/restore/<name>.json; a nil series removes
//   the file and a missing file is not an error.
// - storeloss.go:489-502, 532-557: loadRestores reads every *.json under
//   state/restore. A file that does not parse is logged and skipped (the
//   series starts again), never returned as an error.
// - folder_restore_go.go:85-125: the record's "modes" is refused before the
//   plan is written. The Python reached apply() with it and died on
//   None.items() after writing the plan, so every retry crashed the same way;
//   the port refuses before planning (C3-restore.md's record-without-modes
//   divergence). The refusal's reason is the job's stderr line and the job
//   exits 3 (the Python's read_shadow contract).
//
// The restore's execution in C++ is core/folder_restore.hpp (planRestore,
// applyRestore, runRestoreGoWith). Not this slice: the daemon's in-memory
// tuning of a series (running, cancel, done) and what a restore does after a
// store loss changed the shadow.

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <string>
#include <utility>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/journal.hpp"

namespace ws {

/// restoreState: one restartable project's restore series. In the daemon all
/// but running is kept in the state file, so a restarted daemon keeps the
/// attempt count, the last error and the retry time.
struct RestoreState {
    /// The restore (or its failing series) began, as Go's time.Time holds it:
    /// seconds since the Unix epoch, the fraction under them in nanoseconds,
    /// and the zone offset in seconds east of UTC (Go's Location: a live
    /// time.Now() is Local, a loaded file keeps its offset; zero is UTC/Z).
    /// The file keeps time.Time's JSON text, RFC3339Nano in that zone.
    int64_t since = 0;
    int32_t since_nanos = 0;
    int32_t since_offset = 0;
    /// the last restore's own error; empty is omitted from the file
    std::string failed;
    /// restores started in this series
    int attempts = 0;
    /// a failed restore is retried from then on; next_* as since_*
    int64_t next = 0;
    int32_t next_nanos = 0;
    int32_t next_offset = 0;
    bool operator==(const RestoreState &) const = default;
};

/// storeloss.go restoreStatePath: <state>/restore/<name>.json.
std::string restore_state_path(const Layout &layout, std::string_view name);

/// persistRestore. The state directory is created 0700. A nil STATE removes
/// the project's file; a missing file is not an error. A bytes-level failure
/// is returned after it is logged with the project and the path, as Go's
/// logger.Error("restore state not saved: a daemon restart would forget it").
std::expected<void, IoError> persist_restore(const Layout &layout, std::string_view name,
                                             const RestoreState *state);

/// The JSON body persistRestore writes: encoding/json's Marshal of
/// restoreRecord plus the trailing newline. The golden's bytes.
std::string marshal_restore_record(const RestoreState &state);

/// loadRestores: every *.json under state/restore, read back into a series.
/// Names are in ascending byte order (Go's os.ReadDir). A missing directory
/// is no series; a listing error is logged and yields no series. An entry is
/// left out, logged, and named in unreadable when Go's json.Unmarshal of
/// restoreRecord would fail it: bad JSON, not an object, or a field of the
/// wrong type (failed not a string, attempts not an int, since/next not an
/// RFC3339 string; measured 2026-12-13). null is each field's zero value.
struct LoadedRestores {
    std::vector<std::pair<std::string, RestoreState>> series;
    /// the entries this call left out because they did not parse
    std::vector<std::string> unreadable;
};
LoadedRestores load_restores(const Layout &layout);

/// readRestoreShadow's refusal: a folder's shadow state the restore cannot
/// use. REASON is the job's stderr line, printed by the caller before it
/// exits 3.
struct RestoreRefusal {
    std::string reason;
    bool operator==(const RestoreRefusal &) const = default;
};

/// The parts of the shadow ref's commit restore reads: readRestoreShadow's
/// shadowSnapshot (folder_restore_go.go:61-69). The record's own fields plus
/// the commit and the commit's own tree, which restore reads off the ref.
struct ShadowSnapshot {
    std::string head;
    std::string base;
    std::string index_tree;
    std::string taken;
    /// The record's "modes": path -> permission bits as text, sorted by path
    /// (encoding/json emits a map's keys sorted). Absent and null are refused
    /// (nil in Go); {} is an empty map; a non-string value is refused with
    /// Go's UnmarshalTypeError text (measured 2026-12-13, go1.27.1: a number
    /// under a path yields "json: cannot unmarshal number into Go struct
    /// field shadowSnapshot.modes.<path> of type string").
    std::vector<std::pair<std::string, std::string>> modes;
    /// nil in the record (absent or "modes": null) is refused
    bool modes_present = false;
    /// Git's shadowSnapshot.Commit: the ref's commit, json:"-"
    std::string commit;
    /// Git's shadowSnapshot.WTree: the commit's tree, json:"-"
    std::string w_tree;
    bool operator==(const ShadowSnapshot &) const = default;
};

/// The refusal for a shadow snapshot whose record names no modes, Go's
/// "shadow %s: its record names no modes". Single source of the sentence.
std::string restore_no_modes_reason(std::string_view commit);

/// readRestoreShadow's record check, over a shadow ref's `git cat-file commit`
/// body: git's header, a blank line, the subject line takeShadow writes
/// ("overlayfs-pipeline folder shadow <id>", folder_rechain_go.go:1257), a
/// blank line, then the record. Strings.SplitN(body, "\n\n", 3) puts the
/// header in part 0, the subject in part 1 and the record in part 2.
/// The body must split into three parts and the record must be a JSON object
/// carrying a non-null "modes", else the refusal "shadow <c>: its record does
/// not parse" or "shadow <c>: its record names no modes". The two extra
/// refusals read "shadow <c>: its record does not parse (<detail>)" where
/// DETAIL is this port's own text, NOT Go's: "json: not a JSON object" (Go
/// fails Unmarshal of a non-object with no such sentence) and the types
/// json_go cannot parse (Go's json text for a JSON syntax error, or its
/// number type errors for a fractional or out-of-range number). The modes
/// type error DOES carry Go's text. The record's other fields are read
/// leniently (a wrong type is the zero value); Go's Unmarshal would refuse
/// such a record. BODY is std::string, not a view (a view's substr(0, npos)
/// covers the whole text).
std::expected<ShadowSnapshot, RestoreRefusal> read_shadow_snapshot(std::string_view commit, const std::string &body);

/// The exit status of a restore job that refused (folder_restore_go.go:412):
/// the refusal's line on stderr and this status.
inline constexpr int kRestoreRefusalExit = 3;

/// Go's time.Time JSON text (encoding/json's MarshalJSON, time.RFC3339Nano)
/// of an instant in the zone OFFSET_SECONDS east of UTC: fractional seconds
/// to nanoseconds with trailing zeros dropped (no fraction when zero), "Z"
/// when the offset is zero and "+hh:mm"/"-hh:mm" otherwise. A persistRestore
/// writes this for since and next; for the gate's text Go uses
/// .UTC().Format(time.RFC3339), which is utc_rfc3339_seconds instead.
std::string restore_time_rfc3339(int64_t unix_sec, int32_t nanos, int32_t offset_seconds = 0);

/// Go's time.Time reading of TEXT, time.Parse(time.RFC3339, TEXT) and then
/// .Unix()/.Nanosecond() (and the parsed zone offset in *OFFSET_OUT when it is
/// non-null, which Go's time.Time keeps for a later MarshalJSON). The layout
/// is letter-exact (lowercase t or z is refused), accepts a fraction after the
/// seconds and a "+hh:mm" offset converted to UTC, and refuses what time.Date
/// refuses: a day the month does not have ("day out of range"), a second 60
/// ("second out of range", no leap-second clamp) and an offset minute over 59.
/// The error is one of two shapes: "time \"<t>\": cannot parse it" where Go
/// names the offending element (the element is not reproduced), or exactly
/// Go's "time \"<t>\": <what> out of range". The name is Go's; the wording of
/// the first shape is not.
std::expected<std::pair<int64_t, int32_t>, std::string>
parse_restore_time(std::string_view text, int32_t *offset_out = nullptr);

} // namespace ws

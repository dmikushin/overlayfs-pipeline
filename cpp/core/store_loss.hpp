// SPDX-License-Identifier: GPL-2.0-or-later
//
// Store-loss detection and the boot reset (port of internal/engine/storeloss.go
// writeStoreID, finishStoreID, resetBoot, recoverStore, appendLoss). The order
// is the Go order: a kill at any exported point leaves old or new bytes, and
// the next recover_store finishes that same loss without a second record.
//
// Not this slice: checkAdoption (storeKillPoint "adopt-recorded"), the restore
// and runtime supervisors, and measure's user_quota=required quotactl branch.
// recover_store's quota step is measure's default path (statfs of Root); a
// failure is logged and is not fatal, as in storeloss.go:384-388.

#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/journal.hpp"

namespace ws {

/// Go's lossMismatch / lossAdopted (storeloss.go). Field text is the on-disk
/// cause, not a label.
inline constexpr std::string_view kLossMismatch = "store id mismatch";
inline constexpr std::string_view kLossAdopted =
    "store adopted without an id; projects recorded up lacked their generation";

/// How many records the journal keeps. The oldest go (storeloss.go lossJournalKeep).
inline constexpr int kLossJournalKeep = 1000;

/// One line of state/store-losses.jsonl. Field order is the Go struct order.
/// adoption and observed_time are omitempty.
struct LossRecord {
    std::string time;
    std::string cause;
    std::string recorded_id;
    std::string store_id;
    std::vector<std::string> projects;
    std::string adoption;
    std::string observed_time;
    bool operator==(const LossRecord &) const = default;
};

std::string store_id_path(const Layout &layout);
std::string recorded_id_path(const Layout &layout);
std::string pending_id_path(const Layout &layout);
std::string boot_id_path(const Layout &layout);
std::string adopt_pending_path(const Layout &layout);
std::string loss_journal_path(const Layout &layout);

/// time.RFC3339 of a UTC Unix second, no fractional part: "2006-01-02T15:04:05Z".
std::string utc_rfc3339(int64_t unix_sec);

/// The boot id reset_boot compares against. Testhooks: BUILD_SNAPSHOTTER_TEST_BOOT_ID
/// when set (storeloss.go currentBootID). Release: /proc/sys/kernel/random/boot_id,
/// and the hook name is not in the binary.
std::expected<std::string, IoError> current_boot_id();

/// writeStoreID: pending, then Root/.store-id, then State/store-id, then remove
/// pending. Kill points storeid-pending and storeid-store (KILL_AT, as in Go's
/// killPoint, not STORE_KILL_AT).
std::expected<void, IoError> write_store_id(const Layout &layout);

/// finishStoreID: roll the recorded id forward when the store already has the
/// pending id; otherwise drop the pending file. A missing store id is a real
/// loss and is not rolled forward.
std::expected<void, IoError> finish_store_id(const Layout &layout);

/// resetBoot. The boot id is written last. A missing recorded boot id resets
/// nothing (holders may be alive). Kill points boot-reset and boot-id
/// (STORE_KILL_AT).
std::expected<void, IoError> reset_boot(const Layout &layout);

/// recoverStore through the id write. Kill points record, reset, quota, id
/// (STORE_KILL_AT), in that order, at Go's positions. Does not run checkAdoption.
std::expected<void, IoError> recover_store(const Layout &layout);

/// appendLoss: durable append (file fsync and directory fsync) after the
/// clock-step and the 1000-record rotation.
std::expected<void, IoError> append_loss(const Layout &layout, const LossRecord &rec);

/// readLosses. A line that does not parse is skipped. A missing file is an
/// empty list, not an error.
std::expected<std::vector<LossRecord>, IoError> read_losses(const Layout &layout);

/// Projects recorded up, name order. A record that does not parse as JSON, or
/// whose down field is true, is left out. The stored YAML file is not parsed
/// here: a record Go's parseProjectFile would reject is still listed when its
/// JSON loads and down is false. That gap is the project slice's.
std::vector<std::string> projects_up(const Layout &layout);

} // namespace ws

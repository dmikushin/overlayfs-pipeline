// SPDX-License-Identifier: GPL-2.0-or-later
//
// OverlaySeedFn on the snapshot store (internal/engine/overlay_base.go
// overlaySeed, the seed script overlayExtract). overlay_up calls the function
// fill_overlay_seed returns after it has published version N's tar, and
// writes <N>.seeded itself after a successful return.
//
// The tar is the one the engine already validated (validate_overlay_tar): a
// source is not extracted again, it is refused, so a member validate_overlay_tar
// would refuse never becomes a file.
//
// Nothing committed is left on any failure: the active snapshot is removed,
// both when its extraction or commit fails and when remove_active is clear
// because this function committed it and a later step (the stored usage, the
// extracted modes) failed.
//
// A committed snapshot under KEY is reused when <N>.seeded names SHA256_HEX,
// this tar's sha256 (Go's overlaySeededFrom); otherwise it is removed and
// seeded again (Go's overlaySeed). The seed writes no marker: overlay_up
// writes it after the seed returns.
//
// The version carries no parent, and its active snapshot is named
// "build-"+<32 lowercase hex>, as publication.go prepares every build's.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "core/overlay_base.hpp"
#include "core/snapstore.hpp"

namespace ws {

/// Mode of the target directory as Go's `mkdir -p` creates it.
inline constexpr unsigned kOverlaySeedDirMode = 0755;

/// Go's seed refuses a uid it cannot switch to when running as root: the
/// members belong to the build user (tar --no-same-owner), not to root.
inline constexpr unsigned kOverlaySeedOwner = 0;

/// OverlaySeedFn over STORE: N's tar from the overlay base of PROJECT, into
/// an active snapshot, committed under KEY. A failure names the version and
/// the project, as Go's messages do.
OverlaySeedFn fill_overlay_seed(SnapshotStore &store, const OverlayConfig &cfg, unsigned owner = kOverlaySeedOwner);

} // namespace ws

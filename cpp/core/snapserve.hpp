// SPDX-License-Identifier: GPL-2.0-or-later
//
// Plugin readiness listener: port of pluginListen in internal/engine/main.go.

#pragma once

#include <expected>
#include <functional>
#include <string>

#include "core/snapstore.hpp"
#include "sys/mod.hpp"

namespace ws {

struct SnapListener {
    ovl::sys::UniqueFd lock;
    ovl::sys::UniqueFd socket;
};

/// Takes the per-socket server lock and binds SOCKET. The socket directory must
/// already be a private directory owned by the effective uid. Once LOCK_EX|NB
/// succeeds, an extant socket path is a stale predecessor and is removed.
std::expected<SnapListener, std::string> plugin_listen(const std::string &socket);

/// Answers the Go readiness protocol on LISTENER until stop() returns true.
/// Each accepted connection is handled independently: only exact
/// "STAT readiness\n" receives "notfound\n" or "err\n".
std::expected<void, std::string> serve_readiness(int listener, SnapshotStore &store,
                                                 const std::function<bool()> &stop);

} // namespace ws

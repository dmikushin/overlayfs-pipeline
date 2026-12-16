// SPDX-License-Identifier: GPL-2.0-or-later
//
// Plugin readiness listener: port of pluginListen in internal/engine/main.go.

#pragma once

#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/audit.hpp"
#include "core/snapstore.hpp"
#include "sys/mod.hpp"

namespace ws {

struct SnapListener {
    ovl::sys::UniqueFd lock;
    ovl::sys::UniqueFd socket;
};

using ServeLog = std::function<void(Level, std::string_view, const std::vector<std::pair<std::string, std::string>> &)>;

/// Takes the per-socket server lock and binds SOCKET. The socket directory must
/// already be a private directory owned by the effective uid. Once LOCK_EX|NB
/// succeeds, an extant socket path is a stale predecessor and is removed.
std::expected<SnapListener, std::string> plugin_listen(const std::string &socket, const ServeLog &log = {});

/// Answers the Go readiness protocol on LISTENER until stop() returns true.
/// Each accepted connection is handled independently: only exact
/// "stat\n" receives "notfound\n" or "err\n".
std::expected<void, std::string> serve_readiness(int listener, std::shared_ptr<SnapshotStore> store,
                                                 const std::function<bool()> &stop);
std::expected<void, std::string> serve_readiness(int listener, SnapshotStore &store,
                                                 const std::function<bool()> &stop);

/// Go serve composition: take the plugin lock, open and clean the store under
/// its boot lock, then serve readiness requests until STOP returns true.
std::expected<void, std::string> serve_plugin(const std::string &root, const std::string &socket,
                                              std::string_view config_path,
                                              const std::function<bool()> &stop,
                                              const std::function<std::function<void()>(SnapshotStore &)> &start_maintenance = {},
                                              const ServeLog &log = {});

} // namespace ws

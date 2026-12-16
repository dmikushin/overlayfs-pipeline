// SPDX-License-Identifier: GPL-2.0-or-later
//
// Client side of the plugin readiness protocol in snapstore.go.

#pragma once

#include <cstdint>
#include <expected>
#include <string>

namespace ws {

/// Go dial(): stat SOCKET, send `stat\n`, then require `notfound\n` or `ok\n`.
/// TIMEOUT_SECONDS is Config.ReadonlyPluginTimeoutSeconds after Go's 0 -> 10
/// default. Errors are the command-facing Go wording.
std::expected<void, std::string> dial_snapshot_plugin(const std::string &socket, int64_t timeout_seconds);

} // namespace ws

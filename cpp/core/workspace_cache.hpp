// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <expected>
#include <string>
#include <string_view>

#include "core/atomic_write.hpp"

namespace ws {

std::expected<std::string, IoError> workspace_cache_path(std::string_view name);
std::expected<std::string, IoError> workspace_cache_create(std::string_view name, std::string_view socket);
std::expected<std::string, IoError> workspace_cache_rm(std::string_view name);
/// workspaceCacheSocket (workspace.go:285-313): the socket recorded for cache
/// NAME must still be the inode `cache create` recorded, at a path that
/// resolves to itself, and no control socket. WHERE is the caller's context
/// in Go's sentences (the container file for `up`, "bridge NAME" for the bridge).
std::expected<std::string, IoError> workspace_cache_socket(std::string_view name, std::string_view where);

} // namespace ws

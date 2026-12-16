// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <functional>
#include <memory>

#include "core/commands.hpp"
#include "core/snapserve.hpp"

namespace ws {

/// startStoreMaintenance: Go's 100 ms store-maintenance poll. Its owner stops
/// and joins it before the store it is associated with is destroyed.
class StoreMaintenance {
public:
    StoreMaintenance(const commands::EngineConfig &cfg, ServeLog log);
    ~StoreMaintenance();
    StoreMaintenance(const StoreMaintenance &) = delete;
    StoreMaintenance &operator=(const StoreMaintenance &) = delete;

    void start(const std::function<bool()> &stop);
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ws

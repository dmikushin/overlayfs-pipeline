// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <functional>
#include <memory>
#include <string>

namespace ws {

/// Daemon-owned `folder -op tick` scheduler (folder_shadow.go startFolderPass).
/// It runs once at start and subsequently after a 60-second tick or one
/// coalesced kick. The folder command body remains owned by the folder slice.
class FolderPass {
public:
    using Log = std::function<void(const std::string &, const std::string &, const std::string &)>;

    using Sync = std::function<void()>;

    FolderPass(std::string self, std::string config, std::string state, Log log, Sync sync = {});
    ~FolderPass();
    FolderPass(const FolderPass &) = delete;
    FolderPass &operator=(const FolderPass &) = delete;

    void start();
    void kick();
    void stop();
    void abandon();

private:
    void run();
    void one_pass();
    std::string self_;
    std::string config_;
    std::string state_;
    Log log_;
    Sync sync_;
    struct State;
    State *state_impl_;
};

} // namespace ws

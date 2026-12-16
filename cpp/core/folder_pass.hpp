// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <chrono>
#include <functional>
#include <memory>
#include <string>

namespace ws {

/// roundCancel (folder.go:1524): cmd.WaitDelay = folderJobCancelBound + 10 s,
/// and folderJobCancelBound is folderJobGrace 3 s + folderJobKillWait 2 s
/// (folder.go:1764-1766), so 15 s.
inline constexpr std::chrono::milliseconds kFolderPassWaitDelay{15000};

/// Daemon-owned `folder -op tick` scheduler (folder_shadow.go startFolderPass).
/// It runs once at start and subsequently after a 60-second tick or one
/// coalesced kick. The folder command body remains owned by the folder slice.
class FolderPass {
public:
    using Log = std::function<void(const std::string &, const std::string &, const std::string &)>;

    using Sync = std::function<void()>;

    /// WAIT_DELAY is Go's cmd.WaitDelay for the pass child (roundCancel,
    /// folder.go:1524); a test passes a short one to observe its expiry.
    FolderPass(std::string self, std::string config, std::string state, Log log, Sync sync = {},
               std::chrono::milliseconds wait_delay = kFolderPassWaitDelay);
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
    std::chrono::milliseconds wait_delay_;
    struct State;
    State *state_impl_;
};

} // namespace ws

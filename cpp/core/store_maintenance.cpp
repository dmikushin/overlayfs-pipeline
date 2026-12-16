// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/store_maintenance.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

#include "core/gc_sweep.hpp"
#include "core/path_util.hpp"

namespace ws {
namespace {

void touch(const std::string &path) {
    std::error_code ec;
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), ec);
    if (ec) {
        std::ofstream output(path);
    }
}

} // namespace

struct StoreMaintenance::Impl {
    commands::EngineConfig cfg;
    ServeLog log;
    std::thread worker;
    bool stopping = false;
    std::mutex mutex;

    Impl(const commands::EngineConfig &config, ServeLog logger) : cfg(config), log(std::move(logger)) {}
};

StoreMaintenance::StoreMaintenance(const commands::EngineConfig &cfg, ServeLog log)
    : impl_(std::make_unique<Impl>(cfg, std::move(log))) {}

StoreMaintenance::~StoreMaintenance() { stop(); }

void StoreMaintenance::start(const std::function<bool()> &stop_signal) {
    Impl &impl = *impl_;
    impl.worker = std::thread([&impl, stop_signal] {
        const auto interval = std::chrono::seconds(impl.cfg.maintenance_interval_seconds > 0 ?
                                                       impl.cfg.maintenance_interval_seconds : 300);
        auto last_attempt = std::chrono::system_clock::now();
        std::error_code stamp_error;
        const auto stamp = std::filesystem::last_write_time(join_path(impl.cfg.state, "maintenance.stamp"), stamp_error);
        if (!stamp_error) {
            last_attempt = std::chrono::file_clock::to_sys(stamp);
        }
        std::string pending;
        auto retry_at = std::chrono::system_clock::time_point{};
        auto backoff = std::chrono::seconds(1);
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            {
                std::lock_guard lock(impl.mutex);
                if (impl.stopping || stop_signal()) {
                    return;
                }
            }
            const std::string request = join_path(impl.cfg.state, "maintenance.request");
            std::error_code ec;
            if (std::filesystem::exists(request, ec)) {
                pending = "requested by admission";
                std::filesystem::remove(request, ec);
            } else if (pending.empty() && std::chrono::system_clock::now() - last_attempt >= interval) {
                pending = "periodic";
            }
            if (pending.empty() || std::chrono::system_clock::now() < retry_at) {
                continue;
            }
            const std::string reason = pending;
            last_attempt = std::chrono::system_clock::now();
            if (impl.log) {
                impl.log(Level::Info, "background maintenance", {{"reason", reason}});
            }
            GcSweepConfig sweep_cfg{impl.cfg.root, impl.cfg.state, impl.cfg.projects, impl.cfg.protect};
            const auto stop_at = std::chrono::system_clock::now() + std::chrono::seconds(impl.cfg.sweep_timeout_seconds);
            auto swept = gc_sweep(sweep_cfg, {}, true, false, stop_at, impl.cfg.sweep_timeout_seconds,
                                  std::chrono::milliseconds(impl.cfg.lock_timeout_seconds * 1000));
            if (!swept && swept.error().text.contains("not acquired within")) {
                if (impl.log) {
                    impl.log(Level::Warn, "sweep deferred: builds hold the lock",
                             {{"reason", reason}, {"retry_in_s", std::to_string(backoff.count())},
                              {"error", swept.error().to_string()}});
                }
                touch(join_path(impl.cfg.state, "maintenance.deferred"));
                retry_at = std::chrono::system_clock::now() + backoff;
                backoff = std::min(backoff * 2, interval);
            } else if (!swept && !swept.error().text.contains("sweep stopped after")) {
                if (impl.log) {
                    impl.log(Level::Warn, "automatic maintenance failed; the next round retries",
                             {{"error", swept.error().to_string()}});
                }
                pending.clear();
                backoff = std::chrono::seconds(1);
            } else {
                pending.clear();
                backoff = std::chrono::seconds(1);
            }
            touch(join_path(impl.cfg.state, "maintenance.ran"));
        }
    });
}

void StoreMaintenance::stop() {
    if (!impl_) {
        return;
    }
    {
        std::lock_guard lock(impl_->mutex);
        impl_->stopping = true;
    }
    if (impl_->worker.joinable()) {
        impl_->worker.join();
    }
}

} // namespace ws

// SPDX-License-Identifier: GPL-2.0-or-later
//
// Go-recorded admission rows: internal/engine/spaceloop.go's admissionKind and
// spaceLedger.admit under low-quota fixtures. The golden
// cpp/tests/goldens/space_admission_go.json is written by Go's own ledger
// through tests/record_space_admission.py (which copies internal/engine into
// scratch, never the repository's internal/); this test rebuilds each fixture
// with the C++ SpaceLedger hooks and compares every row.
//
// The fixture's missing free space comes from a fsView with Go's Quota fields
// (QuotaLimit < Size, Free = the remaining quota), and the fake steps change
// only the free value, exactly as the Go probe's fake measure does.

#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "core/json_go.hpp"
#include "core/space_ledger.hpp"
#include "core/space_loop.hpp"
#include "core/space_sample.hpp"
#include "server.hpp"
#include "support.hpp"

#ifndef WS_CPP_GOLDENS
#error "WS_CPP_GOLDENS: cpp/tests/goldens, the Go probe output"
#endif

namespace {

using ws::FsView;
using ws::ReclaimStep;
using ws::SpaceJob;
using ws::SpaceLedger;
using ws::SpaceLedgerHooks;
using ws::SpaceSample;

struct SampleSpec {
    std::vector<FsView> filesystems;
    uint64_t mem_headroom = 0;
    std::string mem_source;
    uint64_t mem_size = 0;
    double psi_mem = 0;
    int64_t fuse_mounts = 0;
    int64_t fuse_mount_max = 0;
};

struct StepSpec {
    std::string name;
    int64_t free_delta = 0;
    std::string error;
};

struct FixtureSpec {
    SampleSpec sample;
    uint64_t default_reserve = 0;
    bool has_folder_cap = false;
    uint64_t folder_cap = 0;
    uint64_t warm = 0;
    bool has_ceiling = false;
    uint64_t ceiling = 0;
    std::string ceiling_reason;
    std::string consumers;
    std::vector<StepSpec> steps;
};

uint64_t json_u64(const ws::json::Value &value) {
    if (value.kind() == ws::json::Value::Kind::Null) {
        return 0;
    }
    return std::stoull(value.number_text());
}

int64_t json_i64(const ws::json::Value &value) {
    if (value.kind() == ws::json::Value::Kind::Null) {
        return 0;
    }
    return std::stoll(value.number_text());
}

std::string json_str(const ws::json::Value &object, std::string_view key) {
    const ws::json::Value *field = object.field(key);
    return field != nullptr && field->kind() == ws::json::Value::Kind::String ? field->str() : std::string();
}

uint64_t json_field_u64(const ws::json::Value &object, std::string_view key) {
    const ws::json::Value *field = object.field(key);
    return field != nullptr ? json_u64(*field) : 0;
}

int64_t json_field_i64(const ws::json::Value &object, std::string_view key) {
    const ws::json::Value *field = object.field(key);
    return field != nullptr ? json_i64(*field) : 0;
}

bool json_field_bool(const ws::json::Value &object, std::string_view key) {
    const ws::json::Value *field = object.field(key);
    return field != nullptr && field->kind() == ws::json::Value::Kind::Bool && field->boolean();
}

SampleSpec parse_sample(const ws::json::Value &sample) {
    SampleSpec spec;
    if (const ws::json::Value *fs_list = sample.field("filesystems"); fs_list != nullptr && fs_list->is_array()) {
        for (const ws::json::Value &item : fs_list->array()) {
            FsView view;
            view.dev = json_field_u64(item, "dev");
            if (const ws::json::Value *paths = item.field("paths"); paths != nullptr && paths->is_array()) {
                for (const ws::json::Value &path : paths->array()) {
                    view.paths.push_back(path.str());
                }
            }
            view.size = json_field_u64(item, "size");
            view.free = json_field_u64(item, "free");
            view.inodes = json_field_u64(item, "inodes");
            view.free_inodes = json_field_u64(item, "free_inodes");
            view.quota = json_field_bool(item, "quota");
            view.quota_limit = json_field_u64(item, "quota_limit");
            view.quota_used = json_field_u64(item, "quota_used");
            view.error = json_str(item, "error");
            spec.filesystems.push_back(std::move(view));
        }
    }
    spec.mem_headroom = json_field_u64(sample, "mem_headroom");
    spec.mem_source = json_str(sample, "mem_source");
    spec.mem_size = json_field_u64(sample, "mem_size");
    if (const ws::json::Value *psi = sample.field("psi_mem"); psi != nullptr) {
        spec.psi_mem = std::stod(psi->number_text());
    }
    spec.fuse_mounts = json_field_i64(sample, "fuse_mounts");
    spec.fuse_mount_max = json_field_i64(sample, "fuse_mount_max");
    return spec;
}

FixtureSpec parse_fixture(const ws::json::Value &fixture) {
    FixtureSpec spec;
    if (const ws::json::Value *sample = fixture.field("sample"); sample != nullptr) {
        spec.sample = parse_sample(*sample);
    }
    spec.default_reserve = json_field_u64(fixture, "default_reserve");
    if (const ws::json::Value *cap = fixture.field("folder_cap"); cap != nullptr &&
        cap->kind() != ws::json::Value::Kind::Null) {
        spec.has_folder_cap = true;
        spec.folder_cap = json_u64(*cap);
    }
    spec.warm = json_field_u64(fixture, "warm");
    if (const ws::json::Value *ceiling = fixture.field("ceiling"); ceiling != nullptr &&
        ceiling->kind() != ws::json::Value::Kind::Null) {
        spec.has_ceiling = true;
        spec.ceiling = json_u64(*ceiling);
    }
    spec.ceiling_reason = json_str(fixture, "ceiling_reason");
    spec.consumers = json_str(fixture, "consumers");
    if (const ws::json::Value *steps = fixture.field("steps"); steps != nullptr && steps->is_array()) {
        for (const ws::json::Value &step : steps->array()) {
            spec.steps.push_back(StepSpec{json_str(step, "name"), json_field_i64(step, "free_delta"),
                                          json_str(step, "error")});
        }
    }
    return spec;
}

SpaceSample sample_of(const SampleSpec &spec, uint64_t free) {
    SpaceSample sample;
    sample.filesystems = spec.filesystems;
    if (!sample.filesystems.empty()) {
        sample.filesystems[0].free = free;
    }
    sample.mem_headroom = spec.mem_headroom;
    sample.mem_source = spec.mem_source;
    sample.mem_size = spec.mem_size;
    sample.psi_mem = spec.psi_mem;
    sample.fuse_mounts = spec.fuse_mounts;
    sample.fuse_mount_max = spec.fuse_mount_max;
    return sample;
}

struct MutableState {
    std::mutex mu;
    uint64_t free = 0;
    std::vector<std::string> order;
};

ws::json::Value result_value(const std::string &op, bool admitted, const std::string &error, uint64_t reserve,
                             const std::string &basis, const std::vector<std::string> &steps_run, int live,
                             int queue) {
    return ws::json::Value::object({
        {"op", ws::json::Value::string(op)},
        {"admitted", ws::json::Value::boolean(admitted)},
        {"error", ws::json::Value::string(error)},
        {"reserve", ws::json::Value::number(std::to_string(reserve))},
        {"basis", ws::json::Value::string(basis)},
        {"steps_run", ws::json::Value::strings(steps_run)},
        {"live", ws::json::Value::integer(live)},
        {"queue", ws::json::Value::integer(queue)},
    });
}

std::vector<ws::json::Value> run_scenario(const ws::json::Value &scenario) {
    const FixtureSpec spec = parse_fixture(*scenario.field("fixture"));
    auto state = std::make_shared<MutableState>();
    if (!spec.sample.filesystems.empty()) {
        state->free = spec.sample.filesystems[0].free;
    }
    SpaceLedgerHooks hooks;
    auto sample_spec = std::make_shared<SampleSpec>(spec.sample);
    hooks.measure = [state, sample_spec] {
        std::scoped_lock lock(state->mu);
        return sample_of(*sample_spec, state->free);
    };
    hooks.dev_of = [](std::string_view, const std::string &) -> uint64_t { return 1; };
    hooks.warm = [warm = spec.warm](std::string_view, const std::string &) -> uint64_t { return warm; };
    if (spec.has_folder_cap) {
        hooks.folder_cap = [cap = spec.folder_cap](const std::string &) -> uint64_t { return cap; };
    }
    if (spec.has_ceiling) {
        hooks.ceiling = [ceiling = spec.ceiling, reason = spec.ceiling_reason](
                            std::string_view, const std::string &) -> std::pair<uint64_t, std::string> {
            return {ceiling, reason};
        };
    }
    if (!spec.consumers.empty()) {
        hooks.consumers = [consumers = spec.consumers](const FsView &, bool) -> std::string { return consumers; };
    }
    hooks.default_reserve = spec.default_reserve;
    for (const StepSpec &step : spec.steps) {
        hooks.steps.push_back(ReclaimStep{step.name, [state, step](const ws::CancelContext *) -> std::string {
            std::scoped_lock lock(state->mu);
            state->free = static_cast<uint64_t>(static_cast<int64_t>(state->free) + step.free_delta);
            state->order.push_back(step.name);
            return step.error;
        }});
    }
    SpaceLedger ledger(std::move(hooks));
    std::atomic<bool> stop{false};
    std::thread driver([&] {
        while (!stop.load()) {
            if (!ledger.wait_kick(&stop)) {
                break;
            }
            if (stop.load()) {
                break;
            }
            ledger.episode(nullptr);
        }
    });
    auto order_size = [&state] {
        std::scoped_lock lock(state->mu);
        return state->order.size();
    };
    auto steps_since = [&state](std::size_t since) {
        std::scoped_lock lock(state->mu);
        return std::vector<std::string>(state->order.begin() + static_cast<std::ptrdiff_t>(since), state->order.end());
    };
    std::vector<SpaceJob> admitted;
    std::vector<ws::json::Value> results;
    for (const ws::json::Value &action : scenario.field("actions")->array()) {
        const std::size_t before = order_size();
        const std::string op = json_str(action, "op");
        bool admitted_ok = false;
        std::string error;
        uint64_t reserve = 0;
        std::string basis;
        int live = 0;
        int queue = 0;
        if (op == "admit") {
            auto result = ledger.admit(nullptr, json_str(action, "kind"), json_str(action, "project"),
                                       json_str(action, "key"));
            if (result) {
                admitted_ok = true;
                reserve = result->reserve;
                basis = result->basis;
                admitted.push_back(*result);
            } else {
                error = result.error();
            }
        } else if (op == "folder_created") {
            const int job = static_cast<int>(json_field_i64(action, "job"));
            ledger.folder_created(admitted.at(static_cast<std::size_t>(job)), json_field_bool(action, "ok"));
        } else if (op == "drop_folder") {
            ledger.drop_folder(json_str(action, "key"));
        }
        const ws::SpaceLedgerSnapshot snap = ledger.snapshot();
        live = static_cast<int>(snap.state.live.size());
        queue = static_cast<int>(snap.state.queue.size());
        results.push_back(result_value(op, admitted_ok, error, reserve, basis, steps_since(before), live, queue));
    }
    stop.store(true);
    ledger.kick();
    driver.join();
    return results;
}

bool result_equal(const ws::json::Value &got, const ws::json::Value &want) {
    if (json_str(got, "op") != json_str(want, "op")) return false;
    if (json_field_bool(got, "admitted") != json_field_bool(want, "admitted")) return false;
    if (json_str(got, "error") != json_str(want, "error")) return false;
    if (json_field_u64(got, "reserve") != json_field_u64(want, "reserve")) return false;
    if (json_str(got, "basis") != json_str(want, "basis")) return false;
    if (json_field_i64(got, "live") != json_field_i64(want, "live")) return false;
    if (json_field_i64(got, "queue") != json_field_i64(want, "queue")) return false;
    const ws::json::Value *got_steps = got.field("steps_run");
    const ws::json::Value *want_steps = want.field("steps_run");
    const std::size_t got_n = got_steps != nullptr && got_steps->is_array() ? got_steps->array().size() : 0;
    const std::size_t want_n = want_steps != nullptr && want_steps->is_array() ? want_steps->array().size() : 0;
    if (got_n != want_n) return false;
    for (std::size_t i = 0; i < got_n; ++i) {
        if (got_steps->array()[i].str() != want_steps->array()[i].str()) return false;
    }
    return true;
}

std::string float_g_text(double value) {
    char buf[64];
    const auto [end, error] = std::to_chars(buf, buf + sizeof buf, value, std::chars_format::general);
    return error == std::errc{} ? std::string(buf, end) : std::to_string(value);
}

ws::json::Value run_episode(const ws::json::Value &row) {
    const FixtureSpec spec = parse_fixture(*row.field("fixture"));
    auto state = std::make_shared<MutableState>();
    if (!spec.sample.filesystems.empty()) {
        state->free = spec.sample.filesystems[0].free;
    }
    struct LogCapture {
        std::mutex mu;
        std::vector<ws::json::Value> records;
    };
    auto capture = std::make_shared<LogCapture>();
    SpaceLedgerHooks hooks;
    auto sample_spec = std::make_shared<SampleSpec>(spec.sample);
    hooks.measure = [state, sample_spec] {
        std::scoped_lock lock(state->mu);
        return sample_of(*sample_spec, state->free);
    };
    hooks.dev_of = [](std::string_view, const std::string &) -> uint64_t { return 1; };
    hooks.warm = [warm = spec.warm](std::string_view, const std::string &) -> uint64_t { return warm; };
    hooks.default_reserve = spec.default_reserve;
    hooks.log = [capture](std::string_view level, std::string_view message,
                          const std::vector<std::pair<std::string, std::string>> &attrs) {
        std::vector<ws::json::Value> attr_values;
        for (const auto &[key, value] : attrs) {
            attr_values.push_back(ws::json::Value::object({
                {"key", ws::json::Value::string(key)},
                {"value", ws::json::Value::string(value)},
            }));
        }
        ws::json::Value record = ws::json::Value::object({
            {"level", ws::json::Value::string(std::string(level))},
            {"message", ws::json::Value::string(std::string(message))},
            {"attrs", ws::json::Value::array(std::move(attr_values))},
        });
        std::scoped_lock lock(capture->mu);
        capture->records.push_back(std::move(record));
    };
    for (const StepSpec &step : spec.steps) {
        hooks.steps.push_back(ReclaimStep{step.name, [state, step](const ws::CancelContext *) -> std::string {
            std::scoped_lock lock(state->mu);
            state->free = static_cast<uint64_t>(static_cast<int64_t>(state->free) + step.free_delta);
            state->order.push_back(step.name);
            return step.error;
        }});
    }
    SpaceLedger ledger(std::move(hooks));
    std::atomic<bool> cancelled{false};
    ws::CancelContext cancel_ctx;
    const ws::CancelContext *ctx = nullptr;
    if (json_field_bool(row, "cancel")) {
        cancelled.store(true);
        cancel_ctx.cancelled = &cancelled;
        ctx = &cancel_ctx;
    }
    ledger.episode(ctx);
    const ws::SpaceLedgerSnapshot snap = ledger.snapshot();
    std::vector<std::string> order;
    {
        std::scoped_lock lock(state->mu);
        order = state->order;
    }
    std::vector<ws::json::Value> logs;
    {
        std::scoped_lock lock(capture->mu);
        logs = capture->records;
    }
    const std::uint64_t sample_free =
        snap.state.sample.filesystems.empty() ? 0 : snap.state.sample.filesystems.front().free;
    return ws::json::Value::object({
        {"steps_run", ws::json::Value::strings(order)},
        {"logs", ws::json::Value::array(std::move(logs))},
        {"episodes", ws::json::Value::number(std::to_string(snap.episodes))},
        {"episode_starts", ws::json::Value::number(std::to_string(snap.episode_starts))},
        {"exhausted_seq", ws::json::Value::number(std::to_string(snap.exhausted_seq))},
        {"running", ws::json::Value::boolean(snap.running)},
        {"healthy", ws::json::Value::boolean(snap.state.healthy(snap.state.sample))},
        {"sample_free", ws::json::Value::number(std::to_string(sample_free))},
        {"sample_mem_headroom", ws::json::Value::number(std::to_string(snap.state.sample.mem_headroom))},
        {"sample_psi_mem", ws::json::Value::string(float_g_text(snap.state.sample.psi_mem))},
    });
}

ws::json::Value episode_result_value(const ws::SpaceLedgerSnapshot &snap, const std::vector<std::string> &order,
                                     const std::vector<ws::json::Value> &logs) {
    const std::uint64_t sample_free =
        snap.state.sample.filesystems.empty() ? 0 : snap.state.sample.filesystems.front().free;
    return ws::json::Value::object({
        {"steps_run", ws::json::Value::strings(order)},
        {"logs", ws::json::Value::array(logs)},
        {"episodes", ws::json::Value::number(std::to_string(snap.episodes))},
        {"episode_starts", ws::json::Value::number(std::to_string(snap.episode_starts))},
        {"exhausted_seq", ws::json::Value::number(std::to_string(snap.exhausted_seq))},
        {"running", ws::json::Value::boolean(snap.running)},
        {"healthy", ws::json::Value::boolean(snap.state.healthy(snap.state.sample))},
        {"sample_free", ws::json::Value::number(std::to_string(sample_free))},
        {"sample_mem_headroom", ws::json::Value::number(std::to_string(snap.state.sample.mem_headroom))},
        {"sample_psi_mem", ws::json::Value::string(float_g_text(snap.state.sample.psi_mem))},
    });
}

ws::json::Value run_trigger(const ws::json::Value &row, const ws::json::Value &want, bool *fast) {
    const FixtureSpec spec = parse_fixture(*row.field("fixture"));
    auto state = std::make_shared<MutableState>();
    FsView base_fs;
    if (!spec.sample.filesystems.empty()) {
        state->free = spec.sample.filesystems[0].free;
        base_fs = spec.sample.filesystems[0];
    }
    ws::Sampler sampler = ws::Sampler::on_this_host();
    sampler.paths.proc_meminfo = "/sp2-nonexistent/meminfo";
    sampler.paths.proc_pressure_dir = "/sp2-nonexistent/pressure";
    sampler.paths.proc_self_cgroup = "/sp2-nonexistent/cgroup";
    sampler.paths.proc_self_fd = "/sp2-nonexistent/fd";
    sampler.paths.proc_self_mountinfo = "/sp2-nonexistent/mountinfo";
    sampler.paths.fuse_conf = "/sp2-nonexistent/fuse.conf";
    sampler.clock = [] { return int64_t{1737000000}; };
    const uint64_t dev = base_fs.dev == 0 ? uint64_t{1} : base_fs.dev;
    sampler.stat_device = [dev](std::string_view) -> std::optional<uint64_t> { return dev; };
    std::atomic<int> statfs_calls{0};
    sampler.statfs = [state, base_fs, &statfs_calls](std::string_view) {
        statfs_calls.fetch_add(1);
        std::scoped_lock lock(state->mu);
        ws::FsView view = base_fs;
        view.free = state->free;
        return view;
    };
    struct LogCapture {
        std::mutex mu;
        std::condition_variable cv;
        std::vector<ws::json::Value> records;
        bool finished = false;
    };
    auto capture = std::make_shared<LogCapture>();
    ws::SpaceLoopInputs inputs;
    inputs.engine_paths = base_fs.paths.empty() ? std::vector<std::string>{"/fake/store"} : base_fs.paths;
    inputs.root = inputs.engine_paths.front();
    inputs.quota.user_quota = "off";
    inputs.folder_state_dir = "/sp2-nonexistent/folders";
    inputs.default_reserve = spec.default_reserve;
    for (const StepSpec &step : spec.steps) {
        inputs.steps.push_back(ws::ReclaimStep{
            step.name, [state, step](const ws::CancelContext *) -> std::string {
                std::scoped_lock lock(state->mu);
                state->free = static_cast<uint64_t>(static_cast<int64_t>(state->free) + step.free_delta);
                state->order.push_back(step.name);
                return step.error;
            }});
    }
    inputs.log = [capture](std::string_view level, std::string_view message,
                           const std::vector<std::pair<std::string, std::string>> &attrs) {
        std::vector<ws::json::Value> attr_values;
        for (const auto &[key, value] : attrs) {
            attr_values.push_back(ws::json::Value::object({
                {"key", ws::json::Value::string(key)},
                {"value", ws::json::Value::string(value)},
            }));
        }
        ws::json::Value record = ws::json::Value::object({
            {"level", ws::json::Value::string(std::string(level))},
            {"message", ws::json::Value::string(std::string(message))},
            {"attrs", ws::json::Value::array(std::move(attr_values))},
        });
        {
            std::scoped_lock lock(capture->mu);
            capture->records.push_back(std::move(record));
            if (message == "reclaim finished") {
                capture->finished = true;
            }
        }
        capture->cv.notify_all();
    };
    ws::SpaceLoopState loop_state = ws::space_loop_start(inputs, sampler);
    ws::SpaceLoopRunner runner(std::move(loop_state), inputs, sampler, "");
    runner.start();
    const auto began = std::chrono::steady_clock::now();
    runner.kick();
    const auto deadline = began + std::chrono::seconds(3);
    if (json_field_i64(want, "episodes") > 0) {
        std::unique_lock lock(capture->mu);
        const bool ok = capture->cv.wait_until(lock, deadline, [&] { return capture->finished; });
        EXPECT_TRUE(ok) << "kick did not run the reclaim episode within 3 s";
    } else {
        while (statfs_calls.load() == 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (;;) {
            const ws::SpaceLedgerSnapshot snap = runner.snapshot();
            if (!snap.state.sample.filesystems.empty() || std::chrono::steady_clock::now() >= deadline) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    *fast = std::chrono::steady_clock::now() - began < std::chrono::seconds(2);
    runner.stop();
    const ws::SpaceLedgerSnapshot snap = runner.snapshot();
    std::vector<std::string> order;
    {
        std::scoped_lock lock(state->mu);
        order = state->order;
    }
    std::vector<ws::json::Value> logs;
    {
        std::scoped_lock lock(capture->mu);
        logs = capture->records;
    }
    return episode_result_value(snap, order, logs);
}

bool write_file_text(const std::string &path, const std::string &text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    return static_cast<bool>(out);
}

bool write_proc_text(const char *path, const std::string &text) {
    const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const bool wrote = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
    ::close(fd);
    return wrote;
}

bool enter_tmpfs_store(const std::string &store, std::string *why) {
    const uid_t host_uid = ::getuid();
    const gid_t host_gid = ::getgid();
    if (::unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0 ||
        !write_proc_text("/proc/self/setgroups", "deny\n") ||
        !write_proc_text("/proc/self/uid_map",
                         std::to_string(host_uid) + " " + std::to_string(host_uid) + " 1\n") ||
        !write_proc_text("/proc/self/gid_map",
                         std::to_string(host_gid) + " " + std::to_string(host_gid) + " 1\n") ||
        ::mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0 ||
        ::mount("tmpfs", store.c_str(), "tmpfs", 0, "size=8m,mode=0700") != 0 ||
        ::setresgid(host_gid, host_gid, host_gid) != 0 ||
        ::setresuid(host_uid, host_uid, host_uid) != 0) {
        *why = std::strerror(errno);
        return false;
    }
    return true;
}

std::string daemon_fixture_config(const std::string &d) {
    auto str = [](std::string value) { return ws::json::Value::string(std::move(value)); };
    return ws::json::Value::object({
        {"root", str(d + "/store")},
        {"socket", str(d + "/s/plugin.sock")},
        {"control", str(d + "/s/control.sock")},
        {"state", str(d + "/state")},
        {"view", str(d + "/view")},
        {"projects", str(d + "/projects")},
        {"project_paths", ws::json::Value::strings({d})},
        {"log_file", str(d + "/logs/audit.jsonl")},
        {"log_max_bytes", ws::json::Value::integer(1 << 20)},
        {"log_keep", ws::json::Value::integer(1)},
        {"checkpoint_depth", ws::json::Value::integer(2)},
        {"maintenance_every", ws::json::Value::integer(1)},
        {"maintenance_min_interval_seconds", ws::json::Value::integer(3600)},
        {"maintenance_interval_seconds", ws::json::Value::integer(3600)},
        {"lock_timeout_seconds", ws::json::Value::integer(5)},
        {"publication_wait_seconds", ws::json::Value::integer(5)},
        {"sweep_timeout_seconds", ws::json::Value::integer(5)},
        {"reap_interval_seconds", ws::json::Value::integer(3600)},
        {"request_timeout_seconds", ws::json::Value::integer(5)},
        {"cleanup_timeout_seconds", ws::json::Value::integer(1)},
        {"max_clients", ws::json::Value::integer(8)},
        {"user_quota", str("off")},
        {"min_free_bytes", ws::json::Value::integer(0)},
        {"max_backend_bytes", ws::json::Value::integer(0)},
        {"readonly_plugin_timeout_seconds", ws::json::Value::integer(2)},
    }).dump() + "\n";
}

std::string normalize_root_path(std::string text, const std::string &root) {
    for (std::size_t at = 0; (at = text.find(root, at)) != std::string::npos;) {
        text.replace(at, root.size(), "<root>");
        at += std::string_view("<root>").size() - 1;
    }
    return text;
}

bool run_daemon_refusal(const std::string &root, const std::vector<std::string> &request_argv,
                        ws::json::Value *out, std::string *why) {
    std::error_code ec;
    for (const char *sub : {"store", "state/folders", "view", "projects", "src/alpha", "logs"}) {
        std::filesystem::create_directories(root + "/" + sub, ec);
    }
    if (!ws::test::make_socket_dir(root + "/s")) {
        *why = "create socket directory";
        return false;
    }
    const std::string config = root + "/config.json";
    if (!write_file_text(config, daemon_fixture_config(root))) {
        *why = "write config";
        return false;
    }
    const std::string project_file = "version: 1\nproject: alpha\npath: " + root + "/src/alpha\n";
    const std::string record = ws::json::Value::object({
        {"file", ws::json::Value::string(project_file)},
        {"epoch", ws::json::Value::integer(1)},
        {"down", ws::json::Value::boolean(true)},
    }).dump() + "\n";
    if (!write_file_text(root + "/projects/alpha.json", record)) {
        *why = "write project";
        return false;
    }
    int result_pipe[2]{};
    if (::pipe2(result_pipe, O_CLOEXEC) != 0) {
        *why = std::string("pipe2: ") + std::strerror(errno);
        return false;
    }
    const pid_t parent = ::getpid();
    const pid_t child = ::fork();
    if (child < 0) {
        ::close(result_pipe[0]);
        ::close(result_pipe[1]);
        *why = std::string("fork: ") + std::strerror(errno);
        return false;
    }
    if (child == 0) {
        ::close(result_pipe[0]);
        std::string failure;
        if (!ws::test::set_parent_death_signal(SIGKILL) || ::getppid() != parent) {
            failure = "parent gone";
        } else if (!enter_tmpfs_store(root + "/store", &failure)) {
            failure = "namespace setup: " + failure;
        } else {
            ws::Server server(root);
            if (!server.start(config)) {
                failure = "server start: " + server.log();
            } else {
                const ws::Reply reply = server.request(request_argv);
                if (!reply.fail.empty()) {
                    failure = "request: " + reply.fail;
                } else {
                    failure = ws::json::Value::object({
                        {"exit", ws::json::Value::integer(reply.exit)},
                        {"error", ws::json::Value::string(normalize_root_path(reply.error_text, root))},
                    }).dump();
                }
                server.stop();
            }
        }
        (void)::write(result_pipe[1], failure.data(), failure.size());
        ::_exit(failure.starts_with('{') ? 0 : 1);
    }
    ::close(result_pipe[1]);
    std::string result;
    char buffer[4096];
    for (ssize_t got = 0; (got = ::read(result_pipe[0], buffer, sizeof buffer)) > 0;) {
        result.append(buffer, static_cast<std::size_t>(got));
    }
    ::close(result_pipe[0]);
    int status = 0;
    ::waitpid(child, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        *why = result.empty() ? "child failed" : result;
        return false;
    }
    const auto parsed = ws::json::parse(result);
    if (!parsed || !parsed->is_object()) {
        *why = "bad result: " + result;
        return false;
    }
    *out = *parsed;
    return true;
}

class PathGuard {
  public:
    explicit PathGuard(const std::string &prepend) {
        if (const char *old = ::getenv("PATH")) {
            old_ = old;
            had_ = true;
        }
        const std::string value = prepend + ":" + old_;
        ::setenv("PATH", value.c_str(), 1);
    }
    ~PathGuard() {
        if (had_) {
            ::setenv("PATH", old_.c_str(), 1);
        } else {
            ::unsetenv("PATH");
        }
    }
    PathGuard(const PathGuard &) = delete;
    PathGuard &operator=(const PathGuard &) = delete;

  private:
    std::string old_;
    bool had_ = false;
};

bool status_folder_jobs(ws::Server &server, std::vector<ws::json::Value> *jobs, std::string *why) {
    const ws::Reply reply = server.request({"status", "-json"});
    if (!reply.fail.empty() || reply.exit != 0) {
        *why = "status: " + reply.fail + " exit=" + std::to_string(reply.exit) + " " + reply.stderr_text;
        return false;
    }
    const auto parsed = ws::json::parse(reply.stdout_text);
    if (!parsed || !parsed->is_object()) {
        *why = "status json: " + reply.stdout_text;
        return false;
    }
    std::vector<ws::json::Value> out;
    const ws::json::Value *space = parsed->field("space");
    const ws::json::Value *list = space != nullptr ? space->field("jobs") : nullptr;
    if (list != nullptr && list->is_array()) {
        for (const ws::json::Value &job : list->array()) {
            if (json_str(job, "Kind") != "folder") {
                continue;
            }
            out.push_back(ws::json::Value::object({
                {"Kind", ws::json::Value::string(json_str(job, "Kind"))},
                {"Project", ws::json::Value::string(json_str(job, "Project"))},
                {"Key", ws::json::Value::string(json_str(job, "Key"))},
                {"Basis", ws::json::Value::string(json_str(job, "Basis"))},
                {"Booked", ws::json::Value::number(std::to_string(json_field_u64(job, "Booked")))},
                {"Admitted", ws::json::Value::boolean(json_field_bool(job, "Admitted"))},
            }));
        }
    }
    std::sort(out.begin(), out.end(), [](const ws::json::Value &a, const ws::json::Value &b) {
        const auto ka = std::make_pair(json_str(a, "Key"), json_str(a, "Basis"));
        const auto kb = std::make_pair(json_str(b, "Key"), json_str(b, "Basis"));
        return ka < kb;
    });
    *jobs = std::move(out);
    return true;
}

bool run_daemon_release(const std::string &root, const std::vector<std::string> &request_argv,
                        ws::json::Value *out, std::string *why) {
    std::error_code ec;
    for (const char *sub : {"store", "state/folders", "view", "projects", "src/alpha", "logs",
                            "folders/f1", "folders/f1/mount", "fakebin"}) {
        std::filesystem::create_directories(root + "/" + sub, ec);
    }
    if (!ws::test::make_socket_dir(root + "/s")) {
        *why = "create socket directory";
        return false;
    }
    const std::string config = root + "/config.json";
    if (!write_file_text(config, daemon_fixture_config(root))) {
        *why = "write config";
        return false;
    }
    const std::string project_file = "version: 1\nproject: alpha\npath: " + root + "/src/alpha\n";
    const std::string project = ws::json::Value::object({
        {"file", ws::json::Value::string(project_file)},
        {"epoch", ws::json::Value::integer(1)},
        {"down", ws::json::Value::boolean(true)},
    }).dump() + "\n";
    if (!write_file_text(root + "/projects/alpha.json", project)) {
        *why = "write project";
        return false;
    }
    const std::string folder = ws::json::Value::object({
        {"id", ws::json::Value::string("f1")},
        {"project", ws::json::Value::string("alpha")},
        {"owner_uid", ws::json::Value::integer(static_cast<int64_t>(::getuid()))},
        {"owner_gid", ws::json::Value::integer(static_cast<int64_t>(::getegid()))},
        {"kind", ws::json::Value::string("overlay")},
        {"generation", ws::json::Value::string("")},
        {"lowers", ws::json::Value::strings({})},
        {"view", ws::json::Value::string("")},
        {"views", ws::json::Value::integer(0)},
        {"mount", ws::json::Value::string(root + "/folders/f1/mount")},
        {"parent", ws::json::Value::string("")},
        {"path_in_container", ws::json::Value::string("/w")},
        {"store", ws::json::Value::string(root + "/folders/f1")},
        {"max_upper_bytes", ws::json::Value::integer(8 << 20)},
        {"trash_max_bytes", ws::json::Value::integer(0)},
        {"created", ws::json::Value::string("2026-12-16T00:00:00Z")},
        {"git", ws::json::Value::null()},
    }).dump() + "\n";
    if (!write_file_text(root + "/state/folders/f1.json", folder)) {
        *why = "write folder";
        return false;
    }
    const std::string shim = root + "/fakebin/systemd-run";
    if (!write_file_text(shim, "#!/bin/sh\nexit 0\n") || ::chmod(shim.c_str(), 0755) != 0) {
        *why = "write systemd-run shim";
        return false;
    }
    PathGuard path_guard(root + "/fakebin");
    ws::Server server(root);
    if (!server.start(config)) {
        *why = "server start: " + server.log();
        return false;
    }
    std::vector<ws::json::Value> before;
    std::vector<ws::json::Value> after;
    if (!status_folder_jobs(server, &before, why)) {
        server.stop();
        return false;
    }
    const ws::Reply reply = server.request(request_argv);
    if (!reply.fail.empty()) {
        *why = "request: " + reply.fail;
        server.stop();
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        if (!status_folder_jobs(server, &after, why)) {
            server.stop();
            return false;
        }
        if (after.empty() || std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    server.stop();
    *out = ws::json::Value::object({
        {"exit", ws::json::Value::integer(reply.exit)},
        {"stdout", ws::json::Value::string(reply.stdout_text)},
        {"before_jobs", ws::json::Value::array(std::move(before))},
        {"after_jobs", ws::json::Value::array(std::move(after))},
    });
    return true;
}

struct BackoffLogs {
    std::mutex mu;
    std::condition_variable cv;
    std::vector<ws::json::Value> records;
    int finished = 0;
};

ws::json::Value backoff_result_value(const ws::SpaceLedgerSnapshot &snap, const std::vector<std::string> &order,
                                     const std::vector<ws::json::Value> &logs, int admitted, int refused,
                                     const std::string &refusal, int episodes_after_idle) {
    const std::uint64_t sample_free =
        snap.state.sample.filesystems.empty() ? 0 : snap.state.sample.filesystems.front().free;
    return ws::json::Value::object({
        {"admitted", ws::json::Value::integer(admitted)},
        {"refused", ws::json::Value::integer(refused)},
        {"refusal", ws::json::Value::string(refusal)},
        {"steps_run", ws::json::Value::strings(order)},
        {"logs", ws::json::Value::array(logs)},
        {"episodes", ws::json::Value::number(std::to_string(snap.episodes))},
        {"episode_starts", ws::json::Value::number(std::to_string(snap.episode_starts))},
        {"exhausted_seq", ws::json::Value::number(std::to_string(snap.exhausted_seq))},
        {"throttled", ws::json::Value::boolean(snap.throttled)},
        {"admitted_at", ws::json::Value::integer(static_cast<int64_t>(snap.admitted_at))},
        {"live", ws::json::Value::integer(static_cast<int64_t>(snap.state.live.size()))},
        {"queue", ws::json::Value::integer(static_cast<int64_t>(snap.state.queue.size()))},
        {"healthy", ws::json::Value::boolean(snap.state.healthy(snap.state.sample))},
        {"sample_free", ws::json::Value::number(std::to_string(sample_free))},
        {"episodes_after_idle_tick", ws::json::Value::integer(episodes_after_idle)},
    });
}

ws::json::Value make_log_record(std::string_view level, std::string_view message,
                                const std::vector<std::pair<std::string, std::string>> &attrs) {
    std::vector<ws::json::Value> attr_values;
    for (const auto &[key, value] : attrs) {
        attr_values.push_back(ws::json::Value::object({
            {"key", ws::json::Value::string(key)},
            {"value", ws::json::Value::string(value)},
        }));
    }
    return ws::json::Value::object({
        {"level", ws::json::Value::string(std::string(level))},
        {"message", ws::json::Value::string(std::string(message))},
        {"attrs", ws::json::Value::array(std::move(attr_values))},
    });
}

void backoff_log(BackoffLogs &capture, std::string_view level, std::string_view message,
                 const std::vector<std::pair<std::string, std::string>> &attrs) {
    ws::json::Value record = make_log_record(level, message, attrs);
    {
        std::scoped_lock lock(capture.mu);
        capture.records.push_back(std::move(record));
        if (message == "reclaim finished") {
            capture.finished++;
        }
    }
    capture.cv.notify_all();
}

bool wait_backoff_finished(BackoffLogs &capture, int want, std::chrono::seconds timeout) {
    std::unique_lock lock(capture.mu);
    return capture.cv.wait_for(lock, timeout, [&] { return capture.finished >= want; });
}

void fill_ledger_hooks(const FixtureSpec &spec, const std::shared_ptr<MutableState> &state,
                       const std::shared_ptr<BackoffLogs> &capture, SpaceLedgerHooks &hooks) {
    auto sample_spec = std::make_shared<SampleSpec>(spec.sample);
    hooks.measure = [state, sample_spec] {
        std::scoped_lock lock(state->mu);
        return sample_of(*sample_spec, state->free);
    };
    hooks.dev_of = [](std::string_view, const std::string &) -> uint64_t { return 1; };
    hooks.warm = [warm = spec.warm](std::string_view, const std::string &) -> uint64_t { return warm; };
    hooks.default_reserve = spec.default_reserve;
    if (spec.has_folder_cap) {
        hooks.folder_cap = [cap = spec.folder_cap](const std::string &) -> uint64_t { return cap; };
    }
    if (spec.has_ceiling) {
        hooks.ceiling = [ceiling = spec.ceiling, reason = spec.ceiling_reason](
                            std::string_view, const std::string &) -> std::pair<uint64_t, std::string> {
            return {ceiling, reason};
        };
    }
    if (!spec.consumers.empty()) {
        hooks.consumers = [consumers = spec.consumers](const FsView &, bool) -> std::string { return consumers; };
    }
    hooks.log = [capture](std::string_view level, std::string_view message,
                          const std::vector<std::pair<std::string, std::string>> &attrs) {
        backoff_log(*capture, level, message, attrs);
    };
    for (const StepSpec &step : spec.steps) {
        hooks.steps.push_back(ReclaimStep{step.name, [state, step](const ws::CancelContext *) -> std::string {
            std::scoped_lock lock(state->mu);
            state->free = static_cast<uint64_t>(static_cast<int64_t>(state->free) + step.free_delta);
            state->order.push_back(step.name);
            return step.error;
        }});
    }
}

ws::json::Value run_backoff(const ws::json::Value &row) {
    const std::string mode = json_str(row, "mode");
    const FixtureSpec spec = parse_fixture(*row.field("fixture"));
    auto state = std::make_shared<MutableState>();
    if (!spec.sample.filesystems.empty()) {
        state->free = spec.sample.filesystems[0].free;
    }
    auto capture = std::make_shared<BackoffLogs>();
    if (mode == "refuse" || mode == "throttle") {
        SpaceLedgerHooks hooks;
        fill_ledger_hooks(spec, state, capture, hooks);
        SpaceLedger ledger(std::move(hooks));
        if (mode == "refuse") {
            std::atomic<bool> stop{false};
            std::thread driver([&] {
                while (!stop.load()) {
                    if (!ledger.wait_kick(&stop) || stop.load()) break;
                    ledger.episode(nullptr);
                }
            });
            int admitted = 0;
            auto result = ledger.admit(nullptr, "job", "p", "");
            const std::string refusal = result ? std::string() : result.error();
            if (result) admitted++;
            EXPECT_TRUE(wait_backoff_finished(*capture, 1, std::chrono::seconds(3)))
                << "reclaim finished not logged";
            stop.store(true);
            ledger.kick();
            driver.join();
            std::vector<std::string> order;
            {
                std::scoped_lock lock(state->mu);
                order = state->order;
            }
            std::vector<ws::json::Value> logs;
            {
                std::scoped_lock lock(capture->mu);
                logs = capture->records;
            }
            return backoff_result_value(ledger.snapshot(), order, logs, admitted, result ? 0 : 1, refusal, 0);
        }
        std::atomic<bool> cancelled{false};
        ws::CancelContext ctx;
        ctx.cancelled = &cancelled;
        std::vector<std::expected<SpaceJob, std::string>> results(5);
        std::vector<std::thread> admitters;
        for (std::size_t i = 0; i < results.size(); ++i) {
            admitters.emplace_back([&, i] { results[i] = ledger.admit(&ctx, "job", "p", ""); });
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        for (;;) {
            const ws::SpaceLedgerSnapshot snap = ledger.snapshot();
            if (snap.state.queue.size() >= 5 || std::chrono::steady_clock::now() >= deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::atomic<bool> stop{false};
        std::thread driver([&] {
            while (!stop.load()) {
                if (!ledger.wait_kick(&stop) || stop.load()) break;
                ledger.episode(nullptr);
            }
        });
        while (ledger.snapshot().state.live.size() < 4 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        cancelled.store(true);
        {
            std::scoped_lock lock(state->mu);
            state->free = spec.sample.filesystems.empty() ? 0 : spec.sample.filesystems[0].free;
        }
        for (std::thread &thread : admitters) thread.join();
        EXPECT_TRUE(wait_backoff_finished(*capture, 1, std::chrono::seconds(2)))
            << "reclaim finished not logged";
        stop.store(true);
        ledger.kick();
        driver.join();
        int admitted = 0, refused = 0;
        std::string refusal;
        for (const auto &result : results) {
            if (result) {
                admitted++;
            } else {
                refused++;
                if (refusal.empty()) refusal = result.error();
            }
        }
        std::vector<std::string> order;
        {
            std::scoped_lock lock(state->mu);
            order = state->order;
        }
        std::vector<ws::json::Value> logs;
        {
            std::scoped_lock lock(capture->mu);
            logs = capture->records;
        }
        return backoff_result_value(ledger.snapshot(), order, logs, admitted, refused, refusal, 0);
    }

    // idle: SpaceLoopRunner with the same fake sampler as the trigger rows.
    FsView base_fs;
    if (!spec.sample.filesystems.empty()) {
        base_fs = spec.sample.filesystems[0];
    }
    ws::Sampler sampler = ws::Sampler::on_this_host();
    sampler.paths.proc_meminfo = "/sp2-nonexistent/meminfo";
    sampler.paths.proc_pressure_dir = "/sp2-nonexistent/pressure";
    sampler.paths.proc_self_cgroup = "/sp2-nonexistent/cgroup";
    sampler.paths.proc_self_fd = "/sp2-nonexistent/fd";
    sampler.paths.proc_self_mountinfo = "/sp2-nonexistent/mountinfo";
    sampler.paths.fuse_conf = "/sp2-nonexistent/fuse.conf";
    sampler.clock = [] { return int64_t{1737000000}; };
    const uint64_t dev = base_fs.dev == 0 ? uint64_t{1} : base_fs.dev;
    sampler.stat_device = [dev](std::string_view) -> std::optional<uint64_t> { return dev; };
    std::atomic<int> statfs_calls{0};
    sampler.statfs = [state, base_fs, &statfs_calls](std::string_view) {
        statfs_calls.fetch_add(1);
        std::scoped_lock lock(state->mu);
        ws::FsView view = base_fs;
        view.free = state->free;
        return view;
    };
    ws::SpaceLoopInputs inputs;
    inputs.engine_paths = base_fs.paths.empty() ? std::vector<std::string>{"/fake/store"} : base_fs.paths;
    inputs.root = inputs.engine_paths.front();
    inputs.quota.user_quota = "off";
    inputs.folder_state_dir = "/sp2-nonexistent/folders";
    inputs.default_reserve = spec.default_reserve;
    for (const StepSpec &step : spec.steps) {
        inputs.steps.push_back(ws::ReclaimStep{
            step.name, [state, step](const ws::CancelContext *) -> std::string {
                std::scoped_lock lock(state->mu);
                state->free = static_cast<uint64_t>(static_cast<int64_t>(state->free) + step.free_delta);
                state->order.push_back(step.name);
                return step.error;
            }});
    }
    inputs.log = [capture](std::string_view level, std::string_view message,
                           const std::vector<std::pair<std::string, std::string>> &attrs) {
        backoff_log(*capture, level, message, attrs);
    };
    ws::SpaceLoopState loop_state = ws::space_loop_start(inputs, sampler);
    ws::SpaceLoopRunner runner(std::move(loop_state), inputs, sampler, "");
    runner.start();
    runner.kick();
    EXPECT_TRUE(wait_backoff_finished(*capture, 1, std::chrono::seconds(3)))
        << "first reclaim episode did not finish";
    const int baseline = statfs_calls.load();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
    while (statfs_calls.load() <= baseline && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const int after_idle = static_cast<int>(runner.snapshot().episodes);
    runner.kick();
    EXPECT_TRUE(wait_backoff_finished(*capture, 2, std::chrono::seconds(3)))
        << "kick did not bypass the idle suppression";
    runner.stop();
    const ws::SpaceLedgerSnapshot snap = runner.snapshot();
    std::vector<std::string> order;
    {
        std::scoped_lock lock(state->mu);
        order = state->order;
    }
    std::vector<ws::json::Value> logs;
    {
        std::scoped_lock lock(capture->mu);
        logs = capture->records;
    }
    return backoff_result_value(snap, order, logs, 0, 0, "", after_idle);
}

} // namespace

TEST(SpaceAdmission, GoRecordedKindAndAdmitRows) {
    const ws::json::Value golden =
        [&] {
            const auto parsed = ws::json::parse(ws::test::read_file(std::string(WS_CPP_GOLDENS) +
                                                                    "/space_admission_go.json"));
            EXPECT_TRUE(parsed.has_value()) << (parsed ? "" : parsed.error());
            return parsed ? *parsed : ws::json::Value::object({});
        }();
    ASSERT_TRUE(golden.is_object());
    int rows_equal = 0;
    int rows_total = 0;

    const ws::json::Value *kind_rows = golden.field("kind");
    ASSERT_NE(kind_rows, nullptr);
    ASSERT_TRUE(kind_rows->is_array());
    for (const ws::json::Value &row : kind_rows->array()) {
        std::vector<std::string> argv;
        for (const ws::json::Value &arg : row.field("argv")->array()) {
            argv.push_back(arg.str());
        }
        const std::string want = json_str(row, "kind");
        const std::string got = ws::admission_kind(argv);
        ++rows_total;
        if (got == want) {
            ++rows_equal;
        } else {
            ADD_FAILURE() << "admission_kind(" << row.field("argv")->dump() << ") = " << got << ", want " << want;
        }
    }

    const ws::json::Value *scenarios = golden.field("scenarios");
    ASSERT_NE(scenarios, nullptr);
    ASSERT_TRUE(scenarios->is_array());
    for (const ws::json::Value &scenario : scenarios->array()) {
        SCOPED_TRACE(json_str(scenario, "name"));
        const std::vector<ws::json::Value> got = run_scenario(scenario);
        const ws::json::Value *want = scenario.field("results");
        ASSERT_NE(want, nullptr);
        ASSERT_TRUE(want->is_array());
        ASSERT_EQ(got.size(), want->array().size());
        for (std::size_t i = 0; i < got.size(); ++i) {
            ++rows_total;
            if (result_equal(got[i], want->array()[i])) {
                ++rows_equal;
            } else {
                ADD_FAILURE() << "result " << i << " differs\n got: " << got[i].dump()
                              << "\nwant: " << want->array()[i].dump();
            }
        }
    }
    std::cout << "space-admission rows=" << rows_equal << "/" << rows_total << std::endl;
    EXPECT_EQ(rows_equal, rows_total);
}

TEST(SpaceReclaim, GoRecordedEpisodeAndGarbageRows) {
    const ws::json::Value golden =
        [&] {
            const auto parsed = ws::json::parse(ws::test::read_file(std::string(WS_CPP_GOLDENS) +
                                                                    "/space_admission_go.json"));
            EXPECT_TRUE(parsed.has_value()) << (parsed ? "" : parsed.error());
            return parsed ? *parsed : ws::json::Value::object({});
        }();
    ASSERT_TRUE(golden.is_object());
    int rows_equal = 0;
    int rows_total = 0;

    const ws::json::Value *episodes = golden.field("episodes");
    ASSERT_NE(episodes, nullptr);
    ASSERT_TRUE(episodes->is_array());
    for (const ws::json::Value &row : episodes->array()) {
        SCOPED_TRACE(json_str(row, "name"));
        const ws::json::Value got = run_episode(row);
        const ws::json::Value *want = row.field("result");
        ASSERT_NE(want, nullptr);
        ++rows_total;
        if (got.dump() == want->dump()) {
            ++rows_equal;
        } else {
            ADD_FAILURE() << "episode differs\n got: " << got.dump() << "\nwant: " << want->dump();
        }
    }

    const ws::json::Value *garbage_rows = golden.field("garbage");
    ASSERT_NE(garbage_rows, nullptr);
    ASSERT_TRUE(garbage_rows->is_array());
    for (const ws::json::Value &row : garbage_rows->array()) {
        SCOPED_TRACE(json_str(row, "name"));
        const ws::json::Value &config = *row.field("config");
        ws::SpaceReclaimConfig cfg;
        cfg.socket = json_str(config, "socket");
        cfg.root = json_str(config, "root");
        cfg.state = json_str(config, "state");
        cfg.projects = json_str(config, "projects");
        if (const ws::json::Value *protect = config.field("protect");
            protect != nullptr && protect->is_array()) {
            for (const ws::json::Value &item : protect->array()) {
                cfg.protect.push_back(item.str());
            }
        }
        cfg.readonly_plugin_timeout_seconds = json_field_i64(config, "readonly_plugin_timeout_seconds");
        cfg.sweep_timeout_seconds = static_cast<int>(json_field_i64(config, "sweep_timeout_seconds"));
        cfg.lock_timeout_seconds = static_cast<int>(json_field_i64(config, "lock_timeout_seconds"));
        const std::vector<ws::ReclaimStep> steps = ws::space_steps(cfg);
        std::vector<std::string> names;
        for (const ws::ReclaimStep &step : steps) {
            names.push_back(step.name);
        }
        std::vector<std::string> want_names;
        if (const ws::json::Value *want_steps = row.field("steps");
            want_steps != nullptr && want_steps->is_array()) {
            for (const ws::json::Value &name : want_steps->array()) {
                want_names.push_back(name.str());
            }
        }
        const std::string got_error = steps.empty() ? std::string() : steps[0].run(nullptr);
        const std::string want_error = json_str(row, "error");
        ++rows_total;
        if (names == want_names && got_error == want_error) {
            ++rows_equal;
        } else {
            ADD_FAILURE() << "garbage step differs\n names: " << ws::json::Value::strings(names).dump()
                          << " want " << ws::json::Value::strings(want_names).dump() << "\n error: " << got_error
                          << "\nwant  " << want_error;
        }
    }
    std::cout << "space-reclaim rows=" << rows_equal << "/" << rows_total << std::endl;
    EXPECT_EQ(rows_equal, rows_total);
}

TEST(SpaceTrigger, GoRecordedKickAndDaemonRows) {
    const ws::json::Value golden =
        [&] {
            const auto parsed = ws::json::parse(ws::test::read_file(std::string(WS_CPP_GOLDENS) +
                                                                    "/space_admission_go.json"));
            EXPECT_TRUE(parsed.has_value()) << (parsed ? "" : parsed.error());
            return parsed ? *parsed : ws::json::Value::object({});
        }();
    ASSERT_TRUE(golden.is_object());
    int rows_equal = 0;
    int rows_total = 0;
    const ws::json::Value *triggers = golden.field("triggers");
    ASSERT_NE(triggers, nullptr);
    ASSERT_TRUE(triggers->is_array());
    for (const ws::json::Value &row : triggers->array()) {
        SCOPED_TRACE(json_str(row, "name"));
        const ws::json::Value *want = row.field("result");
        ASSERT_NE(want, nullptr);
        bool fast = false;
        const ws::json::Value got = run_trigger(row, *want, &fast);
        ++rows_total;
        if (fast && got.dump() == want->dump()) {
            ++rows_equal;
        } else {
            ADD_FAILURE() << "trigger row differs (fast=" << fast << ")\n got: " << got.dump()
                          << "\nwant: " << want->dump();
        }
    }

    const auto daemon_golden = ws::json::parse(
        ws::test::read_file(std::string(WS_CPP_GOLDENS) + "/space_admission_daemon_go.json"));
    ASSERT_TRUE(daemon_golden.has_value()) << (daemon_golden ? "" : daemon_golden.error());
    ASSERT_TRUE(daemon_golden->is_object());
    std::vector<std::string> request_argv;
    for (const ws::json::Value &word : daemon_golden->field("request")->array()) {
        request_argv.push_back(word.str());
    }
    const int want_exit = static_cast<int>(json_field_i64(*daemon_golden, "exit"));
    const std::string want_error = json_str(*daemon_golden, "error");
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    ws::json::Value got;
    std::string why;
    bool ok = run_daemon_refusal(dir.path(), request_argv, &got, &why);
    ++rows_total;
    if (ok && static_cast<int>(json_field_i64(got, "exit")) == want_exit &&
        json_str(got, "error") == want_error) {
        ++rows_equal;
    } else {
        ADD_FAILURE() << "daemon refusal differs: " << why << "\n got: " << got.dump()
                      << "\nwant: exit=" << want_exit << " error=" << want_error;
    }
    std::cout << "space-trigger rows=" << rows_equal << "/" << rows_total << std::endl;
    EXPECT_EQ(rows_equal, rows_total);
}

TEST(SpaceRelease, GoRecordedDropAndDaemonRows) {
    const ws::json::Value golden =
        [&] {
            const auto parsed = ws::json::parse(ws::test::read_file(std::string(WS_CPP_GOLDENS) +
                                                                    "/space_admission_go.json"));
            EXPECT_TRUE(parsed.has_value()) << (parsed ? "" : parsed.error());
            return parsed ? *parsed : ws::json::Value::object({});
        }();
    ASSERT_TRUE(golden.is_object());
    int rows_equal = 0;
    int rows_total = 0;
    const ws::json::Value *releases = golden.field("releases");
    ASSERT_NE(releases, nullptr);
    ASSERT_TRUE(releases->is_array());
    for (const ws::json::Value &scenario : releases->array()) {
        SCOPED_TRACE(json_str(scenario, "name"));
        const std::vector<ws::json::Value> got = run_scenario(scenario);
        const ws::json::Value *want = scenario.field("results");
        ASSERT_NE(want, nullptr);
        ASSERT_TRUE(want->is_array());
        ASSERT_EQ(got.size(), want->array().size());
        for (std::size_t i = 0; i < got.size(); ++i) {
            ++rows_total;
            if (result_equal(got[i], want->array()[i])) {
                ++rows_equal;
            } else {
                ADD_FAILURE() << "release result " << i << " differs\n got: " << got[i].dump()
                              << "\nwant: " << want->array()[i].dump();
            }
        }
    }

    const auto daemon_golden = ws::json::parse(
        ws::test::read_file(std::string(WS_CPP_GOLDENS) + "/space_drop_daemon_go.json"));
    ASSERT_TRUE(daemon_golden.has_value()) << (daemon_golden ? "" : daemon_golden.error());
    ASSERT_TRUE(daemon_golden->is_object());
    std::vector<std::string> request_argv;
    for (const ws::json::Value &word : daemon_golden->field("request")->array()) {
        request_argv.push_back(word.str());
    }
    ws::test::TempDir dir;
    ASSERT_FALSE(dir.path().empty());
    ws::json::Value got;
    std::string why;
    bool ok = run_daemon_release(dir.path(), request_argv, &got, &why);
    ++rows_total;
    const bool equal =
        ok && json_field_i64(got, "exit") == json_field_i64(*daemon_golden, "exit") &&
        json_str(got, "stdout") == json_str(*daemon_golden, "stdout") &&
        got.field("before_jobs") != nullptr && daemon_golden->field("before_jobs") != nullptr &&
        got.field("before_jobs")->dump() == daemon_golden->field("before_jobs")->dump() &&
        got.field("after_jobs") != nullptr && daemon_golden->field("after_jobs") != nullptr &&
        got.field("after_jobs")->dump() == daemon_golden->field("after_jobs")->dump();
    if (equal) {
        ++rows_equal;
    } else {
        ADD_FAILURE() << "daemon release differs: " << why << "\n got: " << got.dump()
                      << "\nwant: " << daemon_golden->dump();
    }
    std::cout << "space-release rows=" << rows_equal << "/" << rows_total << std::endl;
    EXPECT_EQ(rows_equal, rows_total);
}

TEST(SpaceBackoff, GoRecordedBackoffRows) {
    const auto golden = ws::json::parse(
        ws::test::read_file(std::string(WS_CPP_GOLDENS) + "/space_admission_go.json"));
    ASSERT_TRUE(golden.has_value()) << (golden ? "" : golden.error());
    ASSERT_TRUE(golden->is_object());
    const ws::json::Value *rows = golden->field("backoff");
    ASSERT_NE(rows, nullptr);
    ASSERT_TRUE(rows->is_array());
    int rows_equal = 0;
    int rows_total = 0;
    for (const ws::json::Value &row : rows->array()) {
        SCOPED_TRACE(json_str(row, "name"));
        const ws::json::Value got = run_backoff(row);
        const ws::json::Value *want = row.field("result");
        ASSERT_NE(want, nullptr);
        ++rows_total;
        if (got.dump() == want->dump()) {
            ++rows_equal;
        } else {
            ADD_FAILURE() << "backoff row differs\n got: " << got.dump() << "\nwant: " << want->dump();
        }
    }
    std::cout << "space-backoff rows=" << rows_equal << "/" << rows_total << std::endl;
    EXPECT_EQ(rows_equal, rows_total);
}

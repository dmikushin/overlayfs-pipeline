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

#include <atomic>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "core/json_go.hpp"
#include "core/space_ledger.hpp"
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

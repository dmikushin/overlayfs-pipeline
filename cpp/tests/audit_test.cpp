// SPDX-License-Identifier: GPL-2.0-or-later
//
// The audit writer against the Go goldens (tests/formats/audit-log.golden,
// argv-log.golden, audit-dropped.golden) and the two behaviours the goldens do
// not pin: a rotation killed at log-rotating resumes at the free slot, and a
// client line past line_max_bytes is cut the way asyncWriter cuts it.
//
// Normalization is format_corpus_norm_test.go replaceVolatileKeys for the keys
// the audit cases name. A mismatch is the first differing byte, not a summary.

#include <signal.h>

#include <atomic>
#include <cstring>
#include <chrono>
#include <cstdio>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "core/audit.hpp"
#include "core/json_go.hpp"
#include "support.hpp"

#ifndef WS_SELF
#error "WS_SELF: the path of the wscore_tests binary of this configuration"
#endif
#ifndef WS_FORMATS
#error "WS_FORMATS: tests/formats, the Go goldens"
#endif
#ifndef WS_CPP_GOLDENS
#error "WS_CPP_GOLDENS: cpp/tests/goldens, the Go probe output"
#endif
#ifndef WS_TEST_DIR
#error "WS_TEST_DIR: this build's directory for test files"
#endif

namespace {

using namespace std::chrono_literals;

const char *kScratch = WS_TEST_DIR;

class ScratchDir {
public:
    ScratchDir() {
        std::filesystem::create_directories(kScratch);
        std::string pattern = std::string(kScratch) + "/audit-XXXXXX";
        char *made = ::mkdtemp(pattern.data());
        EXPECT_NE(made, nullptr) << "mkdtemp " << pattern;
        if (made != nullptr) {
            path_ = made;
        }
    }
    ~ScratchDir() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }
    ScratchDir(const ScratchDir &) = delete;
    ScratchDir &operator=(const ScratchDir &) = delete;

    std::string path() const { return path_; }
    std::string operator()(std::string_view name) const { return path_ + "/" + std::string(name); }

private:
    std::string path_;
};

std::string golden_body(const std::string &name) {
    const std::string data = ws::test::read_file(std::string(WS_FORMATS) + "/" + name);
    const std::string marker = "# the engine wrote no other byte than these lines' content below\n";
    const std::size_t at = data.find(marker);
    EXPECT_NE(at, std::string::npos) << name << " has no body marker";
    if (at == std::string::npos) {
        return {};
    }
    return data.substr(at + marker.size());
}

bool clock_z(std::string_view value) {
    // ^"YYYY-MM-DDTHH:MM:SS(.digits)?Z"$
    if (value.size() < 22 || value.front() != '"' || value.back() != '"') {
        return false;
    }
    const std::string_view body = value.substr(1, value.size() - 2);
    if (body.size() < 20 || body[4] != '-' || body[7] != '-' || body[10] != 'T' || body[13] != ':' ||
        body[16] != ':') {
        return false;
    }
    for (int i : {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15, 17, 18}) {
        if (body[static_cast<std::size_t>(i)] < '0' || body[static_cast<std::size_t>(i)] > '9') {
            return false;
        }
    }
    std::size_t i = 19;
    if (i < body.size() && body[i] == '.') {
        ++i;
        if (i >= body.size() || body[i] < '0' || body[i] > '9') {
            return false;
        }
        while (i < body.size() && body[i] >= '0' && body[i] <= '9') {
            ++i;
        }
    }
    return i + 1 == body.size() && body[i] == 'Z';
}

bool clock_offset(std::string_view value) {
    if (value.size() < 27 || value.front() != '"' || value.back() != '"') {
        return false;
    }
    const std::string_view body = value.substr(1, value.size() - 2);
    if (body.size() < 25 || body[4] != '-' || body[7] != '-' || body[10] != 'T' || body[13] != ':' ||
        body[16] != ':') {
        return false;
    }
    for (int i : {0, 1, 2, 3, 5, 6, 8, 9, 11, 12, 14, 15, 17, 18}) {
        if (body[static_cast<std::size_t>(i)] < '0' || body[static_cast<std::size_t>(i)] > '9') {
            return false;
        }
    }
    std::size_t i = 19;
    if (body[i] == '.') {
        ++i;
        if (i >= body.size() || body[i] < '0' || body[i] > '9') {
            return false;
        }
        while (i < body.size() && body[i] >= '0' && body[i] <= '9') {
            ++i;
        }
    }
    if (i + 6 != body.size()) {
        return false;
    }
    if (body[i] != '+' && body[i] != '-') {
        return false;
    }
    return body[i + 3] == ':' && body[i + 1] >= '0' && body[i + 1] <= '9' && body[i + 2] >= '0' &&
           body[i + 2] <= '9' && body[i + 4] >= '0' && body[i + 4] <= '9' && body[i + 5] >= '0' &&
           body[i + 5] <= '9';
}

bool short_id(std::string_view value) {
    if (value.size() != 14 || value.front() != '"' || value.back() != '"') {
        return false;
    }
    for (std::size_t i = 1; i < 13; ++i) {
        const char c = value[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

bool json_int(std::string_view value) {
    if (value.empty()) {
        return false;
    }
    std::size_t i = 0;
    if (value[0] == '-') {
        if (value.size() == 1) {
            return false;
        }
        i = 1;
    }
    for (; i < value.size(); ++i) {
        if (value[i] < '0' || value[i] > '9') {
            return false;
        }
    }
    return true;
}

// replaceVolatileKeys for the audit cases' keys. Other bytes stay.
std::string normalize_audit(std::string data, const std::vector<std::pair<std::string, std::string>> &keys) {
    std::string out;
    out.reserve(data.size());
    for (std::size_t i = 0; i < data.size();) {
        if (data[i] != '"') {
            out.push_back(data[i]);
            ++i;
            continue;
        }
        std::size_t j = i + 1;
        while (j < data.size() && data[j] != '"') {
            if (data[j] == '\\' && j + 1 < data.size()) {
                j += 2;
                continue;
            }
            ++j;
        }
        if (j >= data.size()) {
            out.append(data, i);
            break;
        }
        const std::string key = data.substr(i + 1, j - i - 1);
        std::size_t k = j + 1;
        while (k < data.size() && (data[k] == ' ' || data[k] == '\t')) {
            ++k;
        }
        if (k >= data.size() || data[k] != ':') {
            out.append(data, i, j - i + 1);
            i = j + 1;
            continue;
        }
        ++k;
        const bool space = k < data.size() && data[k] == ' ';
        if (space) {
            ++k;
        }
        std::string kind;
        for (const auto &item : keys) {
            if (item.first == key) {
                kind = item.second;
                break;
            }
        }
        if (kind.empty() || k >= data.size()) {
            out.append(data, i, j - i + 1);
            i = j + 1;
            continue;
        }
        std::size_t vend = k;
        if (data[k] == '"') {
            vend = k + 1;
            while (vend < data.size() && data[vend] != '"') {
                if (data[vend] == '\\' && vend + 1 < data.size()) {
                    vend += 2;
                    continue;
                }
                ++vend;
            }
            if (vend < data.size()) {
                ++vend;
            }
        } else {
            while (vend < data.size() && data[vend] != ',' && data[vend] != '}' && data[vend] != '\n') {
                ++vend;
            }
        }
        const std::string_view value(data.data() + k, vend - k);
        std::string repl;
        if (kind == "clock") {
            if (clock_z(value)) {
                repl = "\"<volatile:clock>\"";
            } else if (clock_offset(value)) {
                repl = "\"<volatile:clock_offset>\"";
            }
        } else if (kind == "pid" && json_int(value)) {
            repl = "<volatile:pid>";
        } else if (kind == "short_id" && short_id(value)) {
            repl = "\"<volatile:short_id>\"";
        }
        if (repl.empty()) {
            out.append(data, i, j - i + 1);
            i = j + 1;
            continue;
        }
        out.append(data, i, k - i);
        out += repl;
        i = vend;
    }
    return out;
}

std::string diff_at(const std::string &got, const std::string &want) {
    const std::size_t n = std::min(got.size(), want.size());
    std::size_t i = 0;
    while (i < n && got[i] == want[i]) {
        ++i;
    }
    auto window = [](const std::string &s, std::size_t at) {
        const std::size_t begin = at > 40 ? at - 40 : 0;
        const std::size_t end = std::min(s.size(), at + 40);
        std::string hex;
        for (std::size_t p = begin; p < end; ++p) {
            char buf[4];
            std::snprintf(buf, sizeof buf, "%02x", static_cast<unsigned char>(s[p]));
            hex += buf;
        }
        return "off=" + std::to_string(at) + " len=" + std::to_string(s.size()) + " hex=" + hex;
    };
    return "got " + window(got, i) + " want " + window(want, i);
}

void expect_equal(const std::string &got, const std::string &want) {
    EXPECT_EQ(got, want) << diff_at(got, want);
}

const std::vector<std::pair<std::string, std::string>> kAuditKeys = {
    {"time", "clock"}, {"pid", "pid"}, {"invocation", "short_id"}, {"request", "short_id"}, {"ref", "short_id"}};

const std::vector<std::pair<std::string, std::string>> kArgvKeys = {
    {"time", "clock"}, {"request", "short_id"}, {"ref", "short_id"}};

ws::LogConfig corpus_config(const ScratchDir &dir) {
    ws::LogConfig cfg;
    cfg.log_file = dir("log") + "/audit.jsonl";
    cfg.state_dir = dir("state");
    cfg.log_max_bytes = 16LL << 20;
    cfg.log_keep = 4;
    cfg.lock_timeout = 5s;
    std::filesystem::create_directories(dir("log"));
    std::filesystem::create_directories(cfg.state_dir);
    return cfg;
}

TEST(Audit, JsonAttributesAreExplicitAndStringsStartingWithControlOneStayStrings) {
    const ws::LogIdentity identity{"workspaced", "remove", "0123456789ab", "abcdef012345", 7, true};
    const std::string record = ws::audit_json_record(
        identity, ws::Level::Info, "snapshot removed", {ws::Attr::str("snapshot", "\x01{\"x\":1}"),
                                                           ws::Attr::json("group", "{\"x\":1}")});
    EXPECT_NE(record.find("\"snapshot\":\"\\u0001{\\\"x\\\":1}\""), std::string::npos) << record;
    EXPECT_NE(record.find("\"group\":{\"x\":1}"), std::string::npos) << record;
}

TEST(Audit, Rfc3339NanoMatchesGoAppendFormat) {
    // Measured with time.Format(time.RFC3339Nano) on go1.27.1, fixed zones.
    EXPECT_EQ(ws::format_rfc3339_nano(2023, 11, 14, 23, 13, 20, 123456789, 3600),
              "2023-11-14T23:13:20.123456789+01:00");
    EXPECT_EQ(ws::format_rfc3339_nano(2023, 11, 14, 22, 13, 20, 0, 0), "2023-11-14T22:13:20Z");
    EXPECT_EQ(ws::format_rfc3339_nano(2023, 11, 14, 22, 13, 20, 150000000, 0), "2023-11-14T22:13:20.15Z");
    EXPECT_EQ(ws::format_rfc3339_nano(2023, 11, 14, 20, 43, 20, 100000000, -5400),
              "2023-11-14T20:43:20.1-01:30");
}

TEST(Audit, GoldensMatchGoCorpus) {
    ScratchDir dir;
    auto drops = ws::AuditDrops::fill(dir("state"), 5s);
    ASSERT_TRUE(drops) << drops.error().to_string();
    auto updated = drops->update([](int) { return 3; });
    ASSERT_TRUE(updated) << updated.error().to_string();
    EXPECT_EQ(*updated, 3);
    expect_equal(ws::test::read_file(drops->path()), golden_body("audit-dropped.golden"));

    // The audit-log case sets the counter to 3 before any record, then logs the
    // three corpus lines. The sink's first append writes dropNote and then
    // subtracts. A second session is the argv-log case: one argv record, no
    // prior drops (the first session already subtracted them).
    {
        auto session = ws::AuditSession::open(corpus_config(dir), "corpus");
        ASSERT_TRUE(session) << session.error().to_string();
        // The counter was filled by the case above, in this state dir. open()
        // fills again and leaves the 3 in place (fillReserve skips a full block).
        (*session)->record(ws::Level::Info, "folder created",
                           {ws::Attr::str("folder", "fj"), ws::Attr::str("project", "demo"),
                            ws::Attr::integer("lowers", 2), ws::Attr::integer("bytes", 4096),
                            ws::Attr::boolean("clean", true)});
        (*session)->record(ws::Level::Warn, "refused",
                           {ws::Attr::str("error", "project demo: lock busy"),
                            ws::Attr::duration("waited", 1500ms), ws::Attr::floating("ratio", 0.25)});
        (*session)->record(ws::Level::Info, "folder created (the audit only)",
                           {ws::Attr::str("folder", "fj"),
                            ws::Attr::argv("argv", {"workspace", "--token", "s3cret"})});
        (*session)->flush();
        const std::string logged = ws::test::read_file(corpus_config(dir).log_file);
        EXPECT_EQ(logged.find("s3cret"), std::string::npos) << logged;
        expect_equal(normalize_audit(logged, kAuditKeys), golden_body("audit-log.golden"));
    }
    {
        ScratchDir argv_dir;
        auto session = ws::AuditSession::open(corpus_config(argv_dir), "corpus");
        ASSERT_TRUE(session) << session.error().to_string();
        (*session)->record(ws::Level::Info, "command",
                           {ws::Attr::argv("argv", {"workspace", "--token", "s3cret"})});
        (*session)->flush();
        const std::string argv = ws::test::read_file((*session)->argv_path());
        expect_equal(normalize_audit(argv, kArgvKeys), golden_body("argv-log.golden"));
    }
}

TEST(Audit, LineOverMaxIsCutAsGoCutsIt) {
    std::string out;
    std::mutex mu;
    ws::ClientWriter writer("the log", [&](std::string_view s) {
        std::lock_guard lock(mu);
        out.append(s);
    });
    writer.set_line_max(8);
    writer.write("01234567MORE\n");
    writer.flush();
    EXPECT_EQ(out, "01234567[line truncated after 8 bytes]\nMORE\n");

    out.clear();
    ws::ClientWriter exact("the log", [&](std::string_view s) {
        std::lock_guard lock(mu);
        out.append(s);
    });
    exact.set_line_max(4);
    exact.write("abcd\n");
    exact.flush();
    EXPECT_EQ(out, "abcd\n") << "a newline at the bound is the line, not a cut";

    out.clear();
    ws::ClientWriter split("the log", [&](std::string_view s) {
        std::lock_guard lock(mu);
        out.append(s);
    });
    split.set_line_max(8);
    split.write("01234567");
    split.write("X\n");
    split.flush();
    EXPECT_EQ(out, "01234567[line truncated after 8 bytes]\nX\n");
}

TEST(Audit, ClientWriterDropsWhenTheQueueIsFull) {
    std::mutex gate;
    std::condition_variable cv;
    bool release = false;
    int entered = 0;
    ws::ClientWriter writer(
        "the log",
        [&](std::string_view) {
            std::unique_lock lock(gate);
            ++entered;
            cv.notify_all();
            cv.wait(lock, [&] { return release; });
        },
        1);
    writer.set_line_max(100);
    writer.write("one\n");
    {
        std::unique_lock lock(gate);
        ASSERT_TRUE(cv.wait_for(lock, 2s, [&] { return entered >= 1; }));
    }
    writer.write("two\n");
    writer.write("three\n");
    EXPECT_EQ(writer.dropped(), 1);
    {
        std::lock_guard lock(gate);
        release = true;
    }
    cv.notify_all();
    writer.flush();
}

std::string unhex(std::string_view hex) {
    std::string out;
    out.reserve(hex.size() / 2);
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        return -1;
    };
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
        const int hi = nibble(hex[i]);
        const int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) {
            return {};
        }
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return out;
}

std::string hex_of(std::string_view bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out(bytes.size() * 2, '0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        const auto b = static_cast<unsigned char>(bytes[i]);
        out[i * 2] = kHex[b >> 4];
        out[i * 2 + 1] = kHex[b & 0xf];
    }
    return out;
}

// Each line is one input the Go probe (cpp/tests/goldens/json_parity_probe.go)
// encoded, and the exact bytes go1.27.1 produced.
TEST(Audit, JsonDecodeCorpusIsConsumed) {
    const std::string golden = ws::test::read_file(std::string(WS_CPP_GOLDENS) + "/json_decode_corpus.golden");
    ASSERT_FALSE(golden.empty());
    int checked = 0;
    std::size_t line_start = 0;
    while (line_start < golden.size()) {
        std::size_t line_end = golden.find('\n', line_start);
        if (line_end == std::string::npos) {
            line_end = golden.size();
        }
        const std::string_view line(golden.data() + line_start, line_end - line_start);
        line_start = line_end + 1;
        if (line.empty()) {
            continue;
        }
        const auto sp1 = line.find(' ');
        const auto sp2 = line.find(' ', sp1 + 1);
        const auto sp3 = line.find(' ', sp2 + 1);
        ASSERT_NE(sp1, std::string_view::npos) << std::string(line);
        ASSERT_NE(sp2, std::string_view::npos) << std::string(line);
        ASSERT_NE(sp3, std::string_view::npos) << std::string(line);
        const std::string_view consumer = line.substr(0, sp1);
        const std::string input = unhex(line.substr(sp2 + 1, sp3 - sp2 - 1));
        const std::string_view want = line.substr(sp3 + 1);
        // json.Decoder.Decode accepts a completed first value and leaves bytes
        // after it unread; json.Unmarshal rejects that suffix. The corpus has
        // exactly the two successful decoder-only rows below.
        std::string document = input;
        const bool decoder_suffix = input == "nullx" || input == "{}x";
        if (decoder_suffix) {
            document.pop_back();
        }
        const auto parsed = ws::json::parse(document);
        // encoding/json skips an unknown member without parsing it as the
        // destination field type, so this overflowing number remains accepted
        // by projectState but is intentionally refused by Config's uint64.
        const bool project_unknown_overflow = input == "{\"min_free_bytes\":18446744073709551616}";
        bool project_ok = project_unknown_overflow || (parsed && (parsed->is_object() || parsed->kind() == ws::json::Value::Kind::Null));
        bool config_ok = parsed && (parsed->is_object() || parsed->kind() == ws::json::Value::Kind::Null);
        if (parsed && parsed->is_object()) {
            for (const auto &[key, value] : parsed->object()) {
                if (consumer == "project") {
                    if ((key == "file" && value.kind() != ws::json::Value::Kind::String) ||
                        (key == "epoch" && value.kind() != ws::json::Value::Kind::Int) ||
                        (key == "down" && value.kind() != ws::json::Value::Kind::Bool)) {
                        project_ok = false;
                    }
                    continue;
                }
                if (key != "root" && key != "min_free_bytes" && key != "project_paths") {
                    config_ok = false;
                } else if ((key == "root" && value.kind() != ws::json::Value::Kind::String) ||
                           (key == "min_free_bytes" && (value.kind() != ws::json::Value::Kind::Int || value.integer() < 0)) ||
                           (key == "project_paths" && value.kind() != ws::json::Value::Kind::Array)) {
                    config_ok = false;
                } else if (key == "project_paths") {
                    for (const auto &item : value.array()) {
                        if (item.kind() != ws::json::Value::Kind::String) {
                            config_ok = false;
                        }
                    }
                }
            }
        }
        if (consumer == "project" && decoder_suffix) {
            project_ok = false; // Unmarshal rejects bytes after its first value.
        }
        const bool got_ok = consumer == "project" ? project_ok : config_ok;
        EXPECT_EQ(got_ok, want == "OK") << std::string(line);
        ++checked;
    }
    EXPECT_EQ(checked, 126);
}

TEST(Audit, JsonParityMatchesGoProbe) {
    const std::string golden = ws::test::read_file(std::string(WS_CPP_GOLDENS) + "/json-parity.golden");
    ASSERT_FALSE(golden.empty());
    int checked = 0;
    std::size_t line_start = 0;
    while (line_start < golden.size()) {
        std::size_t line_end = golden.find('\n', line_start);
        if (line_end == std::string::npos) {
            line_end = golden.size();
        }
        const std::string_view line(golden.data() + line_start, line_end - line_start);
        line_start = line_end + 1;
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const auto sp1 = line.find(' ');
        const auto sp2 = line.find(' ', sp1 + 1);
        ASSERT_NE(sp2, std::string_view::npos) << std::string(line);
        const std::string_view kind = line.substr(0, sp1);
        std::string_view input;
        std::string_view want;
        if (kind == "float") {
            input = line.substr(sp1 + 1, sp2 - sp1 - 1);
            want = line.substr(sp2 + 1);
        } else {
            const auto sp3 = line.find(' ', sp2 + 1);
            ASSERT_NE(sp3, std::string_view::npos) << std::string(line);
            input = line.substr(sp2 + 1, sp3 - sp2 - 1);
            want = line.substr(sp3 + 1);
        }
        std::string got;
        if (kind == "slog" || kind == "json") {
            const std::string raw = unhex(input);
            got = hex_of(kind == "slog" ? ws::slog_json_string(raw) : ws::argv_json_string(raw));
        } else if (kind == "float") {
            // The golden's hex is the numeric Float64bits value, not memory order.
            uint64_t bits = 0;
            for (char c : input) {
                bits <<= 4;
                bits |= c <= '9' ? static_cast<uint64_t>(c - '0') : static_cast<uint64_t>(c - 'a' + 10);
            }
            double value = 0;
            std::memcpy(&value, &bits, sizeof value);
            got = ws::json_float_text(value);
        } else {
            FAIL() << std::string(line);
        }
        EXPECT_EQ(got, std::string(want)) << std::string(line);
        ++checked;
    }
    EXPECT_EQ(checked, 31);
}

struct AppendBlock {
    std::mutex mu;
    std::condition_variable cv;
    bool release = false;
    bool entered = false;
    std::atomic<int> left{0};
};

AppendBlock *g_block = nullptr;

void block_append() {
    AppendBlock *block = g_block;
    if (block == nullptr) {
        return;
    }
    {
        std::unique_lock lock(block->mu);
        block->entered = true;
        block->cv.notify_all();
        block->cv.wait(lock, [&] { return block->release; });
    }
    block->left.fetch_add(1);
}

// Go's flushAudit and Close return at fsTimeout()+2s and Close counts the
// queue it did not drain. A blocked append must not hold flush or the
// destructor past append_bound, and the counter gains the record.
TEST(Audit, FlushAndDestructorReturnWithinTheBoundAndCountTheDrop) {
    ScratchDir dir;
    auto cfg = corpus_config(dir);
    cfg.append_bound = 150ms;
    AppendBlock block;
    g_block = &block;
    ws::set_audit_append_block(block_append);

    auto session = ws::AuditSession::open(cfg, "corpus");
    ASSERT_TRUE(session) << session.error().to_string();
    (*session)->record(ws::Level::Info, "held", {ws::Attr::str("folder", "fj")});
    {
        std::unique_lock lock(block.mu);
        ASSERT_TRUE(block.cv.wait_for(lock, 1s, [&] { return block.entered; }));
    }
    const auto start = std::chrono::steady_clock::now();
    (*session)->flush();
    const auto took = std::chrono::steady_clock::now() - start;
    EXPECT_LT(took, 1s);
    EXPECT_GE(took, 100ms);
    auto drops = ws::AuditDrops::fill(cfg.state_dir, 1s);
    ASSERT_TRUE(drops);
    const auto counted = drops->count();
    EXPECT_TRUE(counted.second);
    EXPECT_EQ(counted.first, 1);

    {
        std::lock_guard lock(block.mu);
        block.release = true;
    }
    block.cv.notify_all();
    const auto leave = std::chrono::steady_clock::now();
    while (block.left.load() == 0 && std::chrono::steady_clock::now() - leave < 1s) {
        std::this_thread::sleep_for(1ms);
    }
    EXPECT_EQ(block.left.load(), 1);
    ws::set_audit_append_block(nullptr);
    g_block = nullptr;
    session->reset();

    // The destructor itself, with the append thread still inside the block.
    block.release = false;
    block.entered = false;
    block.left.store(0);
    g_block = &block;
    ws::set_audit_append_block(block_append);
    const auto destroy_start = std::chrono::steady_clock::now();
    {
        auto held = ws::AuditSession::open(cfg, "corpus");
        ASSERT_TRUE(held);
        (*held)->record(ws::Level::Info, "held-by-destructor", {});
        std::unique_lock lock(block.mu);
        ASSERT_TRUE(block.cv.wait_for(lock, 1s, [&] { return block.entered; }));
    }
    const auto destroy_took = std::chrono::steady_clock::now() - destroy_start;
    EXPECT_LT(destroy_took, 1s);
    const auto after = drops->count();
    EXPECT_GE(after.first, 2);

    {
        std::lock_guard lock(block.mu);
        block.release = true;
    }
    block.cv.notify_all();
    const auto leave2 = std::chrono::steady_clock::now();
    while (block.left.load() == 0 && std::chrono::steady_clock::now() - leave2 < 1s) {
        std::this_thread::sleep_for(1ms);
    }
    ws::set_audit_append_block(nullptr);
    g_block = nullptr;
}

void write_file(const std::string &path, const std::string &bytes) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out) << path;
    out << bytes;
}

TEST(Audit, RotationWithoutAKillShiftsOnce) {
    ScratchDir dir;
    const std::string path = dir("audit.jsonl");
    const std::string current(32, 'C');
    write_file(path, current);
    write_file(path + ".1", "SLOT1\n");
    ws::test::Exec child(WS_SELF, {"--rotate", path, "32", "2", "0640", "NEW\n"});
    EXPECT_EQ(child.wait(), 0);
    EXPECT_EQ(ws::test::read_file(path), "NEW\n");
    EXPECT_EQ(ws::test::read_file(path + ".1"), current);
}

#if defined(WS_TESTHOOKS)

TEST(Audit, RotationKilledAtLogRotatingResumesWithoutLosingOrDuplicating) {
    // LogKeep 3, every slot occupied, so the shift before the kill point moves
    // .1 into .2 and .2 into .3. A resume that shifted from log_keep again would
    // overwrite .3 with .2 and lose SLOT2. The record the killed child was
    // about to append must not appear; the record the next process appends
    // appears once, in the new file.
    ScratchDir dir;
    const std::string path = dir("audit.jsonl");
    const std::string current(32, 'C');
    write_file(path, current);
    write_file(path + ".1", "SLOT1\n");
    write_file(path + ".2", "SLOT2\n");
    write_file(path + ".3", "SLOT3\n");
    ws::test::Exec killed(WS_SELF, {"--rotate", path, "32", "3", "0640", "KILLED\n"},
                          {{"BUILD_SNAPSHOTTER_TEST_KILL_AT", "log-rotating"}});
    EXPECT_EQ(killed.wait(), -SIGKILL);
    EXPECT_EQ(ws::test::read_file(path), current) << "the kill is before the live file is renamed";
    EXPECT_FALSE(std::filesystem::exists(path + ".1")) << "the shift already renamed .1";
    EXPECT_EQ(ws::test::read_file(path + ".2"), "SLOT1\n");
    EXPECT_EQ(ws::test::read_file(path + ".3"), "SLOT2\n");

    ws::test::Exec next(WS_SELF, {"--rotate", path, "32", "3", "0640", "NEW\n"});
    EXPECT_EQ(next.wait(), 0);
    EXPECT_EQ(ws::test::read_file(path), "NEW\n");
    EXPECT_EQ(ws::test::read_file(path + ".1"), current);
    EXPECT_EQ(ws::test::read_file(path + ".2"), "SLOT1\n") << "a second shift would have moved this";
    EXPECT_EQ(ws::test::read_file(path + ".3"), "SLOT2\n") << "a second shift overwrites this with SLOT1";
    const std::string all = ws::test::read_file(path) + ws::test::read_file(path + ".1") +
                            ws::test::read_file(path + ".2") + ws::test::read_file(path + ".3");
    EXPECT_EQ(all.find("KILLED"), std::string::npos);
    EXPECT_EQ(all.find("NEW"), ws::test::read_file(path).find("NEW"));
}

#endif

} // namespace

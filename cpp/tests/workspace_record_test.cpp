// SPDX-License-Identifier: GPL-2.0-or-later
//
// The container record against the Go golden (tests/formats/workspace-record.golden,
// README normalization: this case has no volatile key and no path rewrite, so
// the golden body is compared whole), against the Python client's recorded
// records (tests/engine/testdata), and against Go's own error sentences
// measured from internal/engine: "workspace: container <name>: parse its
// record <path>: <why>".
//
// Every case sets XDG_STATE_HOME to its own temporary directory before the
// state directory is first resolved, so nothing here reads or writes the
// caller's real state.

#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "core/sysx.hpp"
#include "core/workspace_record.hpp"
#include "support.hpp"

#ifndef WS_FORMATS_DIR
#error "WS_FORMATS_DIR: tests/formats of this source tree"
#endif
#ifndef WS_ENGINE_TESTDATA
#error "WS_ENGINE_TESTDATA: the tests/engine/testdata directory of this source tree"
#endif

namespace {

// Go's workspaceUnit (workspace.go:32,138).
std::string unit_of(const std::string &name) { return "overlayfs-workspace-" + name + ".service"; }

// The golden's body: the lines after the '#' header.
std::string golden_body(const std::string &name) {
    const std::string path = std::string(WS_FORMATS_DIR) + "/" + name + ".golden";
    const std::string raw = ws::test::read_file(path);
    EXPECT_FALSE(raw.empty()) << "missing golden " << path;
    EXPECT_TRUE(raw.starts_with("# golden ")) << path;
    std::string_view rest = raw;
    while (rest.starts_with('#')) {
        const std::size_t nl = rest.find('\n');
        if (nl == std::string_view::npos) {
            return {};
        }
        rest.remove_prefix(nl + 1);
    }
    return std::string(rest);
}

void write_text(const std::string &path, const std::string &bytes) {
    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out) << path;
    out << bytes;
}

// A private XDG_STATE_HOME for this test case. The previous value is restored
// when the guard goes away, and the directory itself is the caller's TempDir.
class StateHome {
public:
    explicit StateHome(const std::string &home) {
        if (const char *old = ::getenv("XDG_STATE_HOME"); old != nullptr) {
            saved_ = old;
            had_ = true;
        }
        set(home);
    }
    ~StateHome() {
        if (had_) {
            ::setenv("XDG_STATE_HOME", saved_.c_str(), 1);
        } else {
            ::unsetenv("XDG_STATE_HOME");
        }
    }
    StateHome(const StateHome &) = delete;
    StateHome &operator=(const StateHome &) = delete;

    static void set(const std::string &home) { EXPECT_EQ(::setenv("XDG_STATE_HOME", home.c_str(), 1), 0); }

private:
    std::string saved_;
    bool had_ = false;
};

ws::WorkspaceRecord golden_record() {
    ws::WorkspaceRecord rec;
    rec.name = "corpus";
    rec.uid = 1000;
    rec.unit = unit_of("corpus");
    rec.control_socket = "/run/corpus/control.sock";
    rec.attachments.push_back({"git", "demo", "/workspace", "fj"});
    rec.caches.push_back({"objects", "/cache", "/run/corpus/objects.sock"});
    return rec;
}

} // namespace

TEST(WorkspaceRecord, SaveMatchesTheGolden) {
    ws::test::TempDir dir;
    StateHome state(dir("xdg"));
    auto path = ws::workspace_record_path("corpus");
    ASSERT_TRUE(path) << path.error().to_string();
    EXPECT_EQ(*path, dir("xdg") + "/overlayfs-pipeline/workspaces/corpus.json");
    ASSERT_TRUE(ws::save_workspace_record(golden_record()));
    EXPECT_EQ(ws::test::read_file(*path), golden_body("workspace-record"));

    struct stat st {};
    ASSERT_EQ(::stat(path->c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 07777, 0600u) << "atomic_write's temporary is 0600, as os.CreateTemp's";
    ASSERT_EQ(::stat((dir("xdg") + "/overlayfs-pipeline/workspaces").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 07777, 0700u) << "workspaceStateDir is MkdirAll 0700";
}

TEST(WorkspaceRecord, LoadSaveRoundTrip) {
    ws::test::TempDir dir;
    StateHome state(dir("xdg"));
    const ws::WorkspaceRecord in = golden_record();
    ASSERT_TRUE(ws::save_workspace_record(in));
    auto loaded = ws::load_workspace_record("corpus");
    ASSERT_TRUE(loaded) << loaded.error().to_string();
    ASSERT_TRUE(loaded->has_value());
    EXPECT_EQ(**loaded, in);
    ASSERT_TRUE(ws::save_workspace_record(**loaded));
    auto path = ws::workspace_record_path("corpus");
    ASSERT_TRUE(path);
    EXPECT_EQ(ws::test::read_file(*path), golden_body("workspace-record"));

    // A record with nothing optional set: empty vectors write "[]", and the
    // empty control socket is omitted.
    ws::WorkspaceRecord bare;
    bare.name = "bare";
    bare.unit = unit_of("bare");
    ASSERT_TRUE(ws::save_workspace_record(bare));
    auto path_bare = ws::workspace_record_path("bare");
    ASSERT_TRUE(path_bare);
    EXPECT_EQ(ws::test::read_file(*path_bare),
              "{\n \"name\": \"bare\",\n \"uid\": 0,\n \"unit\": \"overlayfs-workspace-bare.service\",\n"
              " \"attachments\": [],\n \"caches\": []\n}\n");
    auto back = ws::load_workspace_record("bare");
    ASSERT_TRUE(back) << back.error().to_string();
    ASSERT_TRUE(back->has_value());
    EXPECT_EQ(**back, bare);

    // A missing record is no record, and no error.
    auto absent = ws::load_workspace_record("absent");
    ASSERT_TRUE(absent) << absent.error().to_string();
    EXPECT_FALSE(absent->has_value());
}

TEST(WorkspaceRecord, GoldenBodyIsTwoSpacesOfIndentAndNoHtmlEscape) {
    // Pin the writer's shape directly, so a change in the golden file alone
    // cannot hide it: json.dump(indent=1) indents one space per level.
    const std::string body = golden_body("workspace-record");
    EXPECT_NE(body.find("\n \"attachments\": [\n  {\n   \"kind\": \"git\","), std::string::npos) << body;

    // SetEscapeHTML(false): "<", ">" and "&" stand as themselves inside a
    // rewritten record, and a control byte is \\u00XX.
    ws::test::TempDir dir;
    StateHome state(dir("xdg"));
    ws::WorkspaceRecord rec;
    rec.name = "esc";
    rec.unit = unit_of("esc");
    rec.control_socket = "/run/a<b>&c\x01";
    ASSERT_TRUE(ws::save_workspace_record(rec));
    auto path = ws::workspace_record_path("esc");
    ASSERT_TRUE(path);
    const std::string bytes = ws::test::read_file(*path);
    EXPECT_NE(bytes.find("\"control_socket\": \"/run/a<b>&c\\u0001\"\n}\n"), std::string::npos) << bytes;
    auto back = ws::load_workspace_record("esc");
    ASSERT_TRUE(back) << back.error().to_string();
    ASSERT_TRUE(back->has_value());
    EXPECT_EQ((*back)->control_socket, rec.control_socket);
}

TEST(WorkspaceRecord, LineSeparatorsAreEscapedAsInGo) {
    // encode.go appendString escapes U+2028 and U+2029 "unconditionally": the
    // SetEscapeHTML(false) flag decides about <, > and & and nothing else, so
    // Go writes \u2028 and \u2029 even here (measured on Go 1.27).
    ws::test::TempDir dir;
    StateHome state(dir("xdg"));
    ws::WorkspaceRecord rec;
    rec.name = "sep";
    rec.unit = unit_of("sep");
    rec.control_socket = "a\xe2\x80\xa8" "b\xe2\x80\xa9" "c";
    ASSERT_TRUE(ws::save_workspace_record(rec));
    auto path = ws::workspace_record_path("sep");
    ASSERT_TRUE(path);
    EXPECT_EQ(ws::test::read_file(*path),
              "{\n \"name\": \"sep\",\n \"uid\": 0,\n \"unit\": \"overlayfs-workspace-sep.service\",\n"
              " \"attachments\": [],\n \"caches\": [],\n"
              " \"control_socket\": \"a\\u2028b\\u2029c\"\n}\n");
    // Neither separator survives as raw bytes in the file.
    EXPECT_EQ(ws::test::read_file(*path).find("\xe2\x80"), std::string::npos);
    // And the escaped text reads back as the separator itself.
    auto back = ws::load_workspace_record("sep");
    ASSERT_TRUE(back) << back.error().to_string();
    ASSERT_TRUE(back->has_value());
    EXPECT_EQ((*back)->control_socket, rec.control_socket);
}

TEST(WorkspaceRecord, NullListElementsAreZeroValuesAsInGo) {
    // decoder.go (d.array / d.value): a null element grows the slice and leaves
    // the element's struct as it is, so Go reads {"attachments":[null]} as one
    // zero workspaceAttachment, not as an error (measured on Go 1.27).
    ws::test::TempDir dir;
    StateHome state(dir("xdg"));
    auto path = ws::workspace_record_path("nul");
    ASSERT_TRUE(path) << path.error().to_string();
    write_text(*path, "{\"name\":\"nul\",\"uid\":1,\"unit\":\"u\",\"attachments\":[null],\"caches\":[null]}");
    auto rec = ws::load_workspace_record("nul");
    ASSERT_TRUE(rec) << rec.error().to_string();
    ASSERT_TRUE(rec->has_value());
    ASSERT_EQ(rec->value_or(ws::WorkspaceRecord{}).attachments.size(), 1u);
    EXPECT_EQ(rec->value_or(ws::WorkspaceRecord{}).attachments[0], ws::WorkspaceAttachment{});
    ASSERT_EQ(rec->value_or(ws::WorkspaceRecord{}).caches.size(), 1u);
    EXPECT_EQ(rec->value_or(ws::WorkspaceRecord{}).caches[0], ws::WorkspaceCache{});

    // A null among real elements keeps its place and the others their fields.
    write_text(*path,
               "{\"name\":\"nul\",\"uid\":1,\"unit\":\"u\","
               "\"attachments\":[{\"git\":\"g\",\"target\":\"/t\",\"folder\":\"f\"},null],"
               "\"caches\":[null,{\"cache\":\"c\",\"target\":\"/c\",\"socket\":\"/s\"}]}");
    auto mixed = ws::load_workspace_record("nul");
    ASSERT_TRUE(mixed) << mixed.error().to_string();
    ASSERT_TRUE(mixed->has_value());
    const ws::WorkspaceRecord &m = mixed->value_or(ws::WorkspaceRecord{});
    ASSERT_EQ(m.attachments.size(), 2u);
    EXPECT_EQ(m.attachments[0], (ws::WorkspaceAttachment{"", "g", "/t", "f"}));
    EXPECT_EQ(m.attachments[1], ws::WorkspaceAttachment{});
    ASSERT_EQ(m.caches.size(), 2u);
    EXPECT_EQ(m.caches[0], ws::WorkspaceCache{});
    EXPECT_EQ(m.caches[1], (ws::WorkspaceCache{"c", "/c", "/s"}));

    // A rewrite writes the zero elements back as the same zero elements.
    ASSERT_TRUE(ws::save_workspace_record(m));
    auto back = ws::load_workspace_record("nul");
    ASSERT_TRUE(back) << back.error().to_string();
    EXPECT_EQ(back->value_or(ws::WorkspaceRecord{}), m);
}

TEST(WorkspaceRecord, MalformedRecordIsRefusedWithGoText) {
    ws::test::TempDir dir;
    StateHome state(dir("xdg"));
    auto path = ws::workspace_record_path("bad");
    ASSERT_TRUE(path) << path.error().to_string();
    write_text(*path, std::string("{not-json"));
    auto bad = ws::load_workspace_record("bad");
    ASSERT_FALSE(bad) << "a record that does not parse was read";
    // Measured from the Go 1.27.1 binary (`workspace logs c1`): the engine names
    // the container and the record's path, and the decoder reports
    // encoding/json's own syntax sentence.
    const std::string text = bad.error().to_string();
    EXPECT_EQ(bad.error().errno_value, 0) << "a refusal sentence is not a syscall failure";
    EXPECT_EQ(text, "workspace: container bad: parse its record " + *path +
                        ": invalid character 'n' looking for beginning of object key string");

    for (const std::string &document : {std::string(""), std::string("{\"name\": \"c1\"")}) {
        write_text(*path, document);
        auto refused = ws::load_workspace_record("bad");
        ASSERT_FALSE(refused) << document << " was read";
        EXPECT_EQ(refused.error().to_string(),
                  "workspace: container bad: parse its record " + *path + ": unexpected end of JSON input")
            << document;
    }

    // A field of the wrong JSON type is refused with Go's sentence. Each
    // expected text was measured from Go 1.27.1's encoding/json on the same
    // document (`workspace logs c1`): UnmarshalTypeError's Field is the key
    // path below workspaceRecord, the phrase "Go struct field " is dropped when
    // the last path segment is a slice index, and an int field's number carries
    // its text.
    const std::vector<std::pair<std::string, std::string>> wrong = {
        {"{\"uid\":\"x\"}", "json: cannot unmarshal string into Go struct field workspaceRecord.uid of type int"},
        {"{\"uid\":1.5}",
         "json: cannot unmarshal number 1.5 into Go struct field workspaceRecord.uid of type int"},
        {"{\"uid\":1e2}",
         "json: cannot unmarshal number 1e2 into Go struct field workspaceRecord.uid of type int"},
        {"{\"uid\":-99999999999999999999}",
         "json: cannot unmarshal number -99999999999999999999 into Go struct field workspaceRecord.uid of type int"},
        {"{\"name\":true}",
         "json: cannot unmarshal bool into Go struct field workspaceRecord.name of type string"},
        {"{\"attachments\":\"x\"}",
         "json: cannot unmarshal string into Go struct field workspaceRecord.attachments of type "
         "[]engine.workspaceAttachment"},
        {"{\"caches\":[1]}", "json: cannot unmarshal number into workspaceRecord.caches.0 of type engine.workspaceCache"},
        {"{\"attachments\":[{\"git\":7}]}",
         "json: cannot unmarshal number into Go struct field workspaceRecord.attachments.0.git of type string"},
    };
    for (const auto &[document, why] : wrong) {
        write_text(*path, document);
        auto refused = ws::load_workspace_record("bad");
        ASSERT_FALSE(refused) << document << " was read";
        EXPECT_EQ(refused.error().to_string(), "workspace: container bad: parse its record " + *path + ": " + why)
            << document;
    }
}

TEST(WorkspaceRecord, RecordedPythonFilesLoadAndRewrite) {
    // tests/engine/testdata: the records the Python client wrote (internal/
    // engine/workspace_test.go TestWorkspaceRecordGoldenRoundTrip rewrites the
    // same files with the Go save). c1 is a pre-kind record with one git base
    // and one cache, c2 has no attachments, k1 names one base.
    ws::test::TempDir dir;
    StateHome state(dir("xdg"));
    auto state_dir = ws::workspace_state_dir();
    ASSERT_TRUE(state_dir) << state_dir.error().to_string();
    for (const char *name : {"c1", "c2", "k1"}) {
        write_text(*state_dir + "/" + name + ".json", ws::test::read_file(std::string(WS_ENGINE_TESTDATA) + "/" +
                                                                          name + ".json"));
    }
    auto c1 = ws::load_workspace_record("c1");
    ASSERT_TRUE(c1) << c1.error().to_string();
    ASSERT_TRUE(c1->has_value());
    EXPECT_EQ(c1->value_or(ws::WorkspaceRecord{}).unit, unit_of("c1"));
    ASSERT_EQ(c1->value_or(ws::WorkspaceRecord{}).attachments.size(), 1u);
    ASSERT_EQ(c1->value_or(ws::WorkspaceRecord{}).caches.size(), 1u);
    EXPECT_EQ(c1->value_or(ws::WorkspaceRecord{}).attachments[0].effective_kind(), "git")
        << "a record of a release before kinds names no kind, and the kind is git";
    // native is held as the text a rewrite emits: encoding/json indents a
    // RawMessage one space per level.
    EXPECT_EQ(c1->value_or(ws::WorkspaceRecord{}).native,
              "{\n  \"command\": [\n   \"/bin/true\"\n  ],\n  \"env\": {\n   \"HOME\": \"/tmp\"\n  }\n }");

    for (const char *name : {"c1", "c2", "k1"}) {
        auto rec = ws::load_workspace_record(name);
        ASSERT_TRUE(rec) << name << ": " << rec.error().to_string();
        ASSERT_TRUE(rec->has_value()) << name;
        ASSERT_TRUE(ws::save_workspace_record(**rec)) << name;
        auto again = ws::load_workspace_record(name);
        ASSERT_TRUE(again) << name << ": " << again.error().to_string();
        ASSERT_TRUE(again->has_value()) << name;
        EXPECT_EQ(**again, **rec) << name;
    }

    // The rewritten c1: the dropped `file`/`folders` keys are not written
    // back, and the attachment keeps no kind (omitempty).
    auto path_c1 = ws::workspace_record_path("c1");
    ASSERT_TRUE(path_c1);
    EXPECT_EQ(ws::test::read_file(*path_c1),
              "{\n \"name\": \"c1\",\n \"uid\": 1000,\n \"unit\": \"overlayfs-workspace-c1.service\",\n"
              " \"native\": {\n  \"command\": [\n   \"/bin/true\"\n  ],\n  \"env\": {\n   \"HOME\": \"/tmp\"\n  }\n"
              " },\n \"attachments\": [\n  {\n   \"git\": \"p\",\n   \"target\": \"/work\",\n"
              "   \"folder\": \"w12465d396f1c7b3c4740\"\n  }\n ],\n \"caches\": [\n  {\n"
              "   \"cache\": \"redis\",\n   \"target\": \"/run/redis\",\n   \"socket\": \"/srv/cache.sock\"\n  }\n ]\n}\n");
    auto path_c2 = ws::workspace_record_path("c2");
    ASSERT_TRUE(path_c2);
    EXPECT_NE(ws::test::read_file(*path_c2).find("\"attachments\": [],\n \"caches\": []\n}\n"), std::string::npos);

    // A record that still carries the dropped keys loads (the decoder ignores
    // unknown keys), and the rewrite does not write them.
    const std::string old_path = *state_dir + "/old.json";
    write_text(old_path,
               "{\"name\":\"old\",\"uid\":1000,\"unit\":\"u\",\"file\":\"x\",\"folders\":[],"
               "\"attachments\":[{\"git\":\"g\",\"target\":\"/t\",\"folder\":\"f\"}],\"caches\":[]}");
    auto old = ws::load_workspace_record("old");
    ASSERT_TRUE(old) << old.error().to_string();
    ASSERT_TRUE(old->has_value());
    ASSERT_TRUE(ws::save_workspace_record(**old));
    EXPECT_EQ(ws::test::read_file(old_path),
              "{\n \"name\": \"old\",\n \"uid\": 1000,\n \"unit\": \"u\",\n \"attachments\": [\n  {\n"
              "   \"git\": \"g\",\n   \"target\": \"/t\",\n   \"folder\": \"f\"\n  }\n ],\n \"caches\": []\n}\n");
}

TEST(WorkspaceRecord, SaveSweepsTheKilledSavesTemporary) {
    // port of TestWorkspaceSweepRecordTemps: a save killed between its
    // temporary and its rename leaves ".<name>.json-<digits>", removed once it
    // is older than atomicTempAge (one minute); a younger one (a save in
    // flight) and every other name stay.
    ws::test::TempDir dir;
    StateHome state(dir("xdg"));
    auto state_dir = ws::workspace_state_dir();
    ASSERT_TRUE(state_dir) << state_dir.error().to_string();
    const auto plant = [&](const std::string &name, time_t age_sec) {
        const std::string p = *state_dir + "/" + name;
        write_text(p, "x");
        struct utimbuf times {};
        times.actime = ::time(nullptr) - age_sec;
        times.modtime = times.actime;
        EXPECT_EQ(::utime(p.c_str(), &times), 0) << p;
        return p;
    };
    const std::string stale = plant(".c1.json-123456", 120);
    const std::string young = plant(".c2.json-654321", 30);
    const std::string other = plant(".c1.json-x", 120);
    const std::string record = plant("c1.json", 120);
    ws::WorkspaceRecord rec;
    rec.name = "c1";
    rec.unit = unit_of("c1");
    ASSERT_TRUE(ws::save_workspace_record(rec));
    EXPECT_TRUE(ws::test::read_file(stale).empty()) << stale << " survives the save";
    EXPECT_TRUE(std::filesystem::exists(young)) << young;
    EXPECT_TRUE(std::filesystem::exists(other)) << other;
    EXPECT_FALSE(ws::test::read_file(record).empty()) << "the save replaced the record";
}

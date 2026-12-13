// SPDX-License-Identifier: GPL-2.0-or-later
//
// The project claim file against the Go golden (tests/formats project-claim,
// README normalization) and against the behaviours the golden does not pin:
// the reader's encoding/json wording, the retired worktree entry, the overlap
// refusal and the projects lock. The cases are ports of the Go tests that
// cover the same functions (claim_legacy_test.go, project.go's joinProblems).

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

#include <climits>
#include <regex>
#include <string>
#include <vector>

#include "core/journal.hpp"
#include "core/lock.hpp"
#include "core/project_claim.hpp"
#include "support.hpp"

#ifndef WS_FORMATS_DIR
#error "WS_FORMATS_DIR: tests/formats of this source tree"
#endif

namespace {

using namespace std::chrono_literals;

std::string golden_body(const std::string &name) {
    const std::string path = std::string(WS_FORMATS_DIR) + "/" + name + ".golden";
    const std::string raw = ws::test::read_file(path);
    EXPECT_FALSE(raw.empty()) << "missing golden " << path;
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

// The README's /corpus rule for this golden: the case's directory is the
// projects directory's parent, so a path under it reads as /corpus/...
std::string normalize_corpus(const std::string &bytes, const std::string &corpus) {
    std::string out = bytes;
    for (std::size_t at = out.find(corpus); at != std::string::npos; at = out.find(corpus, at + 6)) {
        out.replace(at, corpus.size(), "/corpus");
    }
    return out;
}

ws::Layout layout_of(const std::string &corpus) {
    ws::Layout layout;
    layout.root = corpus + "/root";
    layout.state = corpus + "/state";
    layout.projects = corpus + "/projects";
    return layout;
}

void make_layout(const ws::Layout &layout) {
    for (const std::string &dir : {layout.root, layout.state, layout.projects}) {
        ASSERT_EQ(::mkdir(dir.c_str(), 0700), 0) << dir;
    }
}

void write_text(const std::string &path, const std::string &bytes) {
    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out) << path;
    out << bytes;
}

} // namespace

// The Go case (format_corpus_more_test.go corpusProjectClaim): a project file
// whose path is <projects>/tree claims it, and the claim is the JSON array of
// that path with no trailing newline.
TEST(ProjectClaim, GoldenMatchesGoWriter) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    const std::string tree = layout.projects + "/tree";
    ASSERT_TRUE(ws::claim(layout, {}, "demo", tree, 5s));
    const std::string body = ws::test::read_file(ws::claim_path(layout, "demo"));
    EXPECT_EQ(normalize_corpus(body, dir.path()), golden_body("project-claim")) << body;
    EXPECT_FALSE(body.ends_with("\n"));
}

TEST(ProjectClaim, ClaimPathAndClaims) {
    ws::Layout layout;
    layout.projects = "/state/projects";
    EXPECT_EQ(ws::claim_path(layout, "demo"), "/state/projects/demo.claim");
    EXPECT_EQ(ws::claim_claims("/srv/tree/"), std::vector<std::string>{"/srv/tree"});
    EXPECT_EQ(ws::claim_claims("/srv//a/./b/../c"), std::vector<std::string>{"/srv/a/c"});
    EXPECT_EQ(ws::claim_claims("../../x"), std::vector<std::string>{"../../x"});
    EXPECT_TRUE(ws::claim_claims("").empty());
}

TEST(ProjectClaim, CleanPathMatchesGoFilepathClean) {
    // Measured on go1.27.1 filepath.Clean.
    EXPECT_EQ(ws::clean_path(""), ".");
    EXPECT_EQ(ws::clean_path("/"), "/");
    EXPECT_EQ(ws::clean_path("///"), "/");
    EXPECT_EQ(ws::clean_path("a/b/"), "a/b");
    EXPECT_EQ(ws::clean_path("/a/../../b"), "/b");
    EXPECT_EQ(ws::clean_path("a/../.."), "..");
    EXPECT_EQ(ws::clean_path("./a"), "a");
    EXPECT_EQ(ws::clean_path("/a/./b/"), "/a/b");
}

TEST(ProjectClaim, OverlapsDirIsPrefixOrEqual) {
    EXPECT_TRUE(ws::overlaps_dir("/srv/a", "/srv/a"));
    EXPECT_TRUE(ws::overlaps_dir("/srv/a", "/srv/a/b"));
    EXPECT_TRUE(ws::overlaps_dir("/srv/a/b", "/srv/a"));
    EXPECT_FALSE(ws::overlaps_dir("/srv/a", "/srv/ab"));
    // "/srv" contains "/srv/a": Go's HasPrefix(a, b+"/") gives "/srv/" there.
    EXPECT_TRUE(ws::overlaps_dir("/srv/a", "/srv"));
}

TEST(ProjectClaim, ClipClientIsGoClipClient) {
    EXPECT_EQ(ws::clip_client("short"), "short");
    const std::string long_text(70, 'x');
    EXPECT_EQ(ws::clip_client(long_text), std::string(64, 'x') + "...(6 more bytes)");
    // Measured on go1.27.1 clipClient. A cut never splits a rune: 63 'a', then
    // a two-byte rune whose second byte is index 64, so the cut is at 63 and
    // the count is 67-63.
    const std::string rune_at_edge = std::string(63, 'a') + "\xc3\xa9" + "zz";
    EXPECT_EQ(ws::clip_client(rune_at_edge), std::string(63, 'a') + "...(4 more bytes)");
    // Measured on go1.27.1: the four invalid bytes become ONE U+FFFD (74 input
    // bytes, 73 valid), the cut keeps that whole and stops before the 'z'
    // (64 bytes), and "more bytes" counts against the ORIGINAL 74.
    const std::string invalid = std::string(60, 'a') + "\xff\xfe\xfd\xfc" + std::string(10, 'z');
    EXPECT_EQ(ws::clip_client(invalid), std::string(60, 'a') + "\xef\xbf\xbd" + "z...(10 more bytes)");
}

TEST(ProjectClaim, JoinProblemsCapsAtTenAndNamesTheRest) {
    std::vector<std::string> many;
    for (int i = 0; i < 13; ++i) {
        many.push_back("p" + std::to_string(i));
    }
    EXPECT_EQ(ws::join_problems(many),
              "p0; p1; p2; p3; p4; p5; p6; p7; p8; p9; and 3 more");
    EXPECT_EQ(ws::join_problems({"a", "b"}), "a; b");
    EXPECT_EQ(ws::join_problems({}), "");
    // One over-budget problem is cut to the budget and marked.
    const std::string huge(2000, 'h');
    const std::string cut = ws::join_problems({huge});
    EXPECT_TRUE(cut.ends_with("...(cut)")) << cut;
    // Measured on go1.27.1: cutJSON fills the budget minus the marker, so the
    // result is exactly kProblemsBudget bytes, marker included.
    EXPECT_EQ(cut.size(), ws::kProblemsBudget);
}

TEST(ProjectClaim, ReadClaimParsesTheGoldenBody) {
    ws::test::TempDir dir;
    const std::string path = dir("demo.claim");
    write_text(path, "[\"/a\",\"/b\"]");
    auto parsed = ws::read_claim(path);
    ASSERT_TRUE(parsed) << parsed.error().to_string();
    EXPECT_EQ(parsed->base, "demo.claim");
    EXPECT_EQ(parsed->dirs, (std::vector<std::string>{"/a", "/b"}));
}

TEST(ProjectClaim, ReadClaimAcceptsNullAsAnEmptySlice) {
    // Measured: json.Unmarshal([]byte("null"), &[]string) is a nil slice, no error.
    ws::test::TempDir dir;
    const std::string path = dir("x.claim");
    write_text(path, "null");
    auto parsed = ws::read_claim(path);
    ASSERT_TRUE(parsed) << parsed.error().to_string();
    EXPECT_TRUE(parsed->dirs.empty());
}

TEST(ProjectClaim, ReadClaimRefusesANonArrayWithGoWording) {
    // Measured on go1.27.1: json.Unmarshal([]byte(`{}`), &[]string) is
    // "json: cannot unmarshal object into Go value of type []string".
    ws::test::TempDir dir;
    const std::string path = dir("x.claim");
    write_text(path, "{}");
    auto parsed = ws::read_claim(path);
    ASSERT_FALSE(parsed);
    EXPECT_NE(parsed.error().to_string().find(
                  "up: read the claim " + path + ": json: cannot unmarshal object into Go value of type []string"),
              std::string::npos)
        << parsed.error().to_string();
}

TEST(ProjectClaim, ReadClaimRefusesANonStringElementWithGoWording) {
    // Measured on go1.27.1: json.Unmarshal([]byte(`["a",1]`), &[]string) is
    // "json: cannot unmarshal number into .1 of type string".
    ws::test::TempDir dir;
    const std::string path = dir("x.claim");
    write_text(path, "[\"a\",1]");
    auto parsed = ws::read_claim(path);
    ASSERT_FALSE(parsed);
    EXPECT_NE(parsed.error().to_string().find("json: cannot unmarshal number into .1 of type string"),
              std::string::npos)
        << parsed.error().to_string();
}

// claim_legacy_test.go: a claim file that still holds an entry the retired
// worktree mode wrote is refused at load, naming the file and the entry.
TEST(ProjectClaim, RetiredWorktreeEntryIsRefusedThenThePlainClaimBounds) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    const std::string other = layout.projects + "/other.claim";
    const std::string entry = "worktree:w-{name}-src:/srv/agents";
    write_text(other, "[\"/srv/other\",\"" + entry + "\"]");

    auto refused = ws::claim(layout, {}, "p", "/srv/p", 5s);
    ASSERT_FALSE(refused);
    const std::string msg = refused.error().to_string();
    for (const std::string &want : {std::string("other.claim"), entry, std::string("retired worktree mode")}) {
        EXPECT_NE(msg.find(want), std::string::npos) << msg << " does not name " << want;
    }
    // A refused up writes no claim of its own.
    EXPECT_TRUE(ws::test::read_file(ws::claim_path(layout, "p")).empty());

    // The same up once the entry is removed: the plain directory still bounds
    // the new path, and beside it the up proceeds.
    write_text(other, "[\"/srv/other\"]");
    auto inside = ws::claim(layout, {}, "p", "/srv/other/p", 5s);
    ASSERT_FALSE(inside);
    EXPECT_NE(inside.error().to_string().find("up: /srv/other/p overlaps the claim of project other: /srv/other"),
              std::string::npos)
        << inside.error().to_string();
    ASSERT_TRUE(ws::claim(layout, {}, "p", "/srv/p", 5s));
    EXPECT_EQ(ws::test::read_file(ws::claim_path(layout, "p")), "[\"/srv/p\"]");
}

TEST(ProjectClaim, OwnClaimFileDoesNotOverlapItself) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    ASSERT_TRUE(ws::claim(layout, {}, "demo", "/srv/tree", 5s));
    ASSERT_TRUE(ws::claim(layout, {}, "demo", "/srv/tree", 5s)) << "a second up of the same project must pass";
}

TEST(ProjectClaim, ProjectsRecordedWithoutAClaimFileStillBound) {
    // Go's projectNames/loadProject fallback (git_source.go:809-820): a project
    // recorded before claims existed claims what its record says.
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    const std::vector<ws::ClaimedProject> js = {{"old", {"/srv/old"}}};
    auto refused = ws::claim(layout, js, "p", "/srv/old/sub", 5s);
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.error().to_string().find("overlaps the claim of project old: /srv/old"), std::string::npos)
        << refused.error().to_string();
}

TEST(ProjectClaim, ClaimWaitsForTheProjectsLockAndRefusesAtTheDeadline) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    ASSERT_EQ(::mkdir((layout.state + "/locks").c_str(), 0700), 0);
    const std::string lock_path = layout.state + "/locks/projects.lock";
    const int held = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0600);
    ASSERT_GE(held, 0);
    // ::flock(2), not struct flock: <sys/file.h> puts both names in scope.
    ASSERT_EQ(::flock(held, LOCK_EX), 0);
    auto refused = ws::claim(layout, {}, "p", "/srv/p", 100ms);
    ASSERT_FALSE(refused) << "claim ran without the projects lock; two ups could claim one directory";
    EXPECT_EQ(refused.error().errno_value, ETIMEDOUT);
    ASSERT_EQ(::flock(held, LOCK_UN), 0);
    ::close(held);
    ASSERT_TRUE(ws::claim(layout, {}, "p", "/srv/p", 100ms));
}

TEST(ProjectClaim, ListClaimsSkipsOtherFilesAndSorts) {
    ws::test::TempDir dir;
    const ws::Layout layout = layout_of(dir.path());
    make_layout(layout);
    write_text(layout.projects + "/b.claim", "[\"/b\"]");
    write_text(layout.projects + "/a.claim", "[\"/a\"]");
    write_text(layout.projects + "/a.json", "{}");
    write_text(layout.projects + "/.hidden.claim", "[\"/h\"]");
    auto claims = ws::list_claims(layout);
    ASSERT_TRUE(claims) << claims.error().to_string();
    ASSERT_EQ(claims->size(), 2u);
    EXPECT_EQ(claims->at(0).base, "a.claim");
    EXPECT_EQ(claims->at(1).base, "b.claim");
}

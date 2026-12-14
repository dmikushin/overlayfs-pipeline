// SPDX-License-Identifier: GPL-2.0-or-later
//
// The project claim file (port of internal/engine git_source.go claim,
// 762-843): projects/<name>.claim holds a JSON array of the directories a
// project file claims, written by writeAtomic with no trailing newline. claim
// runs under the global projects lock, so two ups cannot both claim one
// directory; a claim stays until down -purge.
//
// The scan covers the claim files on disk and the projects it is handed
// (Go's projectNames/loadProject fallback): this port has no project loader,
// so the caller passes what it loaded, and a project it could not load is
// named instead.

#pragma once

#include <chrono>
#include <cstddef>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/atomic_write.hpp"
#include "core/journal.hpp"

namespace ws {

/// legacyWorktreeClaimPrefix marks a claim entry the retired worktree mode
/// wrote ("worktree:<pattern>:<root>"). Nothing writes one any more; a claim
/// that holds one is refused, so an operator rewrites it instead of the entry
/// being read to nobody's effect.
inline constexpr std::string_view kLegacyWorktreeClaimPrefix = "worktree:";

/// clientClip (Go's argv.go:282): a value quoted in a refusal is its first 64
/// bytes, then "...(<n> more bytes)" cut on a rune boundary.
inline constexpr std::size_t kClientClip = 64;

/// jsonSize / cutJSON (Go's project.go): the bytes a string takes inside a
/// JSON string, and its longest prefix within N of those bytes.
std::size_t json_size(std::string_view s);
std::string cut_json(std::string_view s, std::size_t n);

/// joinProblems' limits (Go's project.go:156-157).
inline constexpr std::size_t kMaxProblems = 10;
inline constexpr std::size_t kProblemsBudget = 730;

/// claim_path: <projects>/<name>.claim (filepath.Join).
std::string claim_path(const Layout &layout, std::string_view name);

/// claim_claims: the directories a project file claims by its path field: its
/// path cleaned (filepath.Clean), or nothing when it names none.
std::vector<std::string> claim_claims(std::string_view path);

/// claim_body: what claim writes for MINE. Go marshals a nil slice as `null`
/// and an empty literal slice as `[]`; claims() returns nil for a project with
/// no path, so an empty MINE is `null`. No trailing newline.
std::string claim_body(const std::vector<std::string> &mine);

/// clean_path: Go's filepath.Clean (lexical, `.` and `..` resolved, no doubled
/// or trailing separator, "" becomes ".").
std::string clean_path(std::string_view path);

/// clip_client: Go's clipClient (argv.go:284-289) around cutUTF8 (291-302).
/// The length test and the "more bytes" count use the ORIGINAL byte count; a
/// string whose valid form is shorter than kClientClip is returned whole.
std::string clip_client(std::string_view text);

/// parse_claim decodes claim file TEXT the way Go's `var dirs []string;
/// json.Unmarshal(data, &dirs)` does, with Go's own refusal text. The scan is
/// sequential over the ORIGINAL text, as encoding/json's is: the first syntax
/// error stops it. An element the value cannot take is reported only once the
/// whole document has parsed, so a syntax error after a bad element wins
/// (measured: `["a",1}` is "'}' after array element", not the type error).
/// The shared json_go parser refuses numbers with a fraction,
/// which Go accepts here and then refuses as an element, so this reader scans
/// instead of reusing it.
std::expected<std::vector<std::string>, std::string> parse_claim(std::string_view text);

/// overlaps_dir (Go's overlapsDir, project.go:1137): one path equals,
/// contains or lies inside the other.
bool overlaps_dir(std::string_view a, std::string_view b);

/// Go's joinProblems (project.go:160): the refusals joined by "; ", at most
/// kMaxProblems listed and within kProblemsBudget JSON bytes; the rest are
/// counted as "; and N more"; a single over-budget refusal is cut.
std::string join_problems(const std::vector<std::string> &problems);

/// The parsed body of one claim file.
struct ClaimFile {
    /// filepath.Base of the file: <name>.claim.
    std::string base;
    /// The directories, in file order. A JSON null is an empty list.
    std::vector<std::string> dirs;
    bool operator==(const ClaimFile &) const = default;
};

/// read_claim parses one claim file the way claim does: json.Unmarshal into a
/// []string, then the retired-mode check over every entry. A read failure is
/// a bare errno (Go returns os.ReadFile's error as it is; a directory is
/// EISDIR, as Go's ReadFile returns). A JSON error is Go's sentence "up: read
/// the claim <path>: <encoding/json error>", worded as Go words it. A
/// worktree: entry is the retirement refusal. Go quotes clipClient(entry)
/// with %q (git_source.go:804), not the raw entry and not a bare clip.
std::expected<ClaimFile, IoError> read_claim(std::string_view path);

/// list_claims: filepath.Glob(<projects>/*.claim) order, which is sorted, each
/// file parsed by read_claim. filepath.Match's '*' matches a leading dot
/// (measured on go1.27.1: ".hidden.claim" is a match), so a dotfile is read.
/// A <projects> that is not a directory matches nothing with no error, as
/// Glob reports it (a regular file reads as empty here), and the up then
/// fails at the write. The first failure stops the scan.
std::expected<std::vector<ClaimFile>, IoError> list_claims(const Layout &layout);

/// One record of the fallback pass, standing in for Go's loadProject: the
/// project's name and the directories its file claims.
using ClaimedProject = std::pair<std::string, std::vector<std::string>>;

/// claim_overlaps is claim's overlap scan (git_source.go:821-837): MINE are
/// the directories the new project claims; CLAIMED are the claim files, in
/// list_claims order; JS are the projects with no claim file yet, in name
/// order (append order decides the refusal's order). The project itself is
/// left out by NAME, as in Go.
std::expected<std::vector<std::string>, IoError> claim_overlaps(
    const std::vector<std::string> &mine, const std::vector<ClaimFile> &claimed,
    const std::vector<ClaimedProject> &js, std::string_view project);

/// claim records the directories a project file claims (git_source.go:782),
/// refusing any that overlaps another project's. It takes the projects lock
/// under <state>/locks named "projects.lock" (Go lockFile), scans, and writes
/// the claim through atomic_write. LOCK_TIMEOUT is Go's cfg.lockWait().
/// BROKEN names the projects the caller's pass over <projects>/*.json could
/// not load (skipBrokenProject); they make no claim and are logged here, as
/// Go logs them from that pass.
std::expected<void, IoError> claim(const Layout &layout, const std::vector<ClaimedProject> &js,
                                   std::string_view project, std::string_view path,
                                   std::chrono::milliseconds lock_timeout);

} // namespace ws

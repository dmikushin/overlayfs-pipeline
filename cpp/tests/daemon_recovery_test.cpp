// SPDX-License-Identifier: GPL-2.0-or-later
//
// The daemon's start over a state a kill left behind: the store recovery of
// daemon.go startAttempt, loadRestores, and the recovery pass of
// startMaintenance at the start and every reap interval (journal.go:51-62).
//
// The expectations below are Go's for this exact fixture, recorded by running
// the Go daemon on it (the probe is recorded in the branch's report); no value
// here is this port's own output.
//
// The fixture, one leftover per wired step and for the start-time recovery:
//   state/boot-id           another boot's id       -> resetBoot clears leases and mnt
//   state/store-id, root/.store-id  different ids   -> a store-loss record, head gone
//   state/head              "not a snapshot"        -> removed by the recovery
//   state/ups/alpha.json    a killed up, no record  -> rolled back
//   state/ups/beta.json     a killed up, no record  -> rolled back
//   state/archives/a1.json  a killed archive        -> partial removed, journal gone
//   state/releases/gone     a killed down           -> the down is rolled (its
//                                                      project loads by its JSON), journal gone
//   state/.alpha.json-123   an atomic temp, 2 min   -> swept
//   state/.beta.json-45     an atomic temp, now     -> kept (a live writer's)
//   projects/.incoming/sp1  a spool file, 2 min     -> swept
//   projects/.incoming/sp2  a spool file, now       -> kept
//   projects/alpha.git/objects/incoming-q, 2 min    -> swept
//   projects/alpha.git/objects/incoming-r, now      -> kept
//
// Nothing here is Go's daemon output. A Go test of this fixture (the branch's
// report, go probe) ran the same steps and left the same state; the strings
// below are journal.go's and storeloss.go's, quoted.

#include "core/atomic_write.hpp"
#include "core/journal.hpp"
#include "core/store_loss.hpp"
#include "support.hpp"

#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <chrono>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace {

constexpr time_t kPast = 120;

std::string slurp(const std::string &path) { return ws::test::read_file(path); }

bool exists(const std::string &path) {
    struct stat st {};
    return ::lstat(path.c_str(), &st) == 0;
}

void mkdirs(const std::string &path) { ::mkdir(path.c_str(), 0700); }

void put(const std::string &path, const std::string &bytes, time_t age = 0) {
    const int fd = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) {
        return;
    }
    (void)::write(fd, bytes.data(), bytes.size());
    ::close(fd);
    if (age > 0) {
        const struct timespec times[2] = {{0, 0}, {::time(nullptr) - age, 0}};
        ::utimensat(AT_FDCWD, path.c_str(), times, 0);
    }
}

// A repository as `git init` makes one, minus its object database: the
// quarantine sweep lists, and the rollback removes the whole directory.
void git_repo(const std::string &repo) {
    mkdirs(repo);
    mkdirs(repo + "/objects");
    mkdirs(repo + "/objects/pack");
    mkdirs(repo + "/refs");
    mkdirs(repo + "/refs/heads");
    put(repo + "/HEAD", "ref: refs/heads/main\n");
}

struct Fixture {
    ws::test::TempDir *dir = nullptr;
    std::string root;
    std::string config;
    std::string state() const { return root + "/state"; }
    std::string projects() const { return root + "/projects"; }
    std::string s(const std::string &rest) const { return root + "/" + rest; }
};

// Writes the whole fixture under DIR and names every leftover it wrote, so a
// test can assert each one is gone (or kept).
Fixture make_fixture(ws::test::TempDir &dir) {
    Fixture f;
    f.dir = &dir;
    f.root = dir.path();
    f.config = ws::test::write_corpus_config(f.root);
    const std::string st = f.state();
    const std::string pj = f.projects();
    mkdirs(st + "/ups");
    mkdirs(st + "/archives");
    mkdirs(st + "/releases");
    mkdirs(st + "/claims");
    mkdirs(st + "/leases");
    mkdirs(st + "/mnt");
    mkdirs(pj + "/.incoming");
    // A state written under another boot (resetBoot's first branch).
    put(st + "/boot-id", "00000000-0000-0000-0000-000000000000\n");
    // The store's id no longer matches the recorded one: a loss.
    put(st + "/store-id", "11111111111111111111111111111111\n");
    put(f.s("root/.store-id"), "22222222222222222222222222222222\n");
    put(st + "/head", "not a snapshot\n");
    // resetBoot removes every lease and mount point of the old boot.
    put(st + "/leases/orphan.lease", "");
    mkdirs(st + "/mnt/orphan");
    // A killed up of a project with no record: rolled back. Go's
    // beginUpJournal writes the map with its keys sorted (paths, pid,
    // project), which is the shape this file has.
    const std::string claim = st + "/claims/alpha";
    const std::string alpha_paths =
        "{\"paths\":[\"" + pj + "/alpha.git\",\"" + pj + "/alpha.git.new\",\"" + pj + "/alpha.modules\",\"" +
        pj + "/alpha.modules-live\",\"" + claim + "\"],\"pid\":999999,\"project\":\"alpha\"}\n";
    put(st + "/ups/alpha.json", alpha_paths, kPast);
    git_repo(pj + "/alpha.git");
    mkdirs(pj + "/alpha.modules");
    put(claim, "{\"project\":\"alpha\"}\n");
    put(st + "/ups/beta.json",
        "{\"paths\":[\"" + pj + "/beta.git\",\"" + pj + "/beta.git.new\",\"" + pj + "/beta.modules\",\"" + pj +
            "/beta.modules-live\",\"" + st + "/claims/beta\"],\"pid\":999999,\"project\":\"beta\"}\n",
        kPast);
    git_repo(pj + "/beta.git");
    // A killed archive: finishArchives removes the named partial, then the
    // journal.
    const std::string partial = f.s("output.tar.partial-a1");
    mkdirs(f.s("output.tar"));
    put(partial, "half an archive\n");
    put(st + "/archives/a1.json", "{\"partial\":\"" + partial + "\"}\n", kPast);
    // A killed down: its record loads and says down, so finishReleases
    // releases its snapshots. The record is Go's projectState JSON with the
    // state.go's fields the loader reads; the release itself finds no store
    // socket and is logged, not fatal, and the journal goes either way? No:
    // a failed release keeps it (git_source.go down's releaseProjectSnapshots
    // over the plugin socket, which this fixture has none of).
    put(st + "/releases/gone", "down\n", kPast);
    // writeAtomic temporaries (".<base>-<digits>", the age filter a minute).
    put(st + "/.alpha.json-123", "{\"file\":\"", kPast);
    put(st + "/.beta.json-45", "{\"file\":\"");
    // Spool files: a live spool unlinks its own at once.
    put(pj + "/.incoming/sp1", "pack bytes", kPast);
    put(pj + "/.incoming/sp2", "pack bytes");
    // receiveObjectsFrom quarantines: a killed one and a live one.
    mkdirs(pj + "/alpha.git/objects/incoming-q");
    put(pj + "/alpha.git/objects/incoming-q/tmp_pack_1", "object bytes", kPast);
    mkdirs(pj + "/alpha.git/objects/incoming-r");
    put(pj + "/alpha.git/objects/incoming-r/tmp_pack_1", "object bytes");
    // A lock older than an hour and one younger: sweepGitLocks is not
    // registered here (no C++ counterpart), so both stay.
    put(pj + "/alpha.git/HEAD.lock", "", 2 * 3600);
    // A restore series: loadRestores reads it (the series is resumed with its
    // attempt count), and the file stays.
    mkdirs(st + "/restore");
    put(st + "/restore/gamma.json", "{\"since\":\"2026-01-01T00:00:00Z\",\"attempts\":3,\"next\":\"2026-01-01T00:10:00Z\"}\n");
    return f;
}

} // namespace

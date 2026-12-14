// SPDX-License-Identifier: GPL-2.0-or-later
//
// The in-process seed (overlay_seed.cpp / internal/engine/overlay_base.go
// overlaySeed). The oracle for the extracted tree is GNU tar extraction of the
// same tar (see the slice's probe/oracle_tree.py, run under umask 0022): what
// the tar puts on disk is what the seed must put in the snapshot.
//
// Every archive is built by the test, so the sha256 its marker carries is the
// hash of the bytes the test just wrote, not a stored constant. The Go rules
// the cases hold the seed to:
//
//   overlaySeed: a committed snapshot under KEY is reused only when <N>.seeded
//     names this tar's sha256 (overlaySeededFrom); without it, or with another
//     sha, the snapshot is removed and seeded again. The seed allocates a new
//     active snapshot only when it does not reuse.
//   publication.go runBuild: the active snapshot is "build-" + newID(), 32
//     lowercase hex digits - the name the GC's managed rule owns. Which name
//     the seed asks for is not observable from outside the store: what is
//     held here is that it asks for exactly one, prepares it fresh, and that a
//     failed one is rolled back.
//   R15: header modes are kept under any umask (tar --preserve-permissions).
//   overlaySeed's parent: none; a version is the tar the client sent, not a
//     layer over the version before it.

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "core/handover.hpp"
#include "core/overlay_base.hpp"
#include "core/overlay_seed.hpp"
#include "core/snapstore.hpp"
#include "support.hpp"
#include "sys/stdfs.hpp"

#ifndef WS_CPP_TESTDATA
#error "WS_CPP_TESTDATA: cpp/tests/testdata of this source tree"
#endif

namespace {

ws::OverlayConfig seed_config(const std::string &root) {
    ws::OverlayConfig cfg;
    cfg.layout.root = root + "/root";
    cfg.layout.state = root + "/state";
    cfg.layout.projects = root + "/projects";
    for (const std::string &dir : {cfg.layout.root, cfg.layout.state, cfg.layout.projects}) {
        std::filesystem::create_directories(dir);
    }
    return cfg;
}

// One member of a tar the test writes.
struct TarEntry {
    std::string name;
    char typeflag = '0';
    unsigned mode = 0644;
    std::string data;
    std::string target;
};

void put_field(std::string &header, std::size_t at, std::size_t width, const char *text) {
    const std::size_t n = std::min(width, std::strlen(text));
    std::memcpy(&header[at], text, n);
}

// A ustar header, checksummed as Python's tarfile and GNU tar write it.
std::string tar_header(const TarEntry &entry) {
    std::string header(512, '\0');
    char octal[32];
    put_field(header, 0, 100, entry.name.c_str());
    std::snprintf(octal, sizeof octal, "%07o", entry.mode & 07777);
    put_field(header, 100, 8, octal);
    std::snprintf(octal, sizeof octal, "0000000"); // uid, gid: the build user's, as tar --no-same-owner reads them
    put_field(header, 108, 8, octal);
    put_field(header, 116, 8, octal);
    const std::size_t size = entry.typeflag == '0' ? entry.data.size() : 0;
    std::snprintf(octal, sizeof octal, "%011o", static_cast<unsigned>(size));
    put_field(header, 124, 12, octal);
    std::snprintf(octal, sizeof octal, "%011o", 0); // mtime
    put_field(header, 136, 12, octal);
    header[156] = entry.typeflag;
    if (entry.typeflag == '2') {
        put_field(header, 157, 100, entry.target.c_str());
    }
    std::memcpy(&header[257], "ustar", 6);
    std::memcpy(&header[263], "00", 2);
    put_field(header, 329, 8, "0000000"); // devmajor
    put_field(header, 337, 8, "0000000"); // devminor
    std::memset(&header[148], ' ', 8);
    unsigned sum = 0;
    for (unsigned char c : header) {
        sum += c;
    }
    std::snprintf(octal, sizeof octal, "%06o", sum);
    put_field(header, 148, 6, octal);
    header[154] = '\0';
    header[155] = ' ';
    return header;
}

std::string build_tar(const std::vector<TarEntry> &entries) {
    std::string tar;
    for (const TarEntry &entry : entries) {
        tar += tar_header(entry);
        if (entry.typeflag == '0') {
            tar += entry.data;
            const std::size_t pad = (512 - entry.data.size() % 512) % 512;
            tar.append(pad, '\0');
        }
    }
    tar.append(1024, '\0'); // end of archive: two zero blocks
    return tar;
}

// d/, d/f.txt, d/sub/, d/sub/run.sh, d/sub/link, ro.txt, abs, usr/bin/bash.
// The paths, types, modes and symlink targets the seed writes are the ones
// GNU tar --no-same-owner extracts under umask 0022 (probe/oracle_tree.py):
// named members get the header mode, and usr, usr/bin - parents named only
// through a symlink's target path - are created by the extraction.
std::string good_tar() {
    return build_tar({
        {"d/", '5', 0755, "", ""},
        {"d/f.txt", '0', 0644, "hello\n", ""},
        {"d/sub/", '5', 0700, "", ""},
        {"d/sub/run.sh", '0', 0755, "#!/bin/sh\n", ""},
        {"d/sub/link", '2', 0777, "", "../f.txt"},
        {"ro.txt", '0', 0400, "x", ""},
        {"abs", '2', 0777, "", "/etc/hostname"},
        {"usr/bin/bash", '2', 0777, "", "/usr/bin/bash"},
    });
}

// good2: a smaller tree with other content for d/f.txt.
std::string good2_tar() {
    return build_tar({
        {"d/", '5', 0755, "", ""},
        {"d/f.txt", '0', 0644, "second\n", ""},
        {"ro.txt", '0', 0400, "y", ""},
    });
}

// R15's four modes, each a named member or the directory holding one.
std::string modes_tar() {
    return build_tar({
        {"bin/", '5', 0755, "", ""},
        {"bin/pinned", '0', 0644, "p\n", ""},
        {"mode.bin", '0', 0664, "m", ""},
        {"open.txt", '0', 0644, "o", ""},
        {"secret", '0', 0700, "s", ""},
        {"tool.sh", '0', 0755, "#!/bin/sh\n", ""},
    });
}

std::string render_modes() {
    return "D bin 0755\n"
           "F bin/pinned 0644\n"
           "F mode.bin 0664\n"
           "F open.txt 0644\n"
           "F secret 0700\n"
           "F tool.sh 0755\n";
}

// Install BYTES as version N's tar (what the archive step leaves behind) and
// call the seed with its sha256, as overlay_up does.
std::expected<void, ws::IoError> seed_bytes(ws::SnapshotStore &store, const ws::OverlayConfig &cfg,
                                            const ws::OverlayProject &project, const std::string &bytes, int64_t n) {
    const std::string tar_path = ws::overlay_tar_path(cfg, project.name, n);
    std::filesystem::create_directories(std::filesystem::path(tar_path).parent_path());
    auto wrote = ovl::sys::stdfs::write(tar_path, bytes);
    if (!wrote) {
        return std::unexpected(ws::IoError{wrote.error()});
    }
    const std::string key = ws::overlay_version_key(project.name, project.epoch, n);
    auto fn = ws::fill_overlay_seed(store, cfg, project.owner);
    return fn(project, key, n, ws::handover::sha256_hex(bytes));
}

struct Entry {
    char type = '?';
    std::string rel;
    unsigned mode = 0;
    std::string target; // symlink target
};

// Every entry below ROOT, relative, sorted: D/F/L, mode (symlinks 0777).
std::vector<Entry> tree_of(const std::string &root) {
    std::vector<Entry> out;
    std::function<void(const std::string &)> walk = [&](const std::string &rel) {
        const std::string dir = rel.empty() ? root : root + "/" + rel;
        DIR *listing = ::opendir(dir.c_str());
        if (listing == nullptr) {
            return;
        }
        std::vector<std::string> names;
        while (const dirent *entry = ::readdir(listing)) {
            const std::string name(entry->d_name);
            if (name != "." && name != "..") {
                names.push_back(name);
            }
        }
        ::closedir(listing);
        std::sort(names.begin(), names.end());
        for (const std::string &name : names) {
            const std::string child = rel.empty() ? name : rel + "/" + name;
            const std::string path = root + "/" + child;
            struct stat st {};
            if (::lstat(path.c_str(), &st) != 0) {
                continue;
            }
            Entry e;
            e.rel = child;
            if (S_ISDIR(st.st_mode)) {
                e.type = 'D';
                e.mode = st.st_mode & 07777;
                out.push_back(e);
                walk(child);
            } else if (S_ISLNK(st.st_mode)) {
                e.type = 'L';
                e.mode = 0777;
                std::vector<char> buf(4096);
                const ssize_t n = ::readlink(path.c_str(), buf.data(), buf.size());
                if (n > 0) {
                    e.target.assign(buf.data(), static_cast<std::size_t>(n));
                }
                out.push_back(e);
            } else if (S_ISREG(st.st_mode)) {
                e.type = 'F';
                e.mode = st.st_mode & 07777;
                out.push_back(e);
            }
        }
    };
    walk("");
    std::sort(out.begin(), out.end(), [](const Entry &a, const Entry &b) { return a.rel < b.rel; });
    return out;
}

std::string render(const std::vector<Entry> &tree) {
    std::string out;
    for (const Entry &e : tree) {
        out.push_back(e.type);
        out.push_back(' ');
        out += e.rel;
        out.push_back(' ');
        char mode[8];
        std::snprintf(mode, sizeof mode, "%04o", e.mode);
        out += mode;
        if (e.type == 'L') {
            out.push_back(' ');
            out += e.target;
        }
        out.push_back('\n');
    }
    return out;
}

// The test's own umask, restored on exit.
struct Umask {
    mode_t previous;
    explicit Umask(mode_t mask) : previous(::umask(mask)) {}
    ~Umask() { ::umask(previous); }
    Umask(const Umask &) = delete;
    Umask &operator=(const Umask &) = delete;
};

// The committed snapshot's one tree, rendered.
std::string committed_tree(ws::SnapshotStore &store, const std::string &key) {
    auto mounts = store.mounts(key);
    if (!mounts || mounts->size() != 1) {
        return "<no committed tree>";
    }
    return render(tree_of((*mounts)[0].source));
}

// Every snapshot the store lists, "<name>:<kind>", sorted.
std::vector<std::string> snapshots(ws::SnapshotStore &store) {
    std::vector<std::string> out;
    (void)store.walk([&](const ws::SnapInfo &info) -> std::expected<void, ws::SnapError> {
        out.push_back(info.name + ":" + std::string(ws::snap_kind_label(info.kind)));
        return {};
    });
    std::sort(out.begin(), out.end());
    return out;
}

// A fresh handle on the store: a removal's in-flight record makes this
// handle's later calls refuse, and the next caller opens the store anew.
std::expected<ws::SnapshotStore, ws::SnapError> reopen(const ws::OverlayConfig &cfg) {
    return ws::SnapshotStore::open_meta(cfg.layout.root);
}

// The name of the N-th snapshot directory the store allocated, by id.
std::string allocated_name(ws::SnapshotStore &store, int n) {
    DIR *listing = ::opendir((store.root() + "/snapshots").c_str());
    if (listing == nullptr) {
        return "<unreadable>";
    }
    std::vector<std::string> dirs;
    while (const dirent *entry = ::readdir(listing)) {
        const std::string name(entry->d_name);
        if (name != "." && name != "..") {
            dirs.push_back(name);
        }
    }
    ::closedir(listing);
    std::sort(dirs.begin(), dirs.end(), [](const std::string &a, const std::string &b) {
        return std::stoi(a) < std::stoi(b);
    });
    if (dirs.size() < static_cast<std::size_t>(n)) {
        return "<absent>";
    }
    return dirs[static_cast<std::size_t>(n - 1)];
}

} // namespace

TEST(OverlaySeed, GoodTarExtractsTheOracleTree) {
    const Umask umask(0022);
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = seed_config(dir.path());
    auto store = ws::SnapshotStore::open_meta(cfg.layout.root);
    ASSERT_TRUE(store) << store.error().text;
    ws::OverlayProject project;
    project.name = "proj";
    project.path = dir.path() + "/target";
    auto seeded = seed_bytes(*store, cfg, project, good_tar(), 1);
    ASSERT_TRUE(seeded) << seeded.error().text;
    const std::string key = ws::overlay_version_key(project.name, project.epoch, 1);
    auto info = store->stat(key);
    ASSERT_TRUE(info) << info.error().text;
    EXPECT_EQ(info->kind, ws::SnapKind::Committed);
    EXPECT_TRUE(info->parent.empty()) << info->parent;

    auto mounts = store->mounts(key);
    ASSERT_TRUE(mounts) << mounts.error().text;
    ASSERT_EQ(mounts->size(), 1u);
    const std::vector<Entry> got = tree_of((*mounts)[0].source);

    const std::vector<Entry> want = {
        {'L', "abs", 0777, "/etc/hostname"},
        {'D', "d", 0755, ""},
        {'F', "d/f.txt", 0644, ""},
        {'D', "d/sub", 0700, ""},
        {'L', "d/sub/link", 0777, "../f.txt"},
        {'F', "d/sub/run.sh", 0755, ""},
        {'F', "ro.txt", 0400, ""},
        {'D', "usr", 0755, ""},
        {'D', "usr/bin", 0755, ""},
        {'L', "usr/bin/bash", 0777, "/usr/bin/bash"},
    };
    EXPECT_EQ(render(got), render(want));
    EXPECT_EQ(ws::test::read_file((*mounts)[0].source + "/ro.txt"), "x");
    EXPECT_EQ(ws::test::read_file((*mounts)[0].source + "/d/f.txt"), "hello\n");
    EXPECT_EQ(ws::test::read_file((*mounts)[0].source + "/d/sub/run.sh"), "#!/bin/sh\n");
}

// 1. overlaySeed's marker: a committed snapshot the marker names THIS tar's
// sha256 is reused as it is; without the marker, or with another sha, it is
// removed and seeded again.
TEST(OverlaySeed, MarkerProvesTheCommittedSnapshot) {
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = seed_config(dir.path());
    auto store = ws::SnapshotStore::open_meta(cfg.layout.root);
    ASSERT_TRUE(store) << store.error().text;
    ws::OverlayProject project;
    project.name = "proj";
    project.path = dir.path() + "/target";
    const std::string key = ws::overlay_version_key(project.name, project.epoch, 1);
    // "second" is the tar whose sha the marker names, "first" the one the
    // stored snapshot was made from: seeding FIRST with the marker naming
    // SECOND is the state a retry with another tar finds.
    const std::string first = good2_tar();
    const std::string second = good_tar();
    const std::string marker = ws::overlay_seeded_path(cfg, project.name, 1);

    // A proven snapshot is kept: what the seed wrote and a file the test adds
    // stay, and the tar is not read again (it is gone).
    ASSERT_TRUE(seed_bytes(*store, cfg, project, second, 1)) << "first seed";
    auto mounts = store->mounts(key);
    ASSERT_TRUE(mounts) << mounts.error().text;
    const std::string upper = (*mounts)[0].source;
    ASSERT_TRUE(ovl::sys::stdfs::write(upper + "/kept", "k\n"));
    ASSERT_TRUE(ovl::sys::stdfs::write(marker, ws::handover::sha256_hex(first) + "\n"));
    ASSERT_TRUE(ovl::sys::stdfs::remove_file(ws::overlay_tar_path(cfg, project.name, 1)));
    auto reused = seed_bytes(*store, cfg, project, first, 1);
    ASSERT_TRUE(reused) << reused.error().text;
    EXPECT_EQ(ws::test::read_file(upper + "/kept"), "k\n") << "a proven snapshot was seeded again";
    // No second snapshot directory was allocated: the reused one is the only.
    EXPECT_EQ(allocated_name(*store, 2), "<absent>");

    // A marker naming another sha: removed and seeded again - the member the
    // new tar dropped is gone, its content replaced.
    store = reopen(cfg);
    ASSERT_TRUE(store) << store.error().text;
    ASSERT_TRUE(seed_bytes(*store, cfg, project, first, 1)) << "reinstall the first tar";
    ASSERT_TRUE(ovl::sys::stdfs::write(marker, ws::handover::sha256_hex(second) + "\n"));
    auto replaced = seed_bytes(*store, cfg, project, second, 1);
    ASSERT_TRUE(replaced) << replaced.error().text;
    store = reopen(cfg);
    ASSERT_TRUE(store) << store.error().text;
    const std::string replaced_tree = committed_tree(*store, key);
    EXPECT_NE(replaced_tree.find("d/f.txt 0644"), std::string::npos) << replaced_tree;
    EXPECT_NE(replaced_tree.find("d/sub/run.sh"), std::string::npos) << replaced_tree;

    // A missing marker: seeded again too, with the tree the other sha's tar
    // makes (good2 has no run.sh and other content).
    EXPECT_EQ(ws::test::read_file(marker), ws::handover::sha256_hex(second) + "\n") << "the replaced seed's marker";
    ASSERT_TRUE(ovl::sys::stdfs::remove_file(marker));
    ASSERT_TRUE(seed_bytes(*store, cfg, project, first, 1)) << "without the marker";
    store = reopen(cfg);
    ASSERT_TRUE(store) << store.error().text;
    const std::string unproven = committed_tree(*store, key);
    EXPECT_EQ(unproven.find("d/sub/run.sh"), std::string::npos) << unproven;
    EXPECT_NE(unproven.find("ro.txt 0400"), std::string::npos) << unproven;

    // The seed writes no marker of its own: overlay_up writes it after the
    // seed returns.
    EXPECT_FALSE(std::filesystem::exists(marker));
}

// 2. The seed prepares its own active snapshot (Go's "build-"+newID(),
// publication.go runBuild) and commits the version over it: the version is
// committed, one fresh snapshot was prepared, and a prepare that fails after
// the name is chosen and before its record is saved keeps its directory,
// which a fresh store rolls back.
TEST(OverlaySeed, ActiveSnapshotIsBuildPlusThirtyTwoHex) {
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = seed_config(dir.path());
    auto store = ws::SnapshotStore::open_meta(cfg.layout.root);
    ASSERT_TRUE(store) << store.error().text;
    ws::OverlayProject project;
    project.name = "proj";
    project.path = dir.path() + "/target";
    const std::string key = ws::overlay_version_key(project.name, project.epoch, 1);

    ws::SnapFaultFn previous = ws::snap_fault_before_rename;
    struct Restore {
        ws::SnapFaultFn *slot;
        ws::SnapFaultFn previous;
        ~Restore() { *slot = previous; }
    } restore{&ws::snap_fault_before_rename, previous};

    const std::string tar = good_tar();
    const std::string tar_path = ws::overlay_tar_path(cfg, project.name, 1);
    std::filesystem::create_directories(std::filesystem::path(tar_path).parent_path());
    ASSERT_TRUE(ovl::sys::stdfs::write(tar_path, tar));
    ws::snap_fault_before_rename = [](std::string_view path) -> std::string {
        if (path.substr(path.rfind('/') + 1) == "metadata.db") {
            return "probe: rename not reached";
        }
        return {};
    };
    auto fn = ws::fill_overlay_seed(*store, cfg, project.owner);
    auto ran = fn(project, key, 1, ws::handover::sha256_hex(tar));
    ws::snap_fault_before_rename = previous;
    ASSERT_FALSE(ran) << "a prepare that left no record was reported as a seed";
    EXPECT_NE(ran.error().to_string().find("rename not reached"), std::string::npos) << ran.error().to_string();

    // A fresh store rolls the failed prepare back, and the next call seeds
    // under a name of its own: nothing of the failed attempt survives.
    store = reopen(cfg);
    ASSERT_TRUE(store) << store.error().text;
    auto seeded = seed_bytes(*store, cfg, project, tar, 1);
    ASSERT_TRUE(seeded) << seeded.error().text;
    EXPECT_EQ(snapshots(*store), std::vector<std::string>{key + ":Committed"});

    // Every snapshot directory the store made is accounted for by the
    // document: the seed left no prepared-and-forgotten one behind.
    ASSERT_EQ(allocated_name(*store, 2), "<absent>");
}

// 4. No parent: the version rests on nothing, so a member the new tar dropped
// cannot be visible through a lower. Both versions are in one store, so the
// second would have the first to rest on if a parent were resolved at all.
TEST(OverlaySeed, VersionHasNoParent) {
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = seed_config(dir.path());
    auto store = ws::SnapshotStore::open_meta(cfg.layout.root);
    ASSERT_TRUE(store) << store.error().text;
    ws::OverlayProject project;
    project.name = "proj";
    project.path = dir.path() + "/target";
    ASSERT_TRUE(seed_bytes(*store, cfg, project, good_tar(), 1)) << "version 1";
    ASSERT_TRUE(seed_bytes(*store, cfg, project, good2_tar(), 2)) << "version 2";
    const std::string key = ws::overlay_version_key(project.name, project.epoch, 2);
    auto info = store->stat(key);
    ASSERT_TRUE(info) << info.error().text;
    EXPECT_TRUE(info->parent.empty()) << info->parent;
    EXPECT_EQ(committed_tree(*store, key).find("d/sub/run.sh"), std::string::npos);
}

// 3. R15: under umask 0027 the header modes are kept, as Go's
// tar --preserve-permissions keeps them: 0755, 0644, 0664, 0700 stay
// themselves.
TEST(OverlaySeed, HeaderModesSurviveUmask0027) {
    const Umask umask(0027);
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = seed_config(dir.path());
    auto store = ws::SnapshotStore::open_meta(cfg.layout.root);
    ASSERT_TRUE(store) << store.error().text;
    ws::OverlayProject project;
    project.name = "proj";
    project.path = dir.path() + "/target";
    ASSERT_TRUE(seed_bytes(*store, cfg, project, modes_tar(), 1)) << "seed";
    const std::string key = ws::overlay_version_key(project.name, project.epoch, 1);
    EXPECT_EQ(committed_tree(*store, key), render_modes());
}

// 5. A failure after prepare and after the extraction started - the tar needs
// a directory below a file it just wrote - leaves neither the committed
// snapshot nor the active one.
TEST(OverlaySeed, FailureAfterExtractionStartedLeavesNoSnapshot) {
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = seed_config(dir.path());
    auto store = ws::SnapshotStore::open_meta(cfg.layout.root);
    ASSERT_TRUE(store) << store.error().text;
    ws::OverlayProject project;
    project.name = "proj";
    project.path = dir.path() + "/target";
    // "plain" is written, then the tar needs "plain/big" below it: the
    // extraction cannot make that directory, after "plain" is on disk.
    const std::string tar = build_tar({
        {"plain", '0', 0644, "p\n", ""},
        {"plain/big", '0', 0644, "b\n", ""},
    });
    const std::string tar_path = ws::overlay_tar_path(cfg, project.name, 1);
    std::filesystem::create_directories(std::filesystem::path(tar_path).parent_path());
    ASSERT_TRUE(ovl::sys::stdfs::write(tar_path, tar));

    const std::string key = ws::overlay_version_key(project.name, project.epoch, 1);
    auto fn = ws::fill_overlay_seed(*store, cfg, project.owner);
    auto ran = fn(project, key, 1, ws::handover::sha256_hex(tar));
    ASSERT_FALSE(ran) << "a member the extraction could not write was seeded";
    EXPECT_NE(ran.error().to_string().find("a member's directory"), std::string::npos) << ran.error().to_string();
    auto stat = store->stat(key);
    EXPECT_FALSE(stat);
    EXPECT_TRUE(stat.error().is_not_found()) << stat.error().text;
    // The document as the seed left it, read before this handle's next call
    // rolls a transaction back: no snapshot record names the version.
    const std::string doc = ws::test::read_file(cfg.layout.root + "/metadata.db");
    EXPECT_EQ(doc.find("proj.1.dir-1"), std::string::npos) << doc;
    // A fresh store discards the directory the seed's prepare made and
    // accounts for every directory: no second one exists.
    auto reopened = reopen(cfg);
    ASSERT_TRUE(reopened) << reopened.error().text;
    EXPECT_EQ(allocated_name(*reopened, 2), "<absent>");
    EXPECT_TRUE(snapshots(*reopened).empty());
}

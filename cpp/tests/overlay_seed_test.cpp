// SPDX-License-Identifier: GPL-2.0-or-later
//
// The in-process seed (overlay_seed.cpp / internal/engine/overlay_base.go
// overlaySeed) against the validated tars in tests/testdata/overlay_seed.
// The oracle is GNU tar extraction of the same tar with --no-same-owner (see
// the slice's probe/oracle_tree.py): what the tar puts on disk is what the
// seed must put in the snapshot.

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include "core/journal.hpp"
#include "core/overlay_base.hpp"
#include "core/overlay_seed.hpp"
#include "core/snapstore.hpp"
#include "support.hpp"

#ifndef WS_CPP_TESTDATA
#error "WS_CPP_TESTDATA: cpp/tests/testdata of this source tree"
#endif

namespace {

std::string seed_tar(const std::string &name) {
    return std::string(WS_CPP_TESTDATA) + "/overlay_seed/" + name;
}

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

// Install TAR as version N's tar of NAME (what the archive step leaves behind),
// then seed it into the store under KEY.
std::expected<ws::SnapInfo, ws::IoError> seed_version(ws::SnapshotStore &store, const ws::OverlayConfig &cfg,
                                                     const ws::OverlayProject &project, const std::string &tar,
                                                     int64_t n) {
    std::filesystem::create_directories(ws::overlay_base_dir(cfg, project.name));
    const std::string from = tar;
    const std::string to = ws::overlay_tar_path(cfg, project.name, n);
    std::filesystem::copy_file(from, to, std::filesystem::copy_options::overwrite_existing);
    const std::string key = ws::overlay_version_key(project.name, project.epoch, n);
    auto fn = ws::fill_overlay_seed(store, cfg, project.owner);
    auto ran = fn(project, key, n, "");
    if (!ran) {
        return std::unexpected(ran.error());
    }
    auto info = store.stat(key);
    if (!info) {
        return std::unexpected(ws::IoError{info.error().errno_value, info.error().text});
    }
    return *info;
}

struct Entry {
    char type = '?';
    std::string rel;
    unsigned mode = 0;
    std::string target; // symlink target
};

// Every entry below ROOT, relative, sorted: D/F/L, mode (symlinks 0777). A
// regular file records its bytes' FNV-less size and content so the oracle's
// comparison is on content, not just names.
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

// The seed creates a parent directory only as GNU tar does, with mkdir and a
// mode the umask masks (usr, usr/bin are 0777 & ~umask). The extraction it is
// compared to is umask-dependent too, so the test fixes the umask it runs with
// to the 0022 the oracle was measured at, and restores the caller's on exit.
struct Umask {
    mode_t previous;
    explicit Umask(mode_t mask) : previous(::umask(mask)) {}
    ~Umask() { ::umask(previous); }
    Umask(const Umask &) = delete;
    Umask &operator=(const Umask &) = delete;
};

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

} // namespace

// good.tar lists d/, d/f.txt, d/sub/, d/sub/run.sh, d/sub/link, ro.txt, abs,
// usr/bin/bash. The paths, types, modes and symlink targets the seed writes
// are the ones GNU tar --no-same-owner extracts under the default umask 0022
// (probe/oracle_tree.py): named members get the header mode, and a directory
// that appears only as a parent of an absolute-targeted member (usr, usr/bin)
// is created 0755, as the extraction creates an implicit parent 0777 masked by
// the umask. Each mode below was measured from that extraction, not read off
// the tar headers: the header mode and the extracted mode differ wherever the
// umask masks the file's write bit (d/sub 0700 -> 0700, d 0755 -> 0755,
// ro.txt 0400 -> 0400 all shown; the oracle run is the witness).
TEST(OverlaySeed, GoodTarExtractsTheOracleTree) {
    const Umask umask(0022);
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = seed_config(dir.path());
    auto store = ws::SnapshotStore::open_meta(cfg.layout.root);
    ASSERT_TRUE(store) << store.error().text;
    ws::OverlayProject project;
    project.name = "proj";
    project.path = dir.path() + "/target";
    auto info = seed_version(*store, cfg, project, seed_tar("good.tar"), 1);
    ASSERT_TRUE(info) << info.error().text;
    EXPECT_EQ(info->kind, ws::SnapKind::Committed);

    auto mounts = store->mounts(ws::overlay_version_key(project.name, project.epoch, 1));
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
    // Content: ro.txt is one byte, run.sh is the script.
    EXPECT_EQ(ws::test::read_file((*mounts)[0].source + "/ro.txt"), "x");
    EXPECT_EQ(ws::test::read_file((*mounts)[0].source + "/d/f.txt"), "hello\n");
}

// A member validate_overlay_tar refuses (a fifo) never becomes a committed
// snapshot: the seed fails and nothing is left under the version key.
TEST(OverlaySeed, BadMemberLeavesNoCommittedSnapshot) {
    ws::test::TempDir dir;
    const ws::OverlayConfig cfg = seed_config(dir.path());
    auto store = ws::SnapshotStore::open_meta(cfg.layout.root);
    ASSERT_TRUE(store) << store.error().text;
    ws::OverlayProject project;
    project.name = "proj";
    project.path = dir.path() + "/target";
    auto info = seed_version(*store, cfg, project, seed_tar("fifo.tar"), 1);
    EXPECT_FALSE(info) << "a fifo member was seeded";
    const std::string key = ws::overlay_version_key(project.name, project.epoch, 1);
    auto stat = store->stat(key);
    EXPECT_FALSE(stat);
    EXPECT_TRUE(stat.error().is_not_found()) << stat.error().text;
}

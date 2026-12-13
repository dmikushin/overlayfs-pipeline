// SPDX-License-Identifier: GPL-2.0-or-later
//
// Child of the snapshot-store kill tests. execve installs
// BUILD_SNAPSHOTTER_TEST_KILL_AT; this process then opens the store and runs
// one operation, so the hook dies inside save_meta's atomic_write and not in
// the parent. argv: ROOT OP [KEY [PARENT]].

#include <cstdio>
#include <string>

#include "core/snapstore.hpp"

namespace {

int fail(const char *op, const ws::SnapError &err) {
    std::fprintf(stderr, "snapstore helper %s: %s\n", op, err.text.c_str());
    return 1;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: snapstore_helper ROOT OP [KEY [PARENT]]\n");
        return 2;
    }
    const std::string root = argv[1];
    const std::string op = argv[2];
    auto store = ws::SnapshotStore::open_meta(root);
    if (!store) {
        return fail("open", store.error());
    }
    if (op == "open") {
        return 0;
    }
    if (op == "prepare" && argc == 5) {
        auto mounts = store->prepare(argv[3], argv[4]);
        return mounts ? 0 : fail("prepare", mounts.error());
    }
    if (op == "remove" && argc == 4) {
        auto removed = store->remove(argv[3]);
        return removed ? 0 : fail("remove", removed.error());
    }
    std::fprintf(stderr, "snapstore helper: unknown op %s\n", op.c_str());
    return 2;
}

# Two worktrees over a shared source and compiler cache

[`run.sh`](run.sh) gives Alice and Bob separate bwrap containers over the same source and ccache bases. Each edits `hello.c` independently and builds in a fresh `/tmp/build`.

- Prime the compiler cache before importing its shared lower layer.
- Check that Alice and Bob see only their own edit, and inspect the live FUSE mounts to verify the shared lower and private uppers.
- Verify a cache hit for `unchanged.c` and a miss for `hello.c` in each container's first build.
- Push Alice's commit first, verify Git rejects Bob's stale push, then rebase and push Bob's commit. Check that the local remote contains both edits.

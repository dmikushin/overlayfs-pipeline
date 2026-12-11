# Two containers over a shared source and a shared compiler cache

[`run.sh`](run.sh) gives Alice and Bob separate bwrap containers over the same source volume and the same named cache: a disposable Redis-compatible server listening only on a Unix socket. ccache runs remote-only through the [`ccache-storage-redis`](https://github.com/ccache/ccache-storage-redis) helper. Each container edits `hello.c` independently and builds in a fresh `/tmp/build`.

Set `WORKSPACE_DEMO_REDIS_SERVER` to a `redis-server` or `valkey-server` binary and `CCACHE_STORAGE_REDIS` to the helper binary (ccache 4.13 or later).

- Prime the server by building both units once, then record it with `workspace cache create`.
- Check that Alice and Bob see only their own edit, and inspect the live FUSE mounts to verify the shared lower and private uppers.
- Verify a remote hit for `unchanged.c` and a remote miss with compilation for `hello.c` in each container's first build.
- Stop Alice and verify that Bob, rebuilding in new directories, still gets `unchanged.c` and, after checking out Alice's commit, the `hello.c` result that only Alice's build stored.

The server accepts only `GET`, `SET`, `DEL` and `EXISTS` on `ccache:*` keys (plus connection setup), so a container cannot flush, reconfigure or stop it, but any container can still overwrite entries: Alice and Bob trust each other.
- Push Alice's commit first, verify Git rejects Bob's stale push, then rebase and push Bob's commit. Check that the local remote contains both edits.

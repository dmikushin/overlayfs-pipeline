# One source volume, two independent containers

[`run.sh`](run.sh) gives Alice and Bob separate bwrap containers over the same read-only source volume. They edit the same `hello.c` without seeing each other's changes, then exchange their commits through a local Git remote.

- Start Alice, Bob, and a fresh reader; check that the reader still sees the original file.
- Inspect the live FUSE mounts: one shared lower, two distinct uppers containing the edits but not the untouched files.
- Push Alice's commit first; verify that Git rejects Bob's stale push, then rebase and push Bob's commit.
- Check that the remote contains both edits and stop the demo containers.

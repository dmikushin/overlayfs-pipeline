# Pending `recoverFolders` FUSE recovery comparisons

Owner: `swarm/STAGEPASS`.

The daemon recovery pass now follows Go `recoverFolders`: when `state/folders`
contains any `.rechain`, `.create`, `.remove`, or `.restore` journal, it
re-execs its own binary with exactly:

```
folder -config <config-path> -op recover
```

The command body is intentionally not duplicated in daemon recovery. On this
branch it is still the main request dispatcher placeholder; `swarm/STAGEPASS`
owns the real `folder -op recover` body and must land it before these scenarios
can be compared end-to-end.

Required real-FUSE scenarios, each compared against the Go overlay recorder
for state files, daemon log, audit records, child argv and child environment:

1. `recoverFoldersCreateWithFuseMount`
2. `recoverFoldersRechainWithFuseMount`
3. `recoverFoldersRestoreWithFuseMount`

Host probe by RECOVERY: `FolderFuse.MountDaemonLeadsItsOwnSession` passed in
78 ms with the pinned fork binary; there is no host FUSE permission blocker.

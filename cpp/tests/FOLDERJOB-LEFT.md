# Folder-job shadow boundary

`folder-job` cannot dispatch `shadow` in this slice because Go's `folderShadowJob`
requires `folderGitState`, and C++ does not implement that subsystem.

The missing Go routine is `internal/engine/folder_gitstate_go.go:405-543`.
It requires the `gitStateRepo` operations and helpers `gitStateMissing`, `stash`,
`notes`, `gitStateHidden`, `gitStateOwn`, `gitStateSubmodules`, and `gitStatePack`.
`cpp/core/folder_repo.cpp` only has `git_state_files` and `git_state_dirs`, which
copy repository state into a view; they do not inspect, serialize, pack, or commit
the git state.

After that routine exists, the job output serializer must write Go's report fields:
`mode`, `head`, `head_tree`, `index_tree`, `w_tree`, `clean`, `ignored_work`,
`ignored_work_not_stored`, `ignored_build`, `modes`, `commit` (omit when empty),
`unchanged`, `taken` (omit when empty), `waiting` (omit when empty), and `seconds`.
`folderShadowJob` then adds `git_work`, `gitstate`, `refused`, `shadow_bytes`, and
`shadow_cap`.

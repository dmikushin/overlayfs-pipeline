# Folder Git State C++ port plan

## Scope and contract

`internal/engine/folder_gitstate_go.go` is the reference. `folderGitState` runs
immediately after `runShadowGo` in `folderShadowJob`; the tree shadow owns
`clean`, while git state supplies `git_work`, `gitstate`, and possibly
`waiting`. A nonempty wait rolls every shadow reference back. The JSON report
therefore remains ordered by Go's map encoder as:

`mode`, `head`, `head_tree`, `index_tree`, `w_tree`, `clean`, `ignored_work`,
`ignored_work_not_stored`, `ignored_build`, `modes`, optional `commit`,
`unchanged`, optional `taken`, optional `waiting`, `seconds`; `folderShadowJob`
then adds `git_work`, `gitstate`, `refused`, `shadow_bytes`, `shadow_cap`.

Tests must record expected behaviour by adding a temporary Go `_test.go` through
`GO111MODULE=on go test -overlay overlay.json ./internal/engine`; the overlay
must not modify `internal/`. Fixture repositories cover a clean repository,
index and worktree changes, untracked and ignored files, stash, notes,
submodules, and missing objects.

## Existing C++ support

* `cpp/core/folder_shadow.{hpp,cpp}` defines `GitStateResult`, the `GitStateFn`
  seam, and integrates its `work`, `commit`, and `waiting` outcome into
  `folder_shadow_job`. It already rolls back refs when the callback waits. Its
  internal `git_state_missing` is only for the tree shadow: it checks HEAD,
  branches, and tags, not Git-state's stash/reflog/notes universe.
* `cpp/core/folder_repo.{hpp,cpp}` provides `folder_git_env`, `service_git_argv`,
  `service_git_run`, `service_git_output_at`,
  `service_git_output_at_objects`, `build_folder_git_view`, `shadow_repo`, and
  `ensure_shadow_repo`. `service_git_run` creates the child session required by
  ruling R13. No Git-state-specific runner currently accepts stdin plus both a
  work tree and an object directory.
* `cpp/core/git_source.{hpp,cpp}` is the canonical-source importer; it has no
  folder Git-state implementation.
* `cpp/tests/folder_shadow_test.cpp` supplies a complete folder/git fixture and
  tests tree-shadow missing objects and job callback behaviour indirectly. It
  contains no Git-state golden fixtures.

## Reference functions and port steps

1. **Git-state runner and data model.** Port `gitStateRepo.env`, `.git`,
   `.optional`, `.rev`, `.stash`, `.notes`, `uniqueStrings`,
   `gitStateFirstN`, and `gitStateWaiting` into a new
   `cpp/core/folder_gitstate.{hpp,cpp}`. Add the source to `wscore` and expose
   `folder_git_state(const FolderRecord&, std::string_view)`. Reuse
   `service_git_argv` and `service_git_run`; every call remains an external git
   child in its own session. Test Go-recorded clean, stash, notes, and missing
   object command outcomes plus Go wording for `waiting`.

2. **Missing-object gate.** Port `gitStateMissing` exactly: deduplicated
   `cat-file --batch-check`, then `rev-list --objects --missing=print` excluding
   the published line. Test missing stash/reflog/note objects against the Go
   probe and confirm it returns `waiting` before creating a gitstate ref.

3. **Hidden index edits.** Port `gitStateHidden`, including NUL parsing,
   lowercase `ls-files -v` flags except `S`, no-follow reads, hash comparison,
   and index-mode preservation. Test assume-unchanged and skip-worktree edits
   with expected Go `work`, tree content, and state commit.

4. **Own-work classification.** Port `gitStatePatchIDs`, `gitStateLanded`, and
   `gitStateOwn`, preserving `--verbatim` patch IDs, merge-tree fallback, F9's
   rechain exclusion, ordering, and `?` on rev-list failure. Test unpublished
   commit, already-landed patch equivalent, published-tip-tree containment, and
   synthetic rechain merge against Go outputs.

5. **Submodule classification.** Port `gitStateSubmodules`: checked-out module
   discovery, missing module repository, gitlink mismatch, porcelain changes,
   stash, notes, busy markers, and hidden edits. Include submodule objects only
   via lowers and shadow alternates as Go does. Test every listed work reason
   against Go.

6. **State commit, reuse, and packing.** Port `gitStatePack` and
   `folderGitState`: private gitstate view/mask/mount lifecycle, tips and
   missing gate, parent-role JSON, temporary index/tree, previous-record deep
   equality, `commit-tree`, pack boundary (`published`, previous state), and
   compare-and-swap `update-ref`. Test clean first/repeated run (`unchanged`),
   state record/parents, pack readability after source objects disappear, and
   changed state.

7. **Production connection and report differential.** Replace the optional
   `GitStateFn` omission at the production `folder_shadow_job` caller with the
   real `folder_git_state` function; retain the public callback only where
   existing unit tests need it. Add complete job fixtures recording Go JSON
   fields in Go's order for all required repository states, and verify rollback
   on Git-state waiting and cap refusal. Run the required focused tests in both
   configurations.

Each numbered step is one commit. No Go mechanism, compatibility fallback, or
test-only hook is introduced.

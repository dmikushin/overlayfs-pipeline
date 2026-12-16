# Go defects

The following `folderUnitCommand` inputs dereference a missing `git` record in Go
and panic (exit 2) instead of returning a refusal:

- `folder-job` with pending `shadow`;
- `folder-job` with pending `restore`;
- `folder-mount -git`.

Ruling R22 requires the C++ port to refuse each case with exit 2 and a short
message naming the missing `git` record.

`workspacePs` (internal/engine/workspace.go:390-395) dereferences a nil record
and panics (exit 2, `panic: runtime error: invalid memory address or nil pointer
dereference` plus a goroutine trace) when a `<name>.json` entry vanishes between
`os.ReadDir` and `loadWorkspaceRecord`, for example a dangling symlink
`z.json`: `os.ReadFile` returns `os.ErrNotExist`, `loadWorkspaceRecord` returns
`(nil, nil)`, and `rec.Unit` is read without a nil check.

Ruling R22 requires the C++ port to refuse with exit 2 and a short factual
message naming the missing record (`workspace: container NAME: record is
missing`).

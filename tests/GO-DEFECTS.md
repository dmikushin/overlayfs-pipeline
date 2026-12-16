# Go defects

The following `folderUnitCommand` inputs dereference a missing `git` record in Go
and panic (exit 2) instead of returning a refusal:

- `folder-job` with pending `shadow`;
- `folder-job` with pending `restore`;
- `folder-mount -git`.

Ruling R22 requires the C++ port to refuse each case with exit 2 and a short
message naming the missing `git` record.

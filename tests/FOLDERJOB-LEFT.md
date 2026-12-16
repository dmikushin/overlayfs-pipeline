# Folder-job work left out of this slice

F6 is intentionally not included: Go testhooks' `jobTrace`, `jobGate`, and
`JOB_STUBBORN` behavior in `internal/engine/hooks_test_build.go` lines 48-82.
No C++ test-only hook was added for it.

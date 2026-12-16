# Folder-job coverage boundary

`folder-job shadow` dispatches `folder_shadow_job` as Go's `folderUnitCommand`
dispatches `folderShadowJob`. `folder_gitstate.cpp` provides the Git-state
subsystem, and `folder_shadow_job_json` serializes the combined report.

The remaining host-only checks are the real FUSE mount exec record and the
transient-scope SIGTERM scenario in `tests/folderjob/record_sigterm.py`; the
coordinator runs those on its host.

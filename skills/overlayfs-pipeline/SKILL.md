---
name: overlayfs-pipeline
description: Develop and operate the OverlayFS verification and Git publication pipeline; use for workspace lifecycle, snapshot retention, and incident recovery.
---

# OverlayFS pipeline

Read `review/overlay-review-m4.md` before changing lifecycle or publication. Separate independently reproduced defects from hypotheses and record evidence against the exact revision.

- Run builds in private mount namespaces at stable absolute paths. Reuse immutable warmed objects and keep the compiler cache outside snapshots. Do not copy the base per job or mount disk-backed project symlinks into the RAM tree.
- Verify the exact candidate before Git publication. Never mark a rejected or stale candidate as landed. Preserve active leases and their ancestry; remove unneeded snapshots through the snapshotter API, leaf first. Do not delete backend directories or active build state directly.
- Use a disposable backend, socket, and Git fixture for tests. Never aim the prototype or an isolated test at the live OpenHRS service. `overlay-land.sh` is the imported OpenHRS adapter and still hardcodes production paths in this baseline.
- For lifecycle changes, reproduce the failure first. Test normal operation, interrupted builds, stale publication, low space, and recovery; verify warm objects are reused and retained storage stays bounded. Report component, operation, cause, and tested outcome. Keep an audit trail with job, snapshot, and Git identifiers.
- The coordinator owns live deployment and any changes to shared refs. Do not restart workers, migrate live storage, or push without authorization.

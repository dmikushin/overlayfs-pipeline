# build-snapshotter / overlay-land.sh review (round m4)

Reviewer: independent review agent, 2026-12-03. Artefacts under review:

- `/home/marcusmae/forge/hampson_russell/tools/build-snapshotter/main.go`
- `/home/marcusmae/forge/hampson_russell/tools/build-snapshotter/publication.go`
- `/home/marcusmae/forge/hampson_russell/tools/build-snapshotter/integration_test.py`
- `/home/marcusmae/scratch/openhrs/overlay-land.sh`

Nothing under review was modified. All experiments ran in my own scratch tree and in
throwaway `/dev/shm/bsprobe*` backends with their own socket, state and root; the live
`/dev/shm/openhrs-landing` service was read only (one `cp` of `metadata.db`, `du`, `ls`,
`/proc/*/mountinfo`, read-only `git` queries). My probe directories and processes have
been removed.

Working files: `/home/marcusmae/scratch/openhrs/review-m4/`
(`probe*.sh`, `probe*.log`, `it-nocontainerd.log`, `inventory.tsv`, `dirsizes.txt`,
`reclaim3.txt`, `remove-order.txt`, `dbstat-bin`).

## How the claims were established

| Tag | Meaning |
|---|---|
| TESTED | I ran a probe that produces the stated output; log path given |
| MEASURED | Read-only measurement of the live system; command given |
| INFERRED | From reading the code plus measurements; no experiment run |

I built the tool from the two sources into my own tree (`go build`, module cache already
held containerd v2.3.4 / api v1.11.1), and ran the shipped `integration_test.py` against
that binary. Baseline: with the containerd block removed the suite passes end to end
(exit 0, all five `PASS:` lines, `it-nocontainerd.log`).

---

## Ranked findings

### F1 — TESTED — the tool's own publication mode dead-ends permanently at 34 generations

`publication.go:64-71`. Compaction is gated on the parent's *name*:

```go
if depth >= 24 && strings.HasPrefix(parent, "git-") {
        physical, err = checkpoint(ctx, sn, state, path, parent)
} else if depth > 33 {
        return fmt.Errorf("snapshot chain has %d generations; compact the base", depth)
}
```

`checkpoint` is reachable only for parents named `git-*`. A chain built by `run -publish`
produces `gen-*` names, so it can never be compacted, and the `depth > 33` branch returns
an error whose suggested remedy ("compact the base") has no command behind it. The depth
gate at line 60-71 runs before the `-commit` branch at line 95, so `-commit` cannot be
used to escape either.

Repro (`probe3.sh`, `probe3.log`, ~1 minute):

```
run -publish -- sh -ec 'echo N >> f'   x34
  -> publish #34 FAILED: build-snapshotter: snapshot chain has 34 generations; compact the base
run -generation <head> -commit git-flat-attempt -- sh -ec true
  -> build-snapshotter: snapshot chain has 34 generations; compact the base
run -publish -- sh -ec 'echo x >> f'
  -> build-snapshotter: snapshot chain has 34 generations; compact the base
```

Causality: whoever wrote `publication.go` chose the `git-` prefix as the compaction
trigger instead of the chain depth itself, and shipped the `> 33` guard without a
compaction path for the non-`git-` case. The tool's headline mode (`run -publish`) is
therefore usable for at most 33 consecutive publications and then requires restarting the
whole backend from a fresh seed.

`integration_test.py` never exercises this: it publishes four times and builds a 22-deep
`git-` chain, always staying under both thresholds.

### F2 — TESTED — a duplicate `-commit` name burns a complete build before failing

`publication.go:95-101`. `sn.Commit` is called only after `execute` has returned, so a
name collision is detected after the entire build has run:

```
first  run -generation git-base -commit git-dup -> exit 0
second run -generation git-base -commit git-dup
  -> build-snapshotter: commit snapshot "git-dup": failed to commit snapshot
     build-35e3bf927202c5ac7e47392714376504: committed snapshot git-dup: already exists
  -> exit 1
```

Reachable from `overlay-land.sh:45`, which names the snapshot `git-$candidate`. Landing
the same commit through `--pilot` and then through main produces the identical name; so
does any retry of a landing that failed after the snapshot commit (for example a failed
CAS at `overlay-land.sh:69`). The build cost is paid twice and the second run still fails.

### F3 — TESTED — SIGKILL of the client leaks an active snapshot and leaves the build running

`publication.go:82-91` is a `defer`, so it runs only if the process reaches it.

- SIGTERM: clean. `probe5.log` shows `leakedActives=0`, records == dirs.
- SIGKILL: `probe5.log` shows `records=2 leakedActives=1 dirs=2`, and the leaked record
  `id=3 build-92f4f8c08bbd30b34a264b2385e9a475` is still present after the orphaned build
  exits. Nothing ever reclaims it.

Worse than a leaked record: on SIGKILL nothing signals `unshare`, so the mount-worker and
the build command survive in their namespace and keep writing into the backend's
`upperdir`. `probe5.log` counted 3 processes still holding a mount on the probe backend
after the client was killed. They exited only when their own `sleep 30` finished.

Live evidence: the live backend holds leaked active
`build-507cadb9e87b331f0b624b37b76986b5` (id 10, parent `git-f5bb4632...`).

There is no mount leak into the host namespace in any probe
(`grep -c <backend> /proc/self/mountinfo` = 0 throughout): the private-namespace design at
`main.go:142` holds.

### F4 — MEASURED — nothing prunes committed generations; 25.28 GiB of the live backend is dead weight

Neither `main.go` nor `publication.go` contains any removal of a committed generation —
`Remove` appears only for the transient `active` (line 88) and the checkpoint temporaries
(lines 173, 181, 186). `overlay-land.sh` likewise commits one generation per landing and
never removes one.

Mechanism for the largest class: `overlay-land.sh:45` commits `git-$candidate` *before*
the compare-and-swap at lines 67-84. Every landing that loses the CAS leaves a committed
generation that nothing will ever reference.

Measured on the live backend (read-only `cp metadata.db` + `dbstat-bin` + `du -sb */`,
taken 15:51; the backend was live and has since moved):

```
backend            29.60 GiB   438 directories   230 metadata records
keep (live chain)   3.99 GiB    15 ids  (449,343,310,274,269,247,227,211,192,187,183,171,167,153,148)
live active           id 450   (upper of the build running at the time) - do not touch
reclaimable        25.28 GiB   213 committed records
                    0.19 GiB   210 orphan directories (no metadata record)
                    0.01 GiB    1 leaked active (id 10)
total reclaimable  25.48 GiB
```

Classification of the 213 reclaimable records:

```
173  git-<sha> not in main ancestry   <- failed-CAS / pilot candidates
 29  main ancestors off the live chain
  7  legacy-suffix names (git-<sha>-candidate / -baseline / -after / -before, git-probe-child)
     <- produced by an older overlay-land.sh; unreachable by the current script
```

Leaf-first removal order (214 ids) is in `remove-order.txt`. Removals must go through the
plugin's `Remove` RPC, never `rm -rf` on `backend/snapshots`: 228 of those directories
still have a metadata record, and a record without its directory breaks every later
`Stat`/`Prepare`.

`/dev/shm` stood at 87-88 % during the review.

### F5 — TESTED — the shipped integration test cannot run on this host

`integration_test.py:64` starts `containerd`. As uid 1000 it exits immediately:

```
containerd: failed to get listener for main ttrpc endpoint:
  chown /dev/shm/bs-1jcs4z1z/ctr.sock.ttrpc: operation not permitted
```

`ready()` (line 52-59) asserts `process.poll() is None`, so the suite aborts before a
single build assertion. Every behavioural claim in the file is therefore unverified by the
suite as shipped, on this machine.

Verified by contrast: an otherwise identical copy with the containerd block removed passes
end to end (`it-nocontainerd.log`, exit 0). The only coverage lost is the proxy-plugin
registration at lines 64-69 — which is exactly the part that cannot run as a normal user.

### F6 — INFERRED — the checkpoint is an unbounded full-tree copy into RAM with no space precheck

`publication.go:164-197` creates `os.MkdirTemp(state, ".compact-")` and runs
`cp -a -- path/. dest` over the entire merged view. On the live backend the most recent
flat checkpoint (id 148) is 2.84 GiB; the openhrs tree with both build presets is far
larger. `/dev/shm` had 33 GiB free at the time.

An `ENOSPC` mid-copy fails the build. The defers at lines 181 and 186 do clean up the
temporaries, so this is not a leak — but it is an unbounded-space, unbounded-latency step
with no free-space check anywhere in the tool or in `overlay-land.sh`. I did not test
ENOSPC; this is read from the code plus the measured layer sizes.

### F7 — INFERRED — the checkpoint's scratch tree lives inside the publication state directory

`publication.go:164` puts a multi-GiB scratch tree under `state`, the same directory that
holds `head` and `publish.lock`. A state-directory cleanup therefore destroys publication
state while leaving backend generations behind.

Measured live inconsistency consistent with that: `/dev/shm/openhrs-landing/state` is
empty, while the backend still holds `flat-git-7c6cbff0c02a14ab2928c1ee618a29d883399884`
(id 148) and 230 records. I did not run an experiment for this; it is a design observation
plus a measured state.

### F8 — INFERRED — verification coverage gaps

`integration_test.py` covers: no-op rebuild with zero compiler calls, one direct ccache
hit on an identical edit, an independent compile failure not moving head, stale-publisher
rejection, single-layer ownership of unchanged sources and objects, and the automatic
checkpoint at 24 layers with reuse. That is real coverage and it passes.

It does not cover: cancellation (F3), the `depth > 33` branch at `publication.go:69`
(F1), name collisions (F2), any retention (F4), two jobs compacting the same parent
concurrently, or anything at all in `overlay-land.sh`. F1, F2 and F3 were found only
because I probed for them.

### F9 — MEASURED — `--seed` is currently blocked too, which removes the recovery path for a missing base

`overlay-land.sh:11` asserts the warm tree is at main:

```
warm HEAD : 71758956d39f23486d5e8375bc518d03659bc1a3
main tip  : bc0b02b756c060702fc8899f46b1bdf5893e3ccc   (was 847a38f2 ten minutes earlier)
git rev-list --count 71758956..main = 48
```

Warm is 48 commits behind, so the seed assertion fails. This compounds the blocker already
reported to the coordinator: main tip had no `git-<tip>` snapshot at all, and the
documented way to create one (`--seed`) cannot run until warm is advanced.

---

## Requirements that hold (checked, no finding)

- **Concurrent builds at identical absolute paths.** `main.go:142` runs every build under
  `unshare --user --map-root-user --mount --propagation private --pid --fork --kill-child`,
  so each build mounts the same `$root/view` in its own mount namespace. The suite
  exercises two overlapping builds (lines 97-105 and 108-124) and both pass; my probes ran
  repeated concurrent builds without interference. No host-namespace mount leaked.
- **Shared ccache outside the layers.** `integration_test.py:131-133` asserts `main.c` and
  the object file exist in exactly one layer; the ccache directory is outside the snapshot
  root. Passed in my baseline run.
- **Git main as the only publication pointer.** `overlay-land.sh:67-84` re-checks
  `symbolic-ref HEAD` and `rev-parse refs/heads/main` under `flock`, then `merge --ff-only`.
  The pilot branch uses `update-ref "$ref" "$candidate" "$base"`, which is itself a CAS.
  `publication.go:205-242` writes `head` atomically (temp file, `Sync`, `Rename`, directory
  `Sync`) under `publish.lock`, and rejects a stale publisher — exercised by the suite.
- **No per-job full copies or private build trees.** The only full copy is the amortised
  checkpoint, not a per-job tree; the build itself is an overlay delta.
- **No source or build symlinks from /dev/shm to disk.**
  `find /dev/shm/openhrs-warm -maxdepth 3 -type l` returns nothing; under `build/` there are
  only two relative same-directory links (`libopenblas.so -> libopenblas.so.0`). The land
  script uses `mount --bind`, not symlinks.
- **Exact-tree checks in the land path.** `overlay-land.sh:48` verifies the snapshot's HEAD
  equals the expected base before checking out; lines 51 and 63 require a clean
  `git status --porcelain --ignore-submodules=none` before and after the build; line 37
  refuses submodule changes; line 42 refuses a no-op tree.

---

## What I did not check

- I did not build or run the openhrs project itself, and did not run `overlay-land.sh`
  against the live service.
- I did not test ENOSPC during a checkpoint (F6).
- I did not test two jobs compacting the same parent concurrently; the `flock` at
  `publication.go:154` plus the re-check at line 157-163 look correct on reading, but that
  is unverified.
- I did not identify the trigger for the orphan directories. My isolated runs of plain
  `run`, `-commit` chains and a checkpoint all produced records == directories and logged
  no removal failures. The warning `failed to remove directory ... work/work: permission
  denied` did appear repeatedly in my run of the unmodified suite, so the trigger is in
  that path and remains unidentified.
- The live inventory is a point-in-time copy; main moved twice while I was measuring.

---

# Round 2 — review of the actual edits (2026-12-03, later)

Re-read: `gc.go` (new, 119 lines), `main.go`, `publication.go`, `integration_test.py`,
`overlay-land.sh` (126 lines). Built the current sources into
`/home/marcusmae/scratch/openhrs/review-m4/bs2`; all probes ran in throwaway
`/dev/shm/bsr2*` backends, since removed. Nothing under review was modified; live backend,
Git refs and production untouched.

Probe logs: `r2probe.log`, `r2probe2.log`. Scripts: `r2probe.sh`, `r2probe2.sh`.

## Round-1 findings that are now fixed (verified by running)

- **F1 (34-generation dead end) — FIXED.** `publication.go:73` is now `if depth >= 24`
  with no `git-` prefix gate, and the `depth > 33` hard error is gone; `snapshotDepth:134`
  looks for `flat-<parent>` for any parent. `r2probe.log` P1: 34 consecutive
  `run -publish` all succeed and one `flat-` checkpoint is created.
- **F2 (duplicate `-commit` burns a build) — FIXED.** `publication.go:62-68` stats the
  destination name before the build and refuses. Covered by
  `integration_test.py:158-160`.
- **Rejected-candidate cleanup on the `-publish` path — WORKS.** `publication.go:119-128`
  removes the generation when `publishHead` returns `errStaleHead`. `r2probe2.log` P6:
  after a stale publisher lost the CAS, `sweep <new head>` lists zero eligible `gen-`
  records.
- **Sweep is fail-closed against removing a parent that still has a child.**
  `r2probe.log` P2: `remove git-root` while `git-child` exists returns
  `cannot remove snapshot with child: failed precondition`, exit 1, record intact.
- **F5 (suite cannot run as uid 1000) — addressed** by making the containerd block
  opt-in (`integration_test.py:64`). The proxy-plugin registration is therefore no longer
  exercised by a default run, as the coordinator noted.

## Remaining bugs, highest priority first

### R1 — TESTED — the automatic sweep cannot run while any build is in flight, so the quota is not eventually bounded

`overlay-land.sh:8` tries the sweep with `flock -xn 8` (exclusive, non-blocking);
`overlay-land.sh:27` then takes `flock -s 8` (shared) and holds it for the entire
remaining script, i.e. for the whole build. An exclusive try-lock is refused whenever any
other process holds a shared lock, so a sweep can only start when **zero** landings are in
flight.

`r2probe2.log` P5, using the exact flock calls from the script:

```
build holds flock -s  ->  SWEEP BLOCKED (try-lock refused while a build holds LOCK_SH)
no build holding      ->  SWEEP STARTED
```

Corroborating live evidence: `/dev/shm/openhrs-landing/maintenance.lock` does not exist,
although landings have been running against that root. The `exec 8>"$root/maintenance.lock"`
at line 6 would create it on the first invocation of the new script, so the automatic
sweep path has never executed in production. The 209 records the coordinator removed were
reclaimed by a manual call, not by this wrapper.

Consequence: with workers landing continuously the try-lock essentially never succeeds,
reclamation never happens, and the quota grows without bound. The comment at line 7
("Never queue builds behind another build") is also inaccurate in the other direction —
builds do queue behind a sweep, since `flock -s 8` at line 27 blocks for the sweep's whole
duration.

### R2 — TESTED — leaked active snapshots are permanently unreclaimable, and SIGKILL still leaks them

Two independent defects compose:

1. Round-1 F3 is unchanged. `r2probe2.log` P7 with the round-2 binary: records 3 -> 4,
   one `Active` record `build-3e4451e0cb5dca9791d3ad5e351d2270` left behind after SIGKILL.
   Nothing in the diff touches `execute` or the `defer` at `publication.go:89-98`.
2. `gc.go:76-82` protects **every** non-committed record and all its ancestors. `r2probe.log`
   P3: after leaking `build-7589d9866c111834283616c1b8a44e1d`, `sweep -apply git-root`
   reports `keeping=2 eligible=36`, the leaked active survives the sweep, and it appears
   **0 times** in the removal plan. Same in P7.

So every hard kill permanently adds an un-sweepable snapshot plus its whole ancestor chain
to `keep`. There is no command that reclaims a leaked active, and no test covers one.

### R3 — TESTED — `remove` destroys a running build with no guard

`gc.go:30-35` accepts any snapshot name and calls `sn.Remove` with no validation: no
`-apply` gate, no check that the target is committed, no check that it is not in use.

`r2probe2` P8: with a build running on active `build-8886f9a1f782afc83eca0da3fba03ad8`,
`build-snapshotter remove` returned **exit 0** and deleted it; the build then failed with
`sh: line 1: marker: No such file or directory` — its upperdir was removed underneath it.

`cleanup_unpublished` only ever passes a committed candidate name, so the shipped flow is
safe, but the command is one typo away from destroying an in-flight build, and it is the
same command the wrapper's error path tells an operator to reach for
(`overlay-land.sh:98`, "maintenance sweep required").

### R4 — INFERRED — `sweep -apply` enforces no exclusivity of its own

The help text at `gc.go:17` says "requires exclusive access to backend", but nothing in
`gc.go` takes a lock. Exclusivity exists only in the shell wrapper, which R1 shows cannot
run under load. The practical reclaim path is therefore a manual, unlocked
`build-snapshotter sweep -apply`, which races with any build that prepares an active after
the `Walk` at `gc.go:37`. That race is fail-closed (R5 / P2: `Remove` refuses a parent with
children), so it corrupts nothing — but it aborts the sweep mid-way.

### R5 — INFERRED — a stale plan leaves a partial reclaim with no rollback and no audit trail

`gc.go:110-117` iterates the pre-computed order and returns on the first `sn.Remove` error
(line 113). Entries before the failure are already deleted and are not rolled back.
`overlay-land.sh:24` redirects the sweep's stdout to `/dev/null`, so `keeping=`,
`eligible=` and the removal order are all discarded — in a system that just hit a quota
wall there is no record of what was reclaimed. The manual run the coordinator described
("209 obsolete snapshot records ... zero mounts and zero inspection errors") was audited by
hand; the wrapper would not have been.

### R6 — INFERRED — a sweep failure aborts the landing before any work

`overlay-land.sh:24` runs under `set -e`. If `sweep` returns non-zero the landing dies at
line 24. That includes the round-1 blocker condition: if main's tip has no snapshot,
`roots` contains `git-$oid`, `gc.go:69-71` rejects it
("protected root %q is not committed or missing; refusing deletion"), and no landing can
start. Fail-closed, which is right, but it converts a recoverable build-time error into a
pre-flight hard stop, and `list` at line 13 also now requires the plugin socket before any
build work.

### R7 — INFERRED — `ls-remote` puts a network dependency in the landing critical path

`overlay-land.sh:10` runs `git ls-remote --exit-code openhrs refs/heads/main` on every
landing, against `ssh://git@gitea.local/dmikushin/openhrs.git`. A gitea blip or an ssh
agent failure aborts the landing at line 10 before any local work. The root it protects
(remote main's snapshot) only matters if another host lands into this same local backend,
which cannot happen — the backend is local to this machine.

### R8 — INFERRED — verification gaps after the round-2 changes

`integration_test.py` gained the duplicate-name refusal (158-160) and two sweep assertions
(161-167). Still untested: a leaked active (R2), `remove` on an in-use snapshot (R3),
sweep against a concurrently prepared active (R4/R5), the wrapper's locking at all
(`overlay-land.sh` has no test), and the containerd proxy registration, now opt-in via
`--containerd` and not exercised in the reported run.

## Round-2 requirements check

| Requirement | Status |
|---|---|
| Rejected candidate cleanup | Works on `-publish` (P6) and on `-commit` via `cleanup_unpublished`; the `-commit` path is untested |
| Concurrent publication | Unchanged and still correct: `publishHead` re-reads head under `flock`; stale publisher rejected and now reclaimed |
| Locking / starvation for automatic sweeps | **Fails** — R1 |
| Checkpoint and retention with active jobs arriving | Checkpoint correct; retention starved (R1) and leaked actives unreclaimable (R2) |
| Cancellation | SIGTERM clean; SIGKILL still leaks (R2) |
| Fail-closed behaviour | Good: missing root refused, parent with children refused, stale publisher rejected |
| Eventual quota bound | **Not achieved** — R1 + R2 |

---

# Round 3 — review of the actual changes (2026-12-03, third pass)

Re-read: `gc.go` (157 lines), `main.go` (194), `publication.go` (268),
`integration_test.py` (218), `overlay-land.sh` (139). Built the current sources into
`/home/marcusmae/scratch/openhrs/review-m4/bs3`. All probes ran in throwaway
`/dev/shm/bsr3*` backends, since removed. Live backend read-only; no refs touched; no
openhrs build. Logs: `r3probe.log`, `r3probe2.log`, `r3probe3.log`.

## Round-2 blockers: reproduced against this version and now fixed

- **R1 (sweep starvation) — FIXED.** `overlay-land.sh:6-40` adds an admission counter: every
  eighth admission takes `flock -x 8`, which blocks until every in-flight build releases its
  shared lock, then sweeps, then downgrades to `flock -s 8`. `r3probe3.log` C1 reproduces
  lines 8-40 verbatim: 8 admissions, counter cycles 1..7,0, exactly one sweep logged.
- **R2 (leaked actives unreclaimable) — FIXED.** `publication.go:85-92` creates
  `state/<active>.lease` and holds `LOCK_EX`; `main.go:152` passes it to `unshare` via
  `cmd.ExtraFiles`, so the whole build tree inherits the lease. `gc.go:98-115` probes each
  `build-<32hex>` active: if the lease can be taken with `LOCK_EX|LOCK_NB` the build is gone
  and the record becomes eligible; otherwise it is protected.
  `r3probe2.log`: A1 `keeping=2` while the build runs; A4 after SIGKILL the same sweep
  reports `keeping=1` and reclaims the record **and** removes the lease file.
- **R3 (`remove` destroys a running build) — FIXED.** `gc.go:42-50` stats the target and
  refuses non-committed. `r3probe2.log` A2:
  `remove refuses non-committed snapshot "build-4719..." (Active)`, exit 1, build unaffected.
- **Round-1 F3 (build survives client SIGKILL) — FIXED.** `main.go:147-151` pins the
  forking thread with `runtime.LockOSThread` and sets `Pdeathsig: SIGKILL`.
  `r3probe2.log` A3: after `kill -9` of the client, 0 `mount-worker` processes and 0
  `sleep 40` descendants remain.
- **Round-1 F1 / F2 still fixed.** D1: duplicate `-commit` refuses before the build
  (`snapshot "git-dup" already exists; refusing to run build`). D2: 35 `run -publish` all
  succeed with one checkpoint.
- **R7 (network in the critical path) — FIXED.** `overlay-land.sh:18-19` drops `ls-remote`
  and comments why.
- **R5 audit trail — FIXED.** `overlay-land.sh:32` appends the sweep output to
  `$HOME/scratch/openhrs/overlay-sweep.log`.

The shipped `overlay-lease-test.log` was **not** treated as proof; every claim above was
reproduced with my own binary and probes.

## Remaining blockers, highest priority first

### B1 — TESTED — a persistent sweep failure blocks *every* landing, not every eighth

`overlay-land.sh:32` runs the sweep under `set -e` **before** the counter is written at
lines 36-38. When the sweep fails, the script exits with `admissions` still at its old
value, so the next admission retries the drain-and-sweep. A transient failure self-heals;
a persistent one does not.

`r3probe3.log` C2: an admission whose protected root does not exist fails with
`protected root "git-doesnotexist" is not committed or missing; refusing deletion` and the
counter stays `0`. The following admission with a valid root then succeeds — so the
mechanism is exactly "retry every admission until it passes".

The persistent case is the round-1 condition: **main's tip has no `git-<tip>` snapshot.**
Then `roots` contains a missing name, `gc.go:85-87` refuses, and since the counter never
advances past 0, every subsequent landing hits the same failing sweep and dies before any
build work. One maintenance-time condition becomes a hard gate on all traffic.

### B2 — TESTED — a corrupt or empty `admissions` file silently blocks all landings

`overlay-land.sh:13` is `[[ $admissions =~ ^[0-7]$ ]] || exit 1`, with no diagnostic.
`r3probe3.log` C3: with the file containing `x`, and with an empty file, the gate exits 1
and prints **nothing**. An empty file is the realistic case — `read -r` on an empty file
leaves the variable unset, and the regex then fails. Recovery requires an operator to
notice a silent exit 1 and delete the file.

### B3 — TESTED — the drain serializes all admissions behind the slowest build

`flock -x 7` (line 9) is held through `flock -x 8` (line 16, which waits for every in-flight
build) and through the sweep (line 32), and is only released at line 39. So on every eighth
admission, every other landing blocks for the duration of the longest running build plus the
sweep. For openhrs-sized builds that is a throughput cliff every eighth landing, and the
comment at line 6 ("Serialize admissions, not builds") describes the intent rather than the
effect.

### B4 — TESTED — the build tree inherits the maintenance lock, so any surviving descendant stalls the drain

`r3probe.log` B: a build command run under `flock -s 8` reports
`/proc/self/fd/8 -> /dev/shm/bsr3/maintenance.lock`, i.e. fd 8 is inherited by
`build-snapshotter`, `unshare`, `mount-worker` and the build command alike. Any of them
surviving keeps `LOCK_SH` held and blocks the next `flock -x 8` drain.

This is bounded rather than infinite today, because `Pdeathsig` kills the build tree when
`build-snapshotter` dies and the PID namespace kills everything when `mount-worker` exits.
It is not bounded if the **landing shell** is killed while `build-snapshotter` survives:
the shell's fd 8 closes but the inherited copy in `build-snapshotter` keeps the drain
blocked until that build finishes, and its candidate is committed with nobody to publish or
reclaim it.

### B5 — TESTED — `sweep` without `-state` silently refuses to reclaim abandoned actives

`gc.go:102` gates the lease probe on `*state != ""`. `r3probe2.log` A5: sweeping an
abandoned active without `-state` reports `keeping=2 eligible=0` and leaves it in place.
`overlay-land.sh:32` passes `-state "$root/state"`, so the automatic path is correct, but
the manual path an operator reaches for — and the path used for the 209-record cleanup —
is not, and the only signal is a `keeping=`/`eligible=` line in a log file.

### B6 — INFERRED — there is no low-space behaviour anywhere

No `statfs`, `statvfs`, `df`, free-space or quota check exists in `main.go`,
`publication.go`, `gc.go` or `overlay-land.sh` (grep over the tool tree and the wrapper).
Low space therefore surfaces only as an `ENOSPC` build failure. Two consequences:

- The checkpoint at `publication.go:221` is still an unbounded full-tree `cp -a` into RAM
  with no pre-flight check (round-1 F6 unchanged). The last live flat was 2.84 GiB.
- Reclamation is now gated to every eighth admission, so under a quota wall up to seven
  landings can fail before any sweep runs.

### B7 — INFERRED — smaller residue

- `overlay-land.sh:32` appends to `$HOME/scratch/openhrs/overlay-sweep.log` with no
  rotation or size bound.
- `overlay-land.sh:36-38` leaks an `admissions.XXXXXX` temp file if the script dies between
  `mktemp` and `mv -T`. C4 shows none in the happy path.
- `list`, `sweep` and `remove` still take no lock of their own; exclusivity lives entirely
  in the wrapper, so a manual `sweep -apply` during traffic is unguarded.

## Round-3 state of the live system

None of `/dev/shm/openhrs-landing/admissions`, `admission.lock` or `maintenance.lock`
exists, so the round-3 wrapper has never run against production. The admission gate, the
lease probe and the drain are all unexercised live; the 209-record cleanup was again a
manual call.

## Round-3 requirements check

| Requirement | Status |
|---|---|
| Lease inheritance | Correct and protective: `ExtraFiles` gives the whole tree the lease; sweep takes it only when the build is gone (A1/A4) |
| Reclamation after SIGKILL | Works: Pdeathsig tears the namespace down (A3), sweep reclaims record and lease file (A4) |
| Eight-admission drain | Works (C1); but B1/B2/B3 qualify it |
| Direct management safety | `remove` refuses non-committed (A2); `sweep` without `-state` is conservative (B5); no lock in the tool (B7) |
| Low-space behaviour | Absent (B6) |
| Cleanup logging | Present (`overlay-sweep.log`); unbounded (B7) |
| Fail-closed | Good: missing root refused, missing parent refused, non-committed remove refused, stale publisher reclaimed |
| Eventual quota bound | Achieved **if** the sweep can succeed; B1 shows a persistent sweep failure turns it into a total blockade |

---

# Round 4 — verification of the B1/B2/B6 changes (2026-12-03, fourth pass)

Method: `overlay-land.sh` was copied to
`/home/marcusmae/scratch/openhrs/review-m4/r4/land.sh` with only `root`, `warm`, `repo`
and the sweep-log path redirected; everything else is byte-identical. It was run against a
stub `build-snapshotter`, stub `quota`/`df` on `PATH`, and a throwaway git repo in
`/dev/shm/bsr4` (since removed). No live backend, no live refs, no openhrs build.
Log: `r4verify.log`. Script: `r4verify.sh`.

## B1 / B2 / B6 — independently confirmed fixed

- **B1 (failing sweep blocked every landing) — FIXED.** `overlay-land.sh:30-48` wraps the
  sweep in `maintenance()` and calls it as `if ! maintenance >> log 2>&1; then printf ...; fi`,
  so it no longer aborts under `set -e`, and the counter is written afterwards at `:56-58`.
  V1f: with the stub sweep exiting 1, the wrapper printed
  `overlay-land: snapshot maintenance failed; ...`, advanced the counter to 1, and
  **invoked the build** (`STUB-RUN-RAN`).
- **B2 (corrupt/empty counter) — FIXED.** `:12-15` now resets instead of exiting:
  V2 shows `overlay-land: invalid admission counter; scheduling maintenance` for both an
  empty file and `x`, with the counter advancing and the landing proceeding.
- **B6 (no low-space behaviour) — FIXED.** `headroom_ok()` at `:19-26` requires
  `>= 8 GiB` from both `df -Pk` and `quota -w -f /dev/shm`; `:51-54` denies before the
  build. V3 (quota exhausted) and V3b (`df` available = 1000 KiB) both produce
  `overlay-land: cannot verify at least 8 GiB ...; build not started`, rc=1, and
  `run` is **not** invoked. Maintenance is attempted first in both cases.
- The awk in `headroom_ok` was checked against the real `quota -w -f /dev/shm` output on this
  host: the data row is `tmpfs <blocks> <quota> <limit> ...`, so `$2`/`$4` are used and
  limit, and the difference is currently ~42 GiB. The three
  `Unable to get a filedescriptor from mountpoint` lines are filtered by `$1=="tmpfs"`.

## New findings from this round

### N1 — TESTED — the quota gate is a new single point of failure with a total-blockade mode

`headroom_ok` returns false when `quota` is missing or its output does not match
`^([0-9]+)\ ([0-9]+)$`. V4: with a stub `quota` that exits 1, and with one that prints
unparseable output, **every landing is denied before the build**
(`cannot verify at least 8 GiB ...; build not started`, rc=1). The `|| return 1` on the
pipeline never fires, because a pipeline's status is `awk`'s, so a quota failure is only
caught by the regex.

It works on this host today, but a `quota` package change, a lost user quota on `/dev/shm`,
or an output-format change turns a maintenance heuristic into a hard stop on all landings,
with no fallback to `df` alone.

### N2 — TESTED — under low headroom the "every eighth admission" pacing disappears

`:27` is `if (( admissions == 0 )) || ! headroom_ok; then`, so low headroom forces the
drain-and-sweep on **every** admission. V5: three admissions under a stubbed exhausted
quota produced **3** sweep attempts, where healthy headroom would produce at most 1.

Because `flock -x 7` is held from `:9` through `:59` — i.e. across `flock -x 8` at `:28`,
which waits for every in-flight build — sustained low quota serialises every landing
behind the slowest running build. The failure mode appears exactly when space is tight.

### N3 — TESTED — the drain is a bounded trade-off, not a self-deadlock

V6, using the wrapper's own flock calls: against a 3 s `LOCK_SH` holder the drain waited
2701 ms and then proceeded; against a 6 s holder with a 2 s budget it blocked (rc=124 from
the test timeout) rather than failing. The wrapper cannot deadlock on itself: fd 7 and fd 8
are different files, and no lock on fd 8 is held before `:28`.

It becomes unbounded only if a lock holder never exits — a hung build. That is a
pre-existing condition, but the wrapper amplifies it: because `flock -x 7` is held for the
whole drain, one hung build stalls every other landing, not just the eighth.

## Residual items from round 3, re-reviewed

### B4 — the inherited fd 8 is **not** necessary for safe teardown

Three independent mechanisms already cover the cases the inheritance was implicitly
protecting, all verified in round 3:

- **Teardown after client death** is handled by `Pdeathsig` + `runtime.LockOSThread`
  (`main.go:147-151`) and the PID namespace. `r3probe2.log` A3: after `kill -9`, 0
  `mount-worker` and 0 descendants remain.
- **Sweep safety against a running build** is handled by the lease alone. `r3probe2.log`
  A1: with no maintenance lock involved at all, a sweep during a running build reported
  `keeping=2` and left the active in place.
- **Lease inheritance** (`main.go:152`, `cmd.ExtraFiles`) already keeps the lease held for
  the whole tree, which is what actually protects the snapshot.

So `exec 8>` inheriting into `build-snapshotter`, `unshare`, `mount-worker` and the build
command is redundant with the lease and contributes only the stall path: if the landing
shell is killed while `build-snapshotter` survives, the inherited fd keeps the next drain
blocked and its candidate is committed with nobody to publish or reclaim it. Opening fd 8
close-on-exec for the build tree would remove that path without weakening any guarantee.

### B5 — unchanged

`gc.go:102` gates the lease probe on `*state != ""`; a manual `sweep -apply` without
`-state` reports `keeping=2 eligible=0` and leaves abandoned actives in place
(`r3probe2.log` A5). The wrapper passes `-state`; the manual path does not, and the only
signal is a line in a log.

### B7 — unchanged, plus the quota dependency

- `$HOME/scratch/openhrs/overlay-sweep.log` is appended without rotation or size bound.
- `:56-58` leaks an `admissions.XXXXXX` temp file if the script dies between `mktemp` and
  `mv -T`.
- `list`, `sweep` and `remove` take no lock of their own; exclusivity lives only in the
  wrapper.
- `headroom_ok` runs twice per admission (four `quota`+`df` subprocesses when draining).

## Round-4 requirements check

| Requirement | Status |
|---|---|
| B1 failing sweep must not block admissions | **Fixed** (V1f) |
| B2 corrupt/empty counter must recover | **Fixed** (V2) |
| B6 low space must deny before the build | **Fixed** (V3, V3b) |
| B3 drain trade-off vs deadlock | Bounded (N3); amplified by N2 and by `flock -x 7` |
| B4 inherited fd necessary for teardown? | **No** — lease + Pdeathsig already cover it; inheritance only adds a stall path |
| B5 sweep without `-state` | Unchanged, still silently conservative |
| B7 residue | Unchanged, plus the quota dependency (N1) |
| Fail-closed | Good; but N1 turns a diagnostic failure into a total blockade |

---

# Round 5 — recheck of `headroom_ok` (2026-12-03, fifth pass)

Method: path-redirected copy of `overlay-land.sh` (`r5/land.sh`, only `root`/`warm`/`repo`
and the sweep-log path changed) run against a stub `build-snapshotter`, stub
`findmnt`/`df`/`quota` on `PATH`, and a throwaway git repo in `/dev/shm/bsr5` (removed).
Each case got a fresh side-branch commit off a fixed base with `main` reset, so the
wrapper's own "change already present" early exit could not mask the gate result.
Logs: `r5verify2.log` (authoritative), `r5verify.log` (first attempt, superseded — its
admit rows were masked by that early exit). Script: `r5verify2.sh`.

## `headroom_ok` as it now stands

`overlay-land.sh:19-32`:

1. `df -Pk "$root"` — fail closed if unreadable, non-numeric, or `< 8 GiB`.
2. `findmnt -n -o OPTIONS -T "$root"` — fail closed if the command fails or returns empty.
3. `case ,$options, in *,usrquota,*|*,quota,*) ;; *) return 0 ;; esac` — **no quota option
   means df only**, quota state is not consulted at all.
4. Otherwise `quota -w -f /dev/shm`; the pipeline's status is `awk`'s, so a `quota` failure
   is caught by the regex on the next line and **fails closed**.
5. `BASH_REMATCH[2] == 0 || limit-used >= 8 GiB` — a zero limit means unlimited.

On this host `findmnt -n -o OPTIONS -T /dev/shm` returns
`rw,nosuid,nodev,inode64,huge=advise,usrquota`, so the quota branch is live here.

## Both branches exercised independently — 16/16 as specified

| Case | Expected | Got |
|---|---|---|
| no-usrquota + quota healthy | ADMIT | ADMIT |
| no-usrquota + quota exhausted | ADMIT | ADMIT |
| no-usrquota + quota command fails | ADMIT | ADMIT |
| no-usrquota + quota garbage output | ADMIT | ADMIT |
| no-usrquota + quota empty output | ADMIT | ADMIT |
| no-usrquota + df low | DENY | DENY |
| no-usrquota + df garbage | DENY | DENY |
| usrquota + quota healthy | ADMIT | ADMIT |
| usrquota + quota limit 0 (unlimited) | ADMIT | ADMIT |
| usrquota + quota exhausted | DENY | DENY |
| usrquota + quota command fails | DENY | DENY |
| usrquota + quota garbage output | DENY | DENY |
| usrquota + quota empty output | DENY | DENY |
| usrquota + df low | DENY | DENY |
| findmnt empty options | DENY | DENY |
| findmnt exits 1 | DENY | DENY |

Both required properties hold: **no-usrquota uses df only** (five quota states, including
a failing and a garbage-producing `quota`, all still admit), and **quota-enabled unreadable
state fails closed** (command failure, garbage and empty output all deny, none falls back to
df). Round-4's N1 "proceed on df" concern is resolved.

## Release blockers

**None found in `headroom_ok` this round.** Every gate decision matched the specification,
in both directions, including the fail-closed cases.

## Documented operational limits (not blockers, but they stop landings when violated)

1. **`quota` and `findmnt` are hard dependencies with a fail-closed blockade mode.** If
   either is missing, or `quota`'s output format changes, or the mount loses its
   `usrquota` option while a quota is still enforced by other means, every landing is
   denied before the build. This is now the intended direction, but it means a diagnostic
   tool change stops production.
2. **`quota -w -f /dev/shm` is hardcoded while `findmnt` inspects `-T "$root"`.** They
   describe different filesystems if `$root` ever moves off `/dev/shm`. Today they agree.
3. **The denial message is branch-agnostic.** `overlay-land.sh:58` always says
   "cannot verify at least 8 GiB of free space *and user quota*" — inaccurate on the
   df-only branch, and it does not say which check failed. An unreadable quota and a full
   disk look identical to the operator.
4. **`headroom_ok` runs twice per admission** (lines 33 and 57), so a quota that is readable
   at the first call and not at the second still denies — correct, but it means the gate is
   not a single atomic observation.

## Residual items from earlier rounds (unchanged, re-confirmed as still present)

- **N2 — under low headroom the every-eighth pacing disappears.** `:33` is
  `if (( admissions == 0 )) || ! headroom_ok`, so low headroom forces the drain-and-sweep on
  every admission (round-4 V5: 3 admissions under exhausted quota → 3 sweeps). `flock -x 7`
  is held across the drain, so sustained low quota serialises every landing behind the
  slowest running build — precisely when space is tight.
- **N3 — the drain is bounded, but one hung build stalls every landing.** Round-4 V6
  measured a 2701 ms wait for a 3 s holder; the wrapper cannot self-deadlock. It becomes
  unbounded only if a lock holder never exits, and `flock -x 7` amplifies that into a
  pipeline-wide stall.
- **B4 — the inherited fd 8 is not necessary for safe teardown.** `Pdeathsig` + the PID
  namespace cover teardown and the lease alone covers sweep safety (round-3 A1/A3). The
  inheritance is redundant with the lease and contributes only the stall path where a
  killed landing shell leaves `build-snapshotter` holding the lock.
- **B5 — `sweep -apply` without `-state` silently keeps abandoned actives**
  (`keeping=2 eligible=0`, round-3 A5). The wrapper passes `-state`; a manual sweep does
  not, and it is exactly the manual path that would be used in a quota incident.
- **B7 — residue.** `overlay-sweep.log` is appended without rotation; `:62-64` leaks an
  `admissions.XXXXXX` temp file if the script dies between `mktemp` and `mv -T`; `list`,
  `sweep` and `remove` take no lock of their own.

## Not verified by me

The coordinator's live smoke (production socket, exact main and cached object reused on both
presets) was **not** reproduced or inspected. Nothing in this round touched the live
backend, Git refs or production; the live root was only listed.

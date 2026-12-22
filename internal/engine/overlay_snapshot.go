package engine

// The durability of an overlay folder (OVERLAY-DESIGN O4, task #116): copies of
// its upper made by the fork's daemon that serves the folder, never by reading
// the upper from outside. An external copy of a live upper is torn without
// saying so (swarm/X1-upper-tar.md: a 64 MiB file stored as 0 bytes, exit 0);
// the daemon holds back every change while it copies, so its copy is the upper
// at one instant.
//
//   - The tree is mounted with control=<store>/control.sock (controlOption).
//   - `fuse-overlayfs --snapshot SOCKET DIR` writes the copy to
//     <private>/<project>/snapshots/<id>/<N>, on the disk the git kind's
//     shadows are on. DIR appears only when it is whole and synced; the record
//     then names it (Snapshot), and only after that the previous one goes.
//   - Taken by the folder pass when the upper changed (overlayTick), and as the
//     folder's last state at release and reap (stopOverlayFolder).
//   - After a store loss the upper is filled from the recorded snapshot by the
//     fork's restore= (overlayRestoreLost, overlayRestoreJob).
//   - A released or reaped folder's last snapshot, when it holds anything, stays
//     as <private>/<project>/released/<id>.<ns>/{record.json,upper}
//     (keepReleasedSnapshot) until the base is purged.

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"golang.org/x/sys/unix"
)

// overlaySnapshot is the record of the last snapshot of an overlay folder's
// upper.
type overlaySnapshot struct {
	Dir string `json:"dir"`
	// Taken: when the snapshot was asked for; every change finished before it
	// is in the snapshot.
	Taken string `json:"taken"`
	// State is overlayUpperState's value of the upper the snapshot holds: a
	// pass that reads the same value takes no new snapshot.
	State string `json:"state"`
	// The fork's answer: entries below the upper, bytes copied and shared
	// (FICLONE), how long changes waited, and the socket nodes nobody listens
	// on in a copy.
	Entries        uint64   `json:"entries"`
	CopiedBytes    uint64   `json:"copied_bytes"`
	ReflinkedBytes uint64   `json:"reflinked_bytes"`
	PausedUS       int64    `json:"paused_us"`
	Sockets        []string `json:"sockets,omitempty"`
}

// snapshotAnswer is the JSON line `fuse-overlayfs --snapshot` prints.
type snapshotAnswer struct {
	OK             bool     `json:"ok"`
	Error          string   `json:"error"`
	Entries        uint64   `json:"entries"`
	CopiedBytes    uint64   `json:"copied_bytes"`
	ReflinkedBytes uint64   `json:"reflinked_bytes"`
	PausedUS       int64    `json:"paused_us"`
	TotalUS        int64    `json:"total_us"`
	Sockets        []string `json:"sockets"`
}

func (r *folderRecord) controlSocket() string { return filepath.Join(r.Store, "control.sock") }

// controlOption is the fork's control= option of the tree of an overlay
// folder. It turns the writeback cache and FUSE passthrough off, so a git
// folder, whose durability is its shadow, does not get it. The socket is in the
// store, 0700 and the service's: who can connect can have the daemon write a
// copy of the upper anywhere.
func controlOption(r *folderRecord) string {
	if r.Kind != overlayKindName {
		return ""
	}
	return ",control=" + r.controlSocket()
}

func (c *Config) overlaySnapshotsDir(project, id string) string {
	return filepath.Join(c.folderPrivate(project), "snapshots", id)
}

func (c *Config) releasedSnapshotsDir(project string) string {
	return filepath.Join(c.folderPrivate(project), "released")
}

// overlayUpperState names the state of UPPER by what a change of it changes:
// the paths, inodes, types, modes, link counts, sizes and times. FULL has every
// entry's ctime. LOOSE leaves out the ctime of the entries the fork itself
// changes while it copies: to one whose owner may not read it, the daemon adds
// the owner bits and takes them back.
//
// Not folderStamp's newest time: a file whose mtime the client set into the
// future would hide every later change.
func overlayUpperState(upper string) (loose, full string, err error) {
	hl, hf := sha256.New(), sha256.New()
	both := io.MultiWriter(hl, hf)
	err = filepath.WalkDir(upper, func(path string, d fs.DirEntry, werr error) error {
		if path == upper && werr != nil {
			return werr
		}
		if werr != nil {
			// A directory of mode 000, or an entry gone since it was listed.
			fmt.Fprintf(both, "%q unread\n", path)
			return nil
		}
		var st unix.Stat_t
		if unix.Lstat(path, &st) != nil {
			fmt.Fprintf(both, "%q gone\n", path)
			return nil
		}
		fmt.Fprintf(both, "%q %d %o %d %d %d %d\n", path, st.Ino, st.Mode, st.Nlink, st.Rdev, st.Size, st.Mtim.Nano())
		need := uint32(0)
		switch st.Mode & unix.S_IFMT {
		case unix.S_IFREG:
			need = 0400
		case unix.S_IFDIR:
			need = 0500
		}
		if st.Mode&need == need {
			fmt.Fprintf(hl, "%d\n", st.Ctim.Nano())
		}
		fmt.Fprintf(hf, "%d\n", st.Ctim.Nano())
		return nil
	})
	return hex.EncodeToString(hl.Sum(nil)), hex.EncodeToString(hf.Sum(nil)), err
}

// removeTree is os.RemoveAll for a tree with the modes of a client's: a
// directory the service, its owner, may not search or write gets the owner bits
// back first.
func removeTree(path string) error {
	err := os.RemoveAll(path)
	if !errors.Is(err, fs.ErrPermission) {
		return err
	}
	_ = filepath.WalkDir(path, func(p string, d fs.DirEntry, werr error) error {
		// Called for a directory before it is read.
		if werr == nil && d.IsDir() {
			_ = os.Chmod(p, 0700)
		}
		return nil
	})
	return os.RemoveAll(path)
}

// takeOverlaySnapshot has R's daemon snapshot the upper (the folder's lock
// held, the tree mounted) and records it. It does nothing when the recorded
// snapshot holds the upper's state, unless FORCE: stores into a shared mapping
// that the kernel has not written back show in no time stamp.
func takeOverlaySnapshot(ctx context.Context, cfg *Config, r *folderRecord, force bool) error {
	loose, full, err := overlayUpperState(r.upper())
	if err != nil {
		return fmt.Errorf("folder %s: read its upper: %w", r.ID, err)
	}
	if !force && r.Snapshot != nil && r.Snapshot.State == full {
		return nil
	}
	old, n := r.Snapshot, 0
	if old != nil {
		if n, err = strconv.Atoi(filepath.Base(old.Dir)); err != nil {
			return fmt.Errorf("folder %s: its record names the snapshot %s, which is not one of the engine's: %w", r.ID, old.Dir, err)
		}
	}
	dir := filepath.Join(cfg.overlaySnapshotsDir(r.Project, r.ID), strconv.Itoa(n+1))
	taken := time.Now().UTC().Format(time.RFC3339Nano)
	var report map[string]any
	err = folderJob(ctx, cfg, r, &folderPending{Op: "snapshot", Dir: dir}, &report)
	r.Pending = nil
	if err != nil {
		return errors.Join(err, saveFolder(cfg, r))
	}
	var a snapshotAnswer
	data, err := json.Marshal(report)
	if err == nil {
		err = json.Unmarshal(data, &a)
	}
	if err != nil {
		return errors.Join(fmt.Errorf("folder %s: the snapshot job's report: %w", r.ID, err), saveFolder(cfg, r))
	}
	// The upper as the snapshot holds it: the state read before, with the
	// ctimes the copy itself changed. When anything else moved, the state
	// before stays recorded, and the next pass takes another snapshot.
	state := full
	if l, f, err := overlayUpperState(r.upper()); err == nil && l == loose {
		state = f
	}
	r.Snapshot = &overlaySnapshot{Dir: dir, Taken: taken, State: state, Entries: a.Entries, CopiedBytes: a.CopiedBytes,
		ReflinkedBytes: a.ReflinkedBytes, PausedUS: a.PausedUS, Sockets: a.Sockets}
	if err := saveFolder(cfg, r); err != nil {
		return err
	}
	if old != nil && old.Dir != dir {
		if err := removeTree(old.Dir); err != nil {
			logger.Warn("folder snapshot: the previous one was not removed; the next snapshot job retries", "folder", r.ID, "dir", old.Dir, "error", err)
		}
	}
	logger.Info("folder snapshot taken", "folder", r.ID, "project", r.Project, "dir", dir, "entries", a.Entries,
		"copied_bytes", a.CopiedBytes, "reflinked_bytes", a.ReflinkedBytes, "paused_us", a.PausedUS, "total_us", a.TotalUS,
		"sockets", len(a.Sockets))
	return nil
}

// overlaySnapshotJob is the snapshot job (folder-job, the host's namespaces):
// it removes what a killed attempt left beside the recorded snapshot, asks the
// daemon for the new one and prints its answer.
func overlaySnapshotJob(r *folderRecord, fov string, out io.Writer) error {
	dir := r.Pending.Dir
	base := filepath.Dir(dir)
	if err := os.MkdirAll(base, 0700); err != nil {
		return err
	}
	entries, err := os.ReadDir(base)
	if err != nil {
		return err
	}
	for _, e := range entries {
		p := filepath.Join(base, e.Name())
		if r.Snapshot != nil && p == r.Snapshot.Dir {
			continue
		}
		if err := removeTree(p); err != nil {
			return fmt.Errorf("folder %s: remove the unrecorded snapshot %s: %w", r.ID, p, err)
		}
	}
	return askSnapshot(r, fov, dir, out)
}

// askSnapshot runs the fork's client and copies its answer to OUT. A refusal
// is a JSON line with the fork's reason; without an answer (nobody listens on
// the socket, or the daemon went away) the reason is on its stderr.
func askSnapshot(r *folderRecord, fov, dir string, out io.Writer) error {
	cmd := sessionCommand(fov, "--snapshot", r.controlSocket(), dir)
	cmd.Env = scrubEnv(os.Environ())
	var stdout, stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	runErr := cmd.Run()
	var a snapshotAnswer
	if jerr := json.Unmarshal(stdout.Bytes(), &a); jerr != nil {
		return fmt.Errorf("folder %s: its daemon gave no answer to the snapshot request on %s (%v): %s", r.ID, r.controlSocket(), runErr, strings.TrimSpace(stderr.String()))
	}
	if !a.OK {
		return fmt.Errorf("folder %s: its daemon could not snapshot the upper: %s", r.ID, a.Error)
	}
	if runErr != nil {
		return fmt.Errorf("folder %s: the snapshot client reported success and failed: %w: %s", r.ID, runErr, strings.TrimSpace(stderr.String()))
	}
	_, err := out.Write(stdout.Bytes())
	return err
}

// stopOverlayFolder stops R's tree with its last state in the recorded
// snapshot. Only the running daemon can take one, so the snapshot comes before
// the stop, and the stopped upper is compared with it: a change in between
// (nothing holds the clients back) mounts the folder again for another.
func stopOverlayFolder(ctx context.Context, cfg *Config, r *folderRecord) error {
	const attempts = 3
	for range attempts {
		if err := startFolderMount(cfg, r); err != nil {
			return err
		}
		if err := takeOverlaySnapshot(ctx, cfg, r, true); err != nil {
			return err
		}
		if err := stopFolderMount(cfg, r); err != nil {
			return err
		}
		_, full, err := overlayUpperState(r.upper())
		if err != nil {
			return fmt.Errorf("folder %s: read its stopped upper: %w", r.ID, err)
		}
		if full == r.Snapshot.State {
			return nil
		}
	}
	err := fmt.Errorf("folder %s: its upper changed between the snapshot and the stop %d times: something still writes to it", r.ID, attempts)
	if merr := startFolderMount(cfg, r); merr != nil {
		err = fmt.Errorf("%w; and the folder could not be mounted again: %v", err, merr)
	}
	return err
}

// overlayTick: the overlay kind's pass - a snapshot when the upper changed
// since the last one.
func overlayTick(ctx context.Context, cfg *Config, r *folderRecord) (map[string]any, error) {
	if err := takeOverlaySnapshot(ctx, cfg, r, false); err != nil {
		return nil, err
	}
	return map[string]any{"id": r.ID, "kind": overlayKindName, "snapshot": r.Snapshot.Dir}, nil
}

// overlayClean: an overlay folder is clean when its upper holds no work: no
// entry outside the build directories (and the directories leading to one),
// and none in them that folder.ignored_work names.
func overlayClean(r *folderRecord) (bool, string, error) {
	var work []string
	err := filepath.WalkDir(r.upper(), func(path string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		rel, err := filepath.Rel(r.upper(), path)
		if err != nil || rel == "." {
			return err
		}
		build := underBuildDir(rel, r.BuildDirs)
		for _, b := range r.BuildDirs {
			build = build || d.IsDir() && strings.HasPrefix(b, rel+"/")
		}
		for _, g := range r.IgnoredWork {
			build = build && !globCase(g, rel)
		}
		if !build {
			work = append(work, rel)
			if len(work) == 5 {
				return filepath.SkipAll
			}
		}
		return nil
	})
	if err != nil {
		return false, "", fmt.Errorf("folder %s: read its upper: %w", r.ID, err)
	}
	if len(work) > 0 {
		return false, "its upper holds changes outside the build directories: " + strings.Join(work, ", "), nil
	}
	return true, "", nil
}

// overlayReap: the reaper's step for an idle overlay folder. One that holds
// work is kept without being unmounted; one that does not is stopped with a
// last snapshot, looked at again and removed.
func overlayReap(ctx context.Context, cfg *Config, r *folderRecord, idle, hours float64) (string, error) {
	kept := func(why string) (string, error) {
		logger.Info("folder reaper: idle folder kept", "folder", r.ID, "project", r.Project, "owner_uid", r.OwnerUID,
			"idle_hours", idle, "idle_reap_hours", hours, "reason", why)
		return "kept: " + why, nil
	}
	clean, why, err := overlayClean(r)
	if err != nil {
		return "", err
	}
	if !clean {
		return kept(why)
	}
	if err := stopOverlayFolder(ctx, cfg, r); err != nil {
		return "", err
	}
	if clean, why, err = overlayClean(r); err != nil || !clean {
		if merr := startFolderMount(cfg, r); merr != nil {
			return "", errors.Join(err, merr)
		}
		if err != nil {
			return "", err
		}
		return kept(why)
	}
	if err := removeFolder(ctx, cfg, r); err != nil {
		return "", err
	}
	logger.Info("folder reaped", "folder", r.ID, "project", r.Project, "owner_uid", r.OwnerUID, "idle_hours", idle,
		"idle_reap_hours", hours, "snapshot", releasedSnapshot(cfg, r), "proof", "its upper holds nothing outside "+strings.Join(r.BuildDirs, ":"))
	return "removed", nil
}

// releasedSnapshot is where the last snapshot of the removed folder R is kept,
// "" when there is none or its upper was empty.
func releasedSnapshot(cfg *Config, r *folderRecord) string {
	if r.Snapshot == nil || r.Snapshot.Entries == 0 {
		return ""
	}
	taken, err := time.Parse(time.RFC3339Nano, r.Snapshot.Taken)
	if err != nil {
		return ""
	}
	// The time in the name: the id may be used again.
	return filepath.Join(cfg.releasedSnapshotsDir(r.Project), fmt.Sprintf("%s.%d", r.ID, taken.UnixNano()))
}

// keepReleasedSnapshot is removeFolder's step for an overlay folder: its last
// snapshot moves out of the folder's directory with the record that says what
// it is an upper of (Generation), and the directory goes. A rerun after a kill
// finds the snapshot moved and finishes.
func keepReleasedSnapshot(cfg *Config, r *folderRecord) error {
	if kept := releasedSnapshot(cfg, r); kept != "" && fileExists(r.Snapshot.Dir) {
		if err := os.MkdirAll(kept, 0700); err != nil {
			return err
		}
		data, err := json.MarshalIndent(r, "", " ")
		if err != nil {
			return err
		}
		if err := writeAtomic(filepath.Join(kept, "record.json"), append(data, '\n')); err != nil {
			return err
		}
		if err := os.Rename(r.Snapshot.Dir, filepath.Join(kept, "upper")); err != nil {
			return err
		}
		for _, dir := range []string{kept, filepath.Dir(kept)} {
			if err := fsyncDir(dir); err != nil {
				return err
			}
		}
	}
	return removeTree(cfg.overlaySnapshotsDir(r.Project, r.ID))
}

// usableSnapshot is the recorded snapshot of R, or why there is none to restore.
func usableSnapshot(r *folderRecord) (dir, unusable string) {
	if r.Snapshot == nil {
		return "", "no snapshot of its upper was taken before the loss"
	}
	if _, err := os.Stat(r.Snapshot.Dir); err != nil {
		return "", fmt.Sprintf("the snapshot of its upper cannot be read: %v", err)
	}
	return r.Snapshot.Dir, ""
}

// overlayRestoreLost brings back overlay folder R (its lock held), whose store
// or lowers are gone, on the base version it is pinned to: new lowers, and,
// when the upper went, the upper of the last snapshot. An upper that is still
// there is newer than any snapshot and stays. Without a snapshot the folder is
// marked lost. Journal and kill points as folderRestoreLost's.
func overlayRestoreLost(ctx context.Context, cfg *Config, r *folderRecord, why string) (map[string]any, error) {
	if err := stopFolderMount(cfg, r); err != nil {
		return nil, err
	}
	if err := saveRestoreJournal(cfg, r.ID, &restoreJournal{Why: why}); err != nil {
		return nil, err
	}
	killPoint("folder-restore-journaled")
	from := ""
	if r.Pending != nil && r.Pending.Op == "restore" {
		// A killed attempt: its job may have put the upper in place already.
		from = r.Pending.Dir
	}
	if !fileExists(r.upper()) {
		dir, unusable := usableSnapshot(r)
		from = dir
		if unusable != "" {
			r.Lost = &folderLost{At: time.Now().UTC().Format(time.RFC3339), Reason: unusable, Store: why}
			if err := saveFolder(cfg, r); err != nil {
				return nil, err
			}
			logger.Error("folder lost with the store: no usable snapshot, not recreated", "folder", r.ID, "project", r.Project,
				"owner_uid", r.OwnerUID, "store", why, "reason", unusable)
			if err := os.Remove(folderRestorePath(cfg, r.ID)); err != nil {
				return nil, err
			}
			return map[string]any{"id": r.ID, "action": "lost", "reason": unusable, "store": why}, nil
		}
	}
	sn, closeSn, err := dial(cfg)
	if err != nil {
		return nil, err
	}
	defer closeSn()
	view := fmt.Sprintf("folder-%s-%d", r.ID, r.Views+1)
	if err := sn.Remove(ctx, view); err != nil && !isNotFound(err) {
		return nil, fmt.Errorf("folder %s: remove a stale view %s: %w", r.ID, view, err)
	}
	lowers, err := chainLowers(ctx, cfg, sn, r.Generation, view)
	if err != nil {
		return nil, fmt.Errorf("folder %s: the version %s it stands on (retried next pass; the base's re-seed brings it back): %w", r.ID, r.Generation, err)
	}
	killPoint("folder-restore-view")
	if err := sn.Remove(ctx, r.View); err != nil && !isNotFound(err) {
		logger.Warn("folder restore: old view not removed", "folder", r.ID, "view", r.View, "error", err)
	}
	r.Views++
	r.View, r.Lowers = view, lowers
	if err := os.MkdirAll(r.Store, 0700); err != nil {
		return nil, err
	}
	if err := folderJob(ctx, cfg, r, &folderPending{Op: "restore", Dir: from}, nil); err != nil {
		return nil, err
	}
	res := &folderRestored{At: time.Now().UTC().Format(time.RFC3339), OldBase: r.Generation, Base: r.Generation,
		Kept: []string{"the whole upper: the loss took only the base's layers"}, Lost: []string{}}
	if from != "" {
		s := r.Snapshot
		res.Shadow, res.ShadowTaken, res.Written = s.Dir, s.Taken, int(s.Entries)
		res.Kept = []string{"every change as of the snapshot of " + s.Taken}
		res.Lost = []string{"changes made after the snapshot of " + s.Taken, "the trash"}
	}
	r.Pending = nil
	if err := saveFolder(cfg, r); err != nil {
		return nil, err
	}
	if err := saveRestoreJournal(cfg, r.ID, &restoreJournal{Why: why, Restored: res}); err != nil {
		return nil, err
	}
	killPoint("folder-restore-recorded")
	if err := finishRestore(cfg, r, res); err != nil {
		return nil, err
	}
	logger.Warn("folder restored after a store loss", "folder", r.ID, "project", r.Project, "owner_uid", r.OwnerUID, "store", why,
		"snapshot", res.Shadow, "snapshot_as_of", res.ShadowTaken, "generation", r.Generation, "entries", res.Written,
		"lost", strings.Join(res.Lost, "; "))
	return map[string]any{"id": r.ID, "action": "restored", "restored": res}, nil
}

// overlayRestoreJob is the restore job of an overlay folder: the store's
// directories, and the upper from the snapshot Pending.Dir. The fork restores
// at a mount, into an empty upper; that mount is a private one on
// <store>/upper.restore, renamed to the upper once it is whole, so that an
// upper that exists is never a partial or a not yet filled one, and a long
// copy runs in the job, not against the start timeout of the folder's unit.
func overlayRestoreJob(r *folderRecord, fov string) error {
	mnt, upper := filepath.Join(r.scratch(), "mnt"), r.upper()+".restore"
	unmountQuietly(mnt)
	for _, dir := range []string{upper, upper + ".partial"} {
		if err := removeTree(dir); err != nil {
			return err
		}
	}
	for _, dir := range []string{r.work(), r.trash(), r.scratch(), mnt} {
		if err := os.Mkdir(dir, 0700); err != nil && !errors.Is(err, os.ErrExist) {
			return err
		}
	}
	if err := folderDirs(r); err != nil {
		return err
	}
	if !fileExists(r.upper()) {
		if r.Pending.Dir == "" {
			return fmt.Errorf("folder %s: its upper is gone and the restore names no snapshot", r.ID)
		}
		if err := os.Mkdir(upper, 0700); err != nil {
			return err
		}
		if err := emptyDir(r.work()); err != nil {
			return err
		}
		opts := "lowerdir=" + strings.Join(r.Lowers, ":") + ",upperdir=" + upper + ",workdir=" + r.work() + ",restore=" + r.Pending.Dir
		if err := startFolderFuse(fov, opts, mnt); err != nil {
			return fmt.Errorf("folder %s: restore its upper from %s: %w", r.ID, r.Pending.Dir, err)
		}
		if out, err := sessionCommand("fusermount3", "-u", mnt).CombinedOutput(); err != nil {
			return fmt.Errorf("folder %s: unmount %s: %w: %s", r.ID, mnt, err, strings.TrimSpace(string(out)))
		}
		if err := os.Rename(upper, r.upper()); err != nil {
			return err
		}
	}
	return os.RemoveAll(r.scratch())
}

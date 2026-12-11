package engine

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"

	"github.com/containerd/containerd/v2/core/snapshots"
	"github.com/containerd/errdefs"
	"golang.org/x/sys/unix"
)

// archiveSnapshot writes the merged view of a committed snapshot (or its
// flat- checkpoint) as a tar file. Ownership is recorded numerically as seen
// inside the build user namespace, which is what restore reproduces.
func archiveSnapshot(ctx context.Context, cfg *Config, sn snapshots.Snapshotter, name, output string) error {
	if !filepath.IsAbs(output) {
		return usageError{errors.New("archive requires an absolute -o path")}
	}
	if _, err := os.Lstat(output); err == nil {
		return fmt.Errorf("archive: %s exists; refusing to overwrite", output)
	}
	t, err := newTransient(cfg, sn, "arch")
	if err != nil {
		return err
	}
	defer t.close()
	maint, err := lockMaintenance(cfg, unix.LOCK_SH)
	if err != nil {
		return err
	}
	source, _, err := snapshotDepth(ctx, sn, name)
	if err == nil {
		err = archiveSpace(ctx, cfg, sn, source, output)
	}
	if err != nil {
		maint.Close()
		return fmt.Errorf("archive %q: %w", name, err)
	}
	mounts, err := sn.View(ctx, t.id+"-view", source)
	maint.Close()
	if err != nil {
		return fmt.Errorf("archive %q: view: %w", name, err)
	}
	t.track(t.id + "-view")
	// The chain is read through the fork, as every folder reads it.
	if mounts, err = cfg.forkMounts(mounts); err != nil {
		return err
	}
	tmp := output + ".partial-" + t.id
	// R4 (slice r4-none): the partial lives in a directory of the caller's,
	// which no sweep walks; the journal names it before tar creates it, and
	// finishArchives (recoveryPass) removes it once this transient's lease is
	// free. A kill before the link ends rolled back (no output), after it
	// rolled forward (the output published); the partial goes either way.
	if err := beginArchive(cfg, t.id, tmp); err != nil {
		return fmt.Errorf("archive %q: journal: %w", name, err)
	}
	defer endArchive(cfg, t.id, tmp)
	if err := execute(ctx, t.mnt, mounts, nil, []string{"tar", "--numeric-owner", "--xattrs", "--acls", "-cf", tmp, "."}, t.lease); err != nil {
		return fmt.Errorf("archive %q: tar: %w", name, err)
	}
	sum, err := fileSHA256(tmp)
	if err != nil {
		return err
	}
	killPoint("archive-partial")
	// link(2) refuses an existing destination, unlike rename(2).
	if err := os.Link(tmp, output); err != nil {
		return fmt.Errorf("archive: publish %s: %w", output, err)
	}
	logger.Info("archived", "snapshot", name, "layer", source, "output", output, "sha256", sum)
	fmt.Fprintf(clientStdout, "%s  %s\n", sum, output)
	return nil
}

// archiveSpace refuses an archive whose tar (bounded by the chain's stored
// usage) does not fit. On the backend's filesystem the full admission check
// applies (min_free_bytes, user quota, backend cap); elsewhere the tar must
// fit in the destination's free space.
func archiveSpace(ctx context.Context, cfg *Config, sn snapshots.Snapshotter, source, output string) error {
	need, err := chainUsage(ctx, sn, source)
	if err != nil {
		return err
	}
	dir := filepath.Dir(output)
	var root, dest unix.Stat_t
	if err := unix.Stat(cfg.Root, &root); err != nil {
		return err
	}
	if err := unix.Stat(dir, &dest); err != nil {
		return fmt.Errorf("inspect archive directory %s: %w", dir, err)
	}
	if root.Dev == dest.Dev {
		h, err := measure(ctx, cfg, sn)
		if err != nil {
			return refusal{err}
		}
		if short := h.shortfall(cfg, need); short != "" {
			return refusal{fmt.Errorf("archive of up to %d bytes refused (space): %s", need, short)}
		}
		return nil
	}
	var fs unix.Statfs_t
	if err := unix.Statfs(dir, &fs); err != nil {
		return fmt.Errorf("statfs %s: %w", dir, err)
	}
	if avail := fs.Bavail * uint64(fs.Bsize); avail < need {
		return refusal{fmt.Errorf("archive of up to %d bytes refused (space): %s has %d bytes available", need, dir, avail)}
	}
	return nil
}

// restoreSnapshot creates committed snapshot name from a tar file written by
// archive. With setHead it then publishes name as head by compare-and-swap
// against expectHead.
func restoreSnapshot(ctx context.Context, cfg *Config, sn snapshots.Snapshotter, name, input string, setHead bool, expectHead string) error {
	if !filepath.IsAbs(input) {
		return usageError{errors.New("restore requires an absolute -i path")}
	}
	info, err := os.Stat(input)
	if err != nil {
		return fmt.Errorf("restore: %w", err)
	}
	if _, err := sn.Stat(ctx, name); err == nil {
		return fmt.Errorf("restore: snapshot %q already exists", name)
	} else if !errdefs.IsNotFound(err) {
		return fmt.Errorf("restore: inspect %q: %w", name, err)
	}
	h, err := measure(ctx, cfg, sn)
	if err != nil {
		return refusal{fmt.Errorf("restore refused: %w", err)}
	}
	if short := h.shortfall(cfg, uint64(info.Size())); short != "" {
		return refusal{fmt.Errorf("restore of %d-byte archive refused (space): %s", info.Size(), short)}
	}
	t, err := newTransient(cfg, sn, "rest")
	if err != nil {
		return err
	}
	defer t.close()
	pin, err := acquireLease(cfg, name, unix.LOCK_SH)
	if err != nil {
		return err
	}
	defer pin.Close()
	maint, err := lockMaintenance(cfg, unix.LOCK_SH)
	if err != nil {
		return err
	}
	mounts, err := sn.Prepare(ctx, t.id+"-root", "")
	maint.Close()
	if err != nil {
		return fmt.Errorf("restore: prepare: %w", err)
	}
	t.track(t.id + "-root")
	if err := execute(ctx, t.mnt, mounts, nil, []string{"tar", "--numeric-owner", "--xattrs", "--acls", "-xpf", input}, t.lease); err != nil {
		return fmt.Errorf("restore %q: tar: %w", name, err)
	}
	if maint, err = lockMaintenance(cfg, unix.LOCK_SH); err != nil {
		return err
	}
	defer maint.Close()
	if err := sn.Commit(ctx, name, t.id+"-root"); err != nil {
		return fmt.Errorf("restore: commit %q: %w", name, err)
	}
	t.forget(t.id + "-root")
	logger.Info("restored", "snapshot", name, "input", input)
	if setHead {
		if err := publishHead(cfg.State, expectHead, name); err != nil {
			return fmt.Errorf("restore: snapshot %q kept but not published: %w", name, err)
		}
		logger.Info("published", "snapshot", name, "previous", expectHead)
	}
	fmt.Fprintln(clientStdout, name)
	return nil
}

func fileSHA256(path string) (string, error) {
	file, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer file.Close()
	hash := sha256.New()
	if _, err := io.Copy(hash, file); err != nil {
		return "", err
	}
	return hex.EncodeToString(hash.Sum(nil)), nil
}

// --- archive partials (R4) -----------------------------------------------

func archiveDir(cfg *Config) string { return filepath.Join(cfg.State, "archives") }

type archiveJournal struct {
	Partial string `json:"partial"`
}

// beginArchive records the partial file of transient ID before it exists.
func beginArchive(cfg *Config, id, partial string) error {
	if err := os.MkdirAll(archiveDir(cfg), 0700); err != nil {
		return err
	}
	data, err := json.Marshal(archiveJournal{Partial: partial})
	if err != nil {
		return err
	}
	return writeAtomic(filepath.Join(archiveDir(cfg), id+".json"), append(data, '\n'))
}

// endArchive removes the partial, then its journal: the same step for the
// archive itself and for the recovery of a killed one.
func endArchive(cfg *Config, id, partial string) {
	if err := os.Remove(partial); err != nil && !errors.Is(err, os.ErrNotExist) {
		logger.Error("archive: remove partial failed; the next recovery pass retries", "path", partial, "error", err)
		return
	}
	_ = os.Remove(filepath.Join(archiveDir(cfg), id+".json"))
}

// finishArchives ends every journaled archive whose transient's lease is
// free (its process is gone): it removes the partial the kill left. Only a
// path named <output>.partial-<id> of its own journal is removed.
func finishArchives(cfg *Config) {
	journals, _ := filepath.Glob(filepath.Join(archiveDir(cfg), "*.json"))
	for _, path := range journals {
		id := strings.TrimSuffix(filepath.Base(path), ".json")
		held, probed, err := probeLease(leasePath(cfg, id))
		if err != nil || held {
			continue
		}
		data, err := os.ReadFile(path)
		var j archiveJournal
		if err == nil {
			err = json.Unmarshal(data, &j)
		}
		if err != nil || !strings.HasSuffix(j.Partial, ".partial-"+id) || !filepath.IsAbs(j.Partial) {
			logger.Error("archive journal unreadable; left for the operator", "path", path, "error", err)
		} else {
			endArchive(cfg, id, j.Partial)
			logger.Info("killed archive's partial removed", "path", j.Partial)
		}
		if probed != nil {
			probed.Close()
		}
	}
}

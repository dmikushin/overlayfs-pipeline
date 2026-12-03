package main

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"time"

	api "github.com/containerd/containerd/api/services/snapshots/v1"
	"github.com/containerd/containerd/v2/core/snapshots"
	"github.com/containerd/containerd/v2/core/snapshots/proxy"
	"github.com/containerd/errdefs"
	"golang.org/x/sys/unix"
)

var errStaleHead = errors.New("stale generation")

func readHead(state string) (string, error) {
	data, err := os.ReadFile(filepath.Join(state, "head"))
	if errors.Is(err, os.ErrNotExist) {
		return "", nil
	}
	if err != nil {
		return "", fmt.Errorf("read generation head: %w", err)
	}
	head := strings.TrimSpace(string(data))
	if head == "" {
		return "", errors.New("generation head file is empty")
	}
	return head, nil
}

func runBuild(ctx context.Context, state, socket, path, parent, name string, publish bool, args []string) error {
	if err := os.MkdirAll(state, 0700); err != nil {
		return fmt.Errorf("create publication directory: %w", err)
	}
	head, err := readHead(state)
	if err != nil {
		return err
	}
	if parent == "" && name == "" {
		parent = head
	}
	if head == "" && parent == "" && !publish && name == "" {
		return errors.New("no base generation; initialize with run -publish")
	}
	if publish && parent != head {
		return fmt.Errorf("publication requires the current head: expected %q, got %q", head, parent)
	}
	conn, err := connect(socket)
	if err != nil {
		return err
	}
	defer conn.Close()
	sn := proxy.NewSnapshotter(api.NewSnapshotsClient(conn), "build-overlay")
	if name != "" {
		if _, err := sn.Stat(ctx, name); err == nil {
			return fmt.Errorf("snapshot %q already exists; refusing to run build", name)
		} else if !errdefs.IsNotFound(err) {
			return fmt.Errorf("inspect destination %q: %w", name, err)
		}
	}
	physical, depth, err := snapshotDepth(ctx, sn, parent)
	if err != nil {
		return err
	}
	if depth >= 24 {
		physical, err = checkpoint(ctx, sn, state, path, parent)
		if err != nil {
			return fmt.Errorf("compact build base %q: %w", parent, err)
		}
	}
	var nonce [16]byte
	if _, err := rand.Read(nonce[:]); err != nil {
		return err
	}
	id := hex.EncodeToString(nonce[:])
	active := "build-" + id
	lease, err := os.OpenFile(filepath.Join(state, active+".lease"), os.O_CREATE|os.O_EXCL|os.O_RDWR, 0600)
	if err != nil {
		return fmt.Errorf("create build lease: %w", err)
	}
	defer lease.Close()
	if err := unix.Flock(int(lease.Fd()), unix.LOCK_EX); err != nil {
		return fmt.Errorf("lock build lease: %w", err)
	}
	leaseName := lease.Name()
	mounts, err := sn.Prepare(ctx, active, physical)
	if err != nil {
		return fmt.Errorf("prepare build from %q: %w", parent, err)
	}
	defer func() {
		if active == "" {
			_ = os.Remove(leaseName)
			return
		}
		cleanup, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if err := sn.Remove(cleanup, active); err != nil {
			fmt.Fprintf(os.Stderr, "build-snapshotter: remove active snapshot %s: %v\n", active, err)
			return
		}
		_ = os.Remove(leaseName)
	}()
	if err := execute(ctx, path, mounts, args, lease); err != nil {
		return fmt.Errorf("build command: %w", err)
	}
	if name != "" {
		if err := sn.Commit(ctx, name, active); err != nil {
			return fmt.Errorf("commit snapshot %q: %w", name, err)
		}
		active = ""
		return nil
	}
	if !publish {
		return nil
	}
	// Commit before taking the publication lock: scanning the upper can be slow.
	// A crash between commit and publication leaves a retained, unpublished generation.
	generation := "gen-" + id
	if err := sn.Commit(ctx, generation, active); err != nil {
		return fmt.Errorf("commit snapshot: %w", err)
	}
	active = ""
	if err := publishHead(state, parent, generation); err != nil {
		// Rename may have succeeded even if syncing the directory failed.
		// A stale publisher never changed head, so only then reclaim its snapshot.
		if errors.Is(err, errStaleHead) {
			cleanup, cancel := context.WithTimeout(context.Background(), 5*time.Second)
			defer cancel()
			return errors.Join(err, sn.Remove(cleanup, generation))
		}
		return err
	}
	fmt.Fprintln(os.Stderr, "build-snapshotter: published", generation)
	return nil
}

func snapshotDepth(ctx context.Context, sn snapshots.Snapshotter, parent string) (string, int, error) {
	if parent != "" {
		flat := "flat-" + parent
		if info, err := sn.Stat(ctx, flat); err == nil {
			if info.Kind != snapshots.KindCommitted || info.Parent != "" {
				return "", 0, fmt.Errorf("invalid checkpoint %q", flat)
			}
			return flat, 1, nil
		} else if !errdefs.IsNotFound(err) {
			return "", 0, fmt.Errorf("inspect checkpoint %q: %w", flat, err)
		}
	}
	depth := 0
	for key := parent; key != ""; depth++ {
		info, err := sn.Stat(ctx, key)
		if err != nil {
			return "", 0, fmt.Errorf("inspect parent %q: %w", key, err)
		}
		if info.Kind != snapshots.KindCommitted {
			return "", 0, fmt.Errorf("parent %q is not committed", key)
		}
		key = info.Parent
	}
	return parent, depth, nil
}

// checkpoint copies the merged view, not raw OverlayFS uppers: deletions
// and opaque directories must already be resolved in the new root.
func checkpoint(ctx context.Context, sn snapshots.Snapshotter, state, path, parent string) (string, error) {
	name := "flat-" + parent
	lock, err := os.OpenFile(filepath.Join(state, name+".lock"), os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return "", err
	}
	defer lock.Close()
	if err := unix.Flock(int(lock.Fd()), unix.LOCK_EX); err != nil {
		return "", err
	}
	physical, depth, err := snapshotDepth(ctx, sn, parent)
	if err != nil {
		return "", err
	}
	if depth == 1 {
		return physical, nil
	}
	dest, err := os.MkdirTemp(state, ".compact-")
	if err != nil {
		return "", err
	}
	defer os.Remove(dest)
	viewKey, active := filepath.Base(dest)+"-view", filepath.Base(dest)+"-root"
	remove := func(key string) {
		cleanup, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if err := sn.Remove(cleanup, key); err != nil && !errdefs.IsNotFound(err) {
			fmt.Fprintf(os.Stderr, "build-snapshotter: remove checkpoint temporary %q: %v\n", key, err)
		}
	}
	view, err := sn.View(ctx, viewKey, physical)
	if err != nil {
		return "", err
	}
	defer remove(viewKey)
	root, err := sn.Prepare(ctx, active, "")
	if err != nil {
		return "", err
	}
	defer remove(active)
	payload, err := json.Marshal(view)
	if err != nil {
		return "", err
	}
	binary, err := os.Executable()
	if err != nil {
		return "", err
	}
	if err := execute(ctx, dest, root, []string{binary, "mount-worker", path, string(payload), "cp", "-a", "--", path + "/.", dest}); err != nil {
		return "", fmt.Errorf("copy merged snapshot: %w", err)
	}
	if err := sn.Commit(ctx, name, active); err != nil {
		return "", err
	}
	fmt.Fprintf(os.Stderr, "build-snapshotter: compacted %q (%d layers) into %q\n", parent, depth, name)
	return name, nil
}

func publishHead(state, expected, next string) error {
	lock, err := os.OpenFile(filepath.Join(state, "publish.lock"), os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return err
	}
	defer lock.Close()
	if err := unix.Flock(int(lock.Fd()), unix.LOCK_EX); err != nil {
		return fmt.Errorf("lock publication: %w", err)
	}
	current, err := readHead(state)
	if err != nil {
		return err
	}
	if current != expected {
		return fmt.Errorf("%w: built on %q, head is %q; %q was not published", errStaleHead, expected, current, next)
	}
	file, err := os.CreateTemp(state, ".head-")
	if err != nil {
		return err
	}
	defer os.Remove(file.Name())
	_, writeErr := fmt.Fprintln(file, next)
	if writeErr == nil {
		writeErr = file.Sync()
	}
	if err := errors.Join(writeErr, file.Close()); err != nil {
		return err
	}
	if err := os.Rename(file.Name(), filepath.Join(state, "head")); err != nil {
		return fmt.Errorf("publish %q: %w", next, err)
	}
	dir, err := os.Open(state)
	if err != nil {
		return err
	}
	defer dir.Close()
	return dir.Sync()
}

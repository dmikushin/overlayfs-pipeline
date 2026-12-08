package main

// Space by consumer (status): every directory the engine writes, measured in
// bytes (st_blocks) and inodes, grouped by the filesystem it lives on, each
// with the command that reclaims it; what the filesystem reports as used and
// no consumer accounts for is listed as outside_engine. An inode with several
// links is counted once, by the first consumer that reaches it (blob objects
// before the layers that link them). Walks never leave the filesystem they
// started on, so worktree mounts and build views are not counted through.
//
// A directory the caller cannot read (an agent's 0700 uppers seen by the
// service) is not guessed at: the consumer reports how many entries were
// unreadable, and their bytes show up in outside_engine. Run status as root
// to attribute them.

import (
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"slices"
	"strings"

	"golang.org/x/sys/unix"
)

// breakdownTop is how many of the largest worktrees each project lists.
const breakdownTop = 5

type spaceItem struct {
	Name   string `json:"name"`
	Bytes  uint64 `json:"bytes"`
	Inodes uint64 `json:"inodes"`
}

type spaceConsumer struct {
	Consumer   string   `json:"consumer"`
	Project    string   `json:"project,omitempty"`
	Paths      []string `json:"paths"`
	Bytes      uint64   `json:"bytes"`
	Inodes     uint64   `json:"inodes"`
	Unreadable int      `json:"unreadable,omitempty"`
	// UnreadableDirs names what this caller could not read, as
	// "uid <owner>: <path>": only that user (or root) sees inside.
	UnreadableDirs []string    `json:"unreadable_dirs,omitempty"`
	Reclaim        string      `json:"reclaim"`
	Top            []spaceItem `json:"top,omitempty"`
}

type spaceFS struct {
	Mount       string           `json:"fs"`
	UsedBytes   uint64           `json:"used_bytes"`
	UsedInodes  uint64           `json:"used_inodes"`
	FreeBytes   uint64           `json:"free_bytes"`
	FreeInodes  uint64           `json:"free_inodes"`
	Consumers   []*spaceConsumer `json:"consumers"`
	OutsideB    int64            `json:"outside_engine_bytes"`
	OutsideI    int64            `json:"outside_engine_inodes"`
	OutsideHint string           `json:"outside_engine_reclaim"`
}

// spaceWalker measures trees once per inode across all consumers.
type spaceWalker struct {
	seen map[[2]uint64]bool
	fss  map[uint64]*spaceFS
	devs []uint64
}

func newSpaceWalker() *spaceWalker {
	return &spaceWalker{seen: map[[2]uint64]bool{}, fss: map[uint64]*spaceFS{}}
}

// fsOf returns the report of the filesystem PATH lives on (nil when PATH is
// missing).
func (w *spaceWalker) fsOf(path string) (*spaceFS, uint64) {
	var st unix.Stat_t
	if unix.Lstat(path, &st) != nil {
		return nil, 0
	}
	if f, ok := w.fss[st.Dev]; ok {
		return f, st.Dev
	}
	var sfs unix.Statfs_t
	if unix.Statfs(path, &sfs) != nil {
		return nil, 0
	}
	bsize := uint64(sfs.Bsize)
	f := &spaceFS{Mount: mountPointOf(path, st.Dev),
		UsedBytes: (sfs.Blocks - sfs.Bfree) * bsize, FreeBytes: sfs.Bavail * bsize,
		UsedInodes: sfs.Files - sfs.Ffree, FreeInodes: sfs.Ffree}
	w.fss[st.Dev] = f
	w.devs = append(w.devs, st.Dev)
	return f, st.Dev
}

// mountPointOf climbs from PATH to the topmost directory on the same device.
func mountPointOf(path string, dev uint64) string {
	path = filepath.Clean(path)
	for {
		parent := filepath.Dir(path)
		var st unix.Stat_t
		if parent == path || unix.Lstat(parent, &st) != nil || st.Dev != dev {
			return path
		}
		path = parent
	}
}

// add measures PATH (a file or a tree) into C; SKIP names paths not walked
// (another consumer's part of the tree).
func (w *spaceWalker) add(c *spaceConsumer, path string, skip map[string]bool) (bytes, inodes uint64) {
	_, dev := w.fsOf(path)
	if dev == 0 && !exists(path) {
		return 0, 0
	}
	_ = filepath.WalkDir(path, func(p string, d fs.DirEntry, err error) error {
		if err != nil {
			if errors.Is(err, fs.ErrPermission) {
				c.unreadable(p)
			}
			if d != nil && d.IsDir() {
				return fs.SkipDir
			}
			return nil
		}
		if skip[p] {
			if d.IsDir() {
				return fs.SkipDir
			}
			return nil
		}
		var st unix.Stat_t
		if unix.Lstat(p, &st) != nil {
			return nil
		}
		if st.Dev != dev {
			return fs.SkipDir // a mount on top (worktree, build view): not this filesystem
		}
		key := [2]uint64{st.Dev, st.Ino}
		if w.seen[key] {
			return nil
		}
		w.seen[key] = true
		bytes += uint64(st.Blocks) * 512
		inodes++
		return nil
	})
	c.Bytes += bytes
	c.Inodes += inodes
	c.Paths = append(c.Paths, path)
	return bytes, inodes
}

// unreadable records PATH as not readable by this caller, named with its
// owner's uid.
func (c *spaceConsumer) unreadable(path string) {
	c.Unreadable++
	owner := "unknown"
	var st unix.Stat_t
	if unix.Lstat(path, &st) == nil {
		owner = fmt.Sprint(st.Uid)
	}
	c.UnreadableDirs = append(c.UnreadableDirs, fmt.Sprintf("uid %s: %s", owner, path))
}

func exists(path string) bool {
	_, err := os.Lstat(path)
	return err == nil
}

// consumer returns the report entry for NAME (and PROJECT) on PATH's
// filesystem, creating it.
func (w *spaceWalker) consumer(path, name, project, reclaim string) *spaceConsumer {
	f, _ := w.fsOf(path)
	if f == nil {
		return nil
	}
	for _, c := range f.Consumers {
		if c.Consumer == name && c.Project == project {
			return c
		}
	}
	c := &spaceConsumer{Consumer: name, Project: project, Reclaim: reclaim}
	f.Consumers = append(f.Consumers, c)
	return c
}

func (w *spaceWalker) measure(path, name, project, reclaim string, skip map[string]bool) *spaceConsumer {
	c := w.consumer(path, name, project, reclaim)
	if c != nil {
		w.add(c, path, skip)
	}
	return c
}

// spaceBreakdown measures every consumer of the engine's filesystems.
func spaceBreakdown(cfg *Config) []*spaceFS {
	w := newSpaceWalker()
	reserve := reserveDir(cfg)
	type wtProject struct {
		name   string
		layers string
		root   string
		caches map[string]cacheVolume
	}
	var projects []wtProject
	if names, err := projectNames(cfg); err == nil {
		for _, name := range names {
			p, err := loadProject(cfg, name)
			if err != nil {
				continue
			}
			wp := wtProject{name: name}
			if p.file.Worktree != nil {
				wp.root = p.file.Worktree.Root
				if cfg.WorktreeLayers != "" {
					wp.layers = filepath.Join(cfg.WorktreeLayers, name)
				}
			}
			if p.file.Landing != nil {
				wp.caches = p.file.Landing.Caches
			}
			projects = append(projects, wp)
		}
	}
	// E first: preallocated, never reclaimable.
	const eHint = "engine reserve E (preallocated for journals and audit at a full filesystem); not reclaimable"
	w.measure(reserve, "engine.reserve", "", eHint, nil)
	for _, p := range projects {
		if p.layers != "" {
			w.measure(filepath.Join(p.layers, ".reserve"), "engine.reserve", "", eHint, nil)
		}
	}
	// Blob objects before the layers that hard-link them.
	for _, p := range projects {
		if p.layers == "" {
			continue
		}
		gc := fmt.Sprintf("objects no layer links: `build-snapshotter wtchain -project %s -op gc -apply` (runs every reap_interval_seconds)", p.name)
		w.measure(filepath.Join(p.layers, "objects"), "store.blob_objects", p.name, gc, nil)
		w.measure(p.layers, "store.worktree_layers", p.name,
			fmt.Sprintf("layers no registered worktree uses: `build-snapshotter wtchain -project %s -op gc -apply`; deep chains: `-op compact`", p.name),
			map[string]bool{filepath.Join(p.layers, "objects"): true, filepath.Join(p.layers, ".reserve"): true})
	}
	w.measure(cfg.Root, "store.snapshots", "", "snapshots no root or lease holds: `build-snapshotter sweep -apply` (also run in the background every maintenance_min_interval_seconds)", nil)
	temp := "temporary: build views and exec -commit directories of finished requests are removed every reap_interval_seconds; a held one belongs to a running request"
	w.measure(cfg.View, "store.temporary", "", temp, nil)
	w.measure(execDir(cfg), "store.temporary", "", temp, nil)
	if cfg.Projects != "" {
		w.measure(cfg.Projects, "store.repositories", "", "canonical repositories and project records: `build-snapshotter down -project P -purge` (operator) for a project no longer needed", nil)
	}
	w.measure(cfg.State, "engine.state", "", "leases, locks, journals and records; not reclaimable while the engine runs",
		map[string]bool{execDir(cfg): true, reserve: true})
	if cfg.LogFile != "" {
		logs, _ := filepath.Glob(cfg.LogFile + "*")
		for _, log := range logs {
			w.measure(log, "engine.logs", "", fmt.Sprintf("audit log, rotated at log_max_bytes=%d keeping log_keep=%d", cfg.LogMaxBytes, cfg.LogKeep), nil)
		}
	}
	for _, p := range projects {
		for _, name := range slices.Sorted(mapKeys(p.caches)) {
			w.measure(p.caches[name].Path, "cache_volumes", p.name,
				fmt.Sprintf("rebuildable cache volumes: empty a volume while no build of %s runs, or `build-snapshotter down -project %s -purge`", p.name, p.name), nil)
		}
	}
	for _, p := range projects {
		if p.root != "" {
			w.uppers(p.name, p.root)
		}
	}
	var out []*spaceFS
	for _, dev := range w.devs {
		f := w.fss[dev]
		var b, i uint64
		for _, c := range f.Consumers {
			b, i = b+c.Bytes, i+c.Inodes
		}
		f.OutsideB, f.OutsideI = int64(f.UsedBytes)-int64(b), int64(f.UsedInodes)-int64(i)
		f.OutsideHint = "not written by the engine, plus engine directories this caller cannot read (listed as unreadable_dirs); " +
			"find the owner with `du -x " + f.Mount + "` run as root (as another user du cannot read private directories either)"
		out = append(out, f)
	}
	return out
}

func mapKeys[V any](m map[string]V) func(func(string) bool) {
	return func(yield func(string) bool) {
		for k := range m {
			if !yield(k) {
				return
			}
		}
	}
}

// uppers measures the worktree uppers of PROJECT under ROOT: every caller's
// <root>/.overlayfs-pipeline-wt-<uid>/<project>/<name>, trash apart, with
// the largest worktrees named.
func (w *spaceWalker) uppers(project, root string) {
	dirs, _ := filepath.Glob(filepath.Join(root, ".overlayfs-pipeline-wt-*", project))
	parents, _ := filepath.Glob(filepath.Join(root, ".overlayfs-pipeline-wt-*"))
	upperHint := fmt.Sprintf("worktree uppers: the owner runs `build-snapshotter worktree remove NAME` (project %s); idle saved ones: `worktree reap --apply`", project)
	trashHint := "worktree trash: expires after trash_hours, evicted largest-first past trash_max_bytes; the owner restores with `worktree undelete`"
	for _, parent := range parents {
		if _, err := os.ReadDir(parent); err != nil {
			if c := w.consumer(parent, "worktree.uppers", project, upperHint); c != nil {
				c.unreadable(parent)
				c.Paths = append(c.Paths, parent)
			}
		}
	}
	for _, dir := range dirs {
		uid := strings.TrimPrefix(filepath.Base(filepath.Dir(dir)), ".overlayfs-pipeline-wt-")
		w.measure(filepath.Join(dir, ".reserve"), "engine.reserve", "", "engine reserve E (preallocated for journals and audit at a full filesystem); not reclaimable", nil)
		entries, err := os.ReadDir(dir)
		uc := w.consumer(dir, "worktree.uppers", project, upperHint)
		if uc == nil {
			continue
		}
		if err != nil {
			uc.unreadable(dir)
			uc.Paths = append(uc.Paths, dir)
			continue
		}
		var items []spaceItem
		for _, e := range entries {
			full := filepath.Join(dir, e.Name())
			if e.Name() == ".reserve" {
				continue
			}
			if e.IsDir() {
				if tc := w.consumer(full, "worktree.trash", project, trashHint); tc != nil {
					w.add(tc, filepath.Join(full, "trash"), nil)
				}
			}
			b, i := w.add(uc, full, map[string]bool{filepath.Join(full, "trash"): true})
			items = append(items, spaceItem{Name: uid + "/" + e.Name(), Bytes: b, Inodes: i})
		}
		uc.Top = append(uc.Top, items...)
	}
	// One top list per project and filesystem.
	for _, f := range w.fss {
		for _, c := range f.Consumers {
			if c.Consumer == "worktree.uppers" && c.Project == project {
				slices.SortFunc(c.Top, func(a, b spaceItem) int {
					if a.Bytes != b.Bytes {
						if a.Bytes > b.Bytes {
							return -1
						}
						return 1
					}
					return strings.Compare(a.Name, b.Name)
				})
				c.Top = c.Top[:min(len(c.Top), breakdownTop)]
			}
		}
	}
}

// printSpace writes the breakdown as one line per consumer.
func printSpace(fss []*spaceFS) {
	for _, f := range fss {
		fmt.Fprintf(clientStdout, "space fs=%s used_bytes=%d used_inodes=%d free_bytes=%d free_inodes=%d\n",
			f.Mount, f.UsedBytes, f.UsedInodes, f.FreeBytes, f.FreeInodes)
		for _, c := range f.Consumers {
			project := ""
			if c.Project != "" {
				project = " project=" + c.Project
			}
			unreadable := ""
			if c.Unreadable > 0 {
				unreadable = fmt.Sprintf(" unreadable=%d unreadable_dirs=%q", c.Unreadable, strings.Join(c.UnreadableDirs, "; "))
			}
			reclaim := c.Reclaim
			if c.Unreadable > 0 {
				reclaim += fmt.Sprintf("; %d directories are private to their owners (unreadable_dirs), their bytes are counted in outside_engine: "+
					"run `build-snapshotter worktree ls` (or this status) as that uid, or as root, to see their breakdown", c.Unreadable)
			}
			fmt.Fprintf(clientStdout, "space fs=%s consumer=%s%s bytes=%d inodes=%d%s reclaim=%q\n",
				f.Mount, c.Consumer, project, c.Bytes, c.Inodes, unreadable, reclaim)
			for n, item := range c.Top {
				fmt.Fprintf(clientStdout, "space fs=%s consumer=%s%s top%d=%s bytes=%d inodes=%d\n",
					f.Mount, c.Consumer, project, n+1, item.Name, item.Bytes, item.Inodes)
			}
		}
		fmt.Fprintf(clientStdout, "space fs=%s consumer=outside_engine bytes=%d inodes=%d reclaim=%q\n",
			f.Mount, f.OutsideB, f.OutsideI, f.OutsideHint)
	}
}

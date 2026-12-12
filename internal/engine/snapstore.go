package engine

// The snapshot store. It replaces containerd's overlay snapshotter and the
// gRPC hop that served it: each process of this program opens the store
// itself. The plugin socket remains only so the daemon can prove the store
// is open (a Stat of a key no snapshot has, answered not-found) and so a
// successor still waits for the predecessor's lock before it accepts.
//
// On disk, under the configured root:
//
//	metadata.db     one JSON document, replaced by writeAtomic (file fsync,
//	                rename, directory fsync): a kill leaves the previous
//	                document or the new one
//	metadata.lock   flock taken for one operation
//	boot.lock       exclusive while this process opens the store, then shared
//	                until Close; a successor's exclusive open waits here
//	snapshots/<id>/fs
//	snapshots/<id>/work   active snapshots only
//
// A kill after the directory is renamed into place and before the document
// names it leaves an orphan directory. Cleanup removes directories the
// document does not name, and the next id is one past every directory and
// every recorded id, so an orphan is never reused as a live id.

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// Kind is the snapshot kind callers branch on. The numbers and the String
// values match the containerd kinds the logs and `list` already print.
type Kind uint8

const (
	KindUnknown Kind = iota
	KindView
	KindActive
	KindCommitted
)

func (k Kind) String() string {
	switch k {
	case KindView:
		return "View"
	case KindActive:
		return "Active"
	case KindCommitted:
		return "Committed"
	default:
		return "Unknown"
	}
}

// Info is what Stat and Walk report. Callers read Name, Parent and Kind.
type Info struct {
	Name    string
	Parent  string
	Kind    Kind
	Created time.Time
	Updated time.Time
}

// Usage is the frozen (committed) or live (active) size of one snapshot.
// Size is 512-byte blocks, the unit containerd's DiskUsage reported.
type Usage struct {
	Inodes int64
	Size   int64
}

// Mount is one mount the caller either performs (mountAll) or rewrites into
// a fuse-overlayfs invocation (forkMounts). JSON names are the Go names: the
// mount worker unmarshals this struct.
type Mount struct {
	Type    string
	Source  string
	Target  string
	Options []string
}

// Opt is the unused option containerd's Prepare accepted. No caller sets one.
type Opt struct{}

// WalkFunc is called once per snapshot. A non-nil error stops the walk.
type WalkFunc func(context.Context, Info) error

// Snapshotter is the store surface the engine uses. It is the subset of
// containerd's interface the call sites actually call.
type Snapshotter interface {
	Stat(ctx context.Context, key string) (Info, error)
	Usage(ctx context.Context, key string) (Usage, error)
	Mounts(ctx context.Context, key string) ([]Mount, error)
	Prepare(ctx context.Context, key, parent string, opts ...Opt) ([]Mount, error)
	View(ctx context.Context, key, parent string, opts ...Opt) ([]Mount, error)
	Commit(ctx context.Context, name, key string, opts ...Opt) error
	Remove(ctx context.Context, key string) error
	Walk(ctx context.Context, fn WalkFunc, filters ...string) error
	Close() error
}

// Cleaner reclaims snapshot directories the document no longer names.
type Cleaner interface {
	Cleanup(ctx context.Context) error
}

var (
	errNotFound           = errors.New("snapshot: not found")
	errAlreadyExists      = errors.New("snapshot: already exists")
	errFailedPrecondition = errors.New("snapshot: failed precondition")
)

func isNotFound(err error) bool {
	// A missing layer file is not a missing snapshot record. containerd's
	// not-found does not match a plain lstat error; matching it made
	// backendUsage skip a live active snapshot whose upper was gone and
	// report zero.
	return errors.Is(err, errNotFound)
}

func isFailedPrecondition(err error) bool {
	return errors.Is(err, errFailedPrecondition)
}

const (
	metaName       = "metadata.db"
	metaLockName   = "metadata.lock"
	bootLockName   = "boot.lock"
	metaVersion    = 1
	readinessProbe = "stat\n"
	readinessReply = "notfound\n"
)

type snapRec struct {
	ID      string `json:"id"`
	Name    string `json:"name"`
	Parent  string `json:"parent"`
	Kind    string `json:"kind"`
	Size    int64  `json:"size"`
	Inodes  int64  `json:"inodes"`
	Created int64  `json:"created"`
	Updated int64  `json:"updated"`
}

type metaDoc struct {
	Version int       `json:"version"`
	Next    int       `json:"next"`
	Snaps   []snapRec `json:"snaps"`
}

func (d *metaDoc) byName() map[string]*snapRec {
	m := make(map[string]*snapRec, len(d.Snaps))
	for i := range d.Snaps {
		m[d.Snaps[i].Name] = &d.Snaps[i]
	}
	return m
}

type store struct {
	root    string
	boot    *os.File // held shared (or exclusive during open) until Close
	options []string // overlay options added to every overlay mount
}

// lockBoot opens the boot lock and locks it. LOCK_EX blocks until every
// holder of the shared lock (the predecessor and its in-flight opens) has
// closed it. LOCK_SH blocks until the opener has downgraded its exclusive
// lock, which it does only after Cleanup.
func lockBoot(root string, how int) (*os.File, error) {
	if err := os.MkdirAll(root, 0700); err != nil {
		return nil, err
	}
	f, err := os.OpenFile(filepath.Join(root, bootLockName), os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return nil, fmt.Errorf("snapshot store: open boot lock: %w", err)
	}
	if err := unix.Flock(int(f.Fd()), how); err != nil {
		f.Close()
		return nil, fmt.Errorf("snapshot store: lock boot: %w", err)
	}
	return f, nil
}

// openMeta loads the document. It does not take the boot lock: the caller
// holds it. A missing or whitespace document beside snapshot directories is
// refused, not replaced: an empty document makes Cleanup delete those
// directories. A truly empty store (no snapshot directories) is initialized.
// A document this process did not write is refused, not replaced.
func openMeta(root string) (*store, error) {
	if err := lostMetadata(root); err != nil {
		return nil, err
	}
	s := &store{root: root, options: overlayOptions()}
	path := filepath.Join(root, metaName)
	b, err := os.ReadFile(path)
	missing := errors.Is(err, os.ErrNotExist)
	if err != nil && !missing {
		return nil, fmt.Errorf("snapshot store: read %s: %w", path, err)
	}
	if missing || len(bytesTrimSpace(b)) == 0 || version1NamesNothing(b) {
		// Directories here are pre-publication only: lostMetadata refused
		// any unmarked one. Reclaim the marked ones, keeping Next monotonic,
		// then initialize a missing or blank document.
		if err := s.recoverPrePublication(); err != nil {
			return nil, err
		}
		if missing || len(bytesTrimSpace(b)) == 0 {
			if err := os.MkdirAll(filepath.Join(root, "snapshots"), 0700); err != nil {
				return nil, err
			}
			if _, err := os.Stat(path); errors.Is(err, os.ErrNotExist) {
				if err := s.saveMeta(&metaDoc{Version: metaVersion}); err != nil {
					return nil, err
				}
			}
		}
		return s, nil
	}
	if _, err := s.load(); err != nil {
		return nil, err
	}
	if err := os.MkdirAll(filepath.Join(root, "snapshots"), 0700); err != nil {
		return nil, err
	}
	return s, nil
}

// lostMetadata is the check serveOn and every dial share. A missing or
// whitespace metadata.db, or a version-1 document that names no snapshots,
// beside snapshot directories must not be opened: Cleanup would delete the
// layers. A store with no snapshot directories is not this case, so a fresh
// root is still initialized. A non-blank file that is not that empty
// version-1 document is not this check (a containerd metadata.db, a wrong
// version, and truncated JSON are refused by load, not rewritten).
func lostMetadata(root string) error {
	path := filepath.Join(root, metaName)
	b, err := os.ReadFile(path)
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		return fmt.Errorf("serve: inspect %s: %w", path, err)
	}
	class, cerr := classifySnapshotDirs(root)
	if cerr != nil {
		return cerr
	}
	if len(class.unmarked) == 0 {
		return nil
	}
	// A foreign document is load's refusal. Do not rewrite it and do not
	// delete the directories here.
	if err == nil && len(bytesTrimSpace(b)) > 0 {
		var doc metaDoc
		if json.Unmarshal(b, &doc) != nil || doc.Version != metaVersion {
			return nil
		}
		if !version1NamesNothing(b) {
			named := map[string]bool{}
			for _, rec := range doc.Snaps {
				named[rec.ID] = true
			}
			for _, id := range class.unmarked {
				if !named[id] {
					return unmarkedSnapshot(root, path, id)
				}
			}
			return nil
		}
	}
	return unmarkedSnapshot(root, path, class.unmarked[0])
}

func unmarkedSnapshot(root, meta, id string) error {
	return fmt.Errorf("serve: %s/snapshots/%s has no pre-publication marker and %s does not name it; refusing to start, because deleting an unmarked directory can destroy a snapshot whose record was lost. Restore metadata.db, or move the snapshot directories away yourself", root, id, meta)
}

// version1NamesNothing reports whether b is a version-1 document with no
// snapshot records. Other bytes are not this shape: load refuses them.
func version1NamesNothing(b []byte) bool {
	var doc metaDoc
	if err := json.Unmarshal(b, &doc); err != nil {
		return false
	}
	return doc.Version == metaVersion && len(doc.Snaps) == 0
}

const preparingSuffix = ".preparing"

// A preparing marker is written before placeSnapshotDir and removed only
// after saveMeta has returned, so the rename and the directory fsync have
// both finished. A kill in between leaves the marker. An unmarked numeric
// directory is not that kill: it may already have been published.
func preparingPath(root, id string) string {
	return filepath.Join(root, "snapshots", id+preparingSuffix)
}

func markPreparing(root, id string) error {
	if err := os.MkdirAll(filepath.Join(root, "snapshots"), 0700); err != nil {
		return err
	}
	return writeAtomic(preparingPath(root, id), []byte("preparing "+id+"\n"))
}

func preparingMarkValid(root, id string) bool {
	b, err := os.ReadFile(preparingPath(root, id))
	if err != nil {
		return false
	}
	return strings.TrimSpace(string(b)) == "preparing "+id
}

func clearPreparing(root, id string) error {
	if err := os.Remove(preparingPath(root, id)); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	return fsyncDir(filepath.Join(root, "snapshots"))
}

type dirClass struct {
	marked   []string
	unmarked []string
	temps    []string
	maxID    int
}

func classifySnapshotDirs(root string) (dirClass, error) {
	var class dirClass
	entries, err := os.ReadDir(filepath.Join(root, "snapshots"))
	if errors.Is(err, os.ErrNotExist) {
		return class, nil
	}
	if err != nil {
		return class, fmt.Errorf("serve: inspect %s/snapshots: %w", root, err)
	}
	for _, entry := range entries {
		name := entry.Name()
		if strings.HasPrefix(name, "new-") && entry.IsDir() {
			class.temps = append(class.temps, name)
			continue
		}
		if strings.HasSuffix(name, preparingSuffix) && !entry.IsDir() {
			continue
		}
		if !entry.IsDir() {
			class.unmarked = append(class.unmarked, name)
			continue
		}
		id, err := strconv.Atoi(name)
		if err != nil {
			class.unmarked = append(class.unmarked, name)
			continue
		}
		if id > class.maxID {
			class.maxID = id
		}
		if preparingMarkValid(root, name) {
			class.marked = append(class.marked, name)
		} else {
			class.unmarked = append(class.unmarked, name)
		}
	}
	return class, nil
}

// recoverPrePublication deletes directories that were marked before
// publication, and only those, after the document's Next is at least the
// highest such id. An unmarked directory is not deleted.
func (s *store) recoverPrePublication() error {
	class, err := classifySnapshotDirs(s.root)
	if err != nil {
		return err
	}
	if len(class.unmarked) > 0 {
		return lostMetadata(s.root)
	}
	if class.maxID > 0 {
		if err := s.bumpNext(class.maxID); err != nil {
			return err
		}
	}
	for _, id := range class.marked {
		if err := s.discardSnapshotDir(id); err != nil {
			return err
		}
		if err := clearPreparing(s.root, id); err != nil {
			return err
		}
	}
	for _, name := range class.temps {
		if err := s.discardSnapshotDir(name); err != nil {
			return err
		}
	}
	entries, err := os.ReadDir(filepath.Join(s.root, "snapshots"))
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	for _, entry := range entries {
		if entry.IsDir() || !strings.HasSuffix(entry.Name(), preparingSuffix) {
			continue
		}
		id := strings.TrimSuffix(entry.Name(), preparingSuffix)
		if _, err := os.Stat(filepath.Join(s.root, "snapshots", id)); errors.Is(err, os.ErrNotExist) {
			if err := clearPreparing(s.root, id); err != nil {
				return err
			}
		}
	}
	return nil
}

func (s *store) bumpNext(maxID int) error {
	path := filepath.Join(s.root, metaName)
	b, err := os.ReadFile(path)
	var doc metaDoc
	if err == nil && len(bytesTrimSpace(b)) > 0 {
		if err := json.Unmarshal(b, &doc); err != nil || doc.Version != metaVersion || len(doc.Snaps) != 0 {
			return lostMetadata(s.root)
		}
	}
	if doc.Next >= maxID && err == nil && len(bytesTrimSpace(b)) > 0 {
		return nil
	}
	if doc.Next < maxID {
		doc.Next = maxID
	}
	doc.Version = metaVersion
	doc.Snaps = nil
	return s.saveMeta(&doc)
}

// openStoreShared is what a command uses: the plugin has already answered a
// Stat, so the opener has downgraded, and this shared lock keeps a successor
// from running Cleanup over a command that is still in the store.
func openStoreShared(root string) (*store, error) {
	boot, err := lockBoot(root, unix.LOCK_SH)
	if err != nil {
		return nil, err
	}
	s, err := openMeta(root)
	if err != nil {
		boot.Close()
		return nil, err
	}
	s.boot = boot
	return s, nil
}

func (s *store) Close() error {
	if s.boot != nil {
		err := s.boot.Close()
		s.boot = nil
		return err
	}
	return nil
}

func overlayOptions() []string {
	var opts []string
	if _, err := os.Stat("/sys/module/overlay/parameters/index"); err == nil {
		opts = append(opts, "index=off")
	}
	if inUserNS() {
		opts = append(opts, "userxattr")
	}
	return opts
}

// inUserNS reports whether this process is not the root of the initial user
// namespace. The daemon is not; the mount worker adds userxattr itself.
func inUserNS() bool {
	b, err := os.ReadFile("/proc/self/uid_map")
	if err != nil {
		return false
	}
	fields := strings.Fields(string(b))
	return len(fields) < 3 || fields[1] != "0"
}

func (s *store) withMeta(write bool, fn func(*metaDoc) error) error {
	f, err := os.OpenFile(filepath.Join(s.root, metaLockName), os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return fmt.Errorf("snapshot store: open metadata lock: %w", err)
	}
	defer f.Close()
	how := unix.LOCK_SH
	if write {
		how = unix.LOCK_EX
	}
	if err := unix.Flock(int(f.Fd()), how); err != nil {
		return fmt.Errorf("snapshot store: lock metadata: %w", err)
	}
	defer unix.Flock(int(f.Fd()), unix.LOCK_UN)
	doc, err := s.load()
	if err != nil {
		return err
	}
	if err := fn(doc); err != nil {
		return err
	}
	if write {
		return s.saveMeta(doc)
	}
	return nil
}

func (s *store) load() (*metaDoc, error) {
	path := filepath.Join(s.root, metaName)
	b, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) {
		if err := lostMetadata(s.root); err != nil {
			return nil, err
		}
		return &metaDoc{Version: metaVersion}, nil
	}
	if err != nil {
		return nil, fmt.Errorf("snapshot store: read %s: %w", path, err)
	}
	if len(bytesTrimSpace(b)) == 0 {
		if err := lostMetadata(s.root); err != nil {
			return nil, err
		}
		return &metaDoc{Version: metaVersion}, nil
	}
	var doc metaDoc
	if err := json.Unmarshal(b, &doc); err != nil {
		return nil, fmt.Errorf("snapshot store: %s is not this store's document (refusing to replace it, its directories would be reused): %w", path, err)
	}
	if doc.Version != metaVersion {
		return nil, fmt.Errorf("snapshot store: %s version %d, this store writes %d", path, doc.Version, metaVersion)
	}
	if len(doc.Snaps) == 0 {
		if err := lostMetadata(s.root); err != nil {
			return nil, err
		}
	}
	return &doc, nil
}

func bytesTrimSpace(b []byte) []byte {
	return []byte(strings.TrimSpace(string(b)))
}

// saveMeta replaces the document. writeAtomic fsyncs the file and the
// directory, so a kill leaves the previous document or this one.
func (s *store) saveMeta(doc *metaDoc) error {
	doc.Version = metaVersion
	b, err := json.Marshal(doc)
	if err != nil {
		return err
	}
	b = append(b, '\n')
	if err := writeAtomic(filepath.Join(s.root, metaName), b); err != nil {
		return fmt.Errorf("snapshot store: write metadata: %w", err)
	}
	return nil
}

func snapKind(s string) Kind {
	switch s {
	case "view":
		return KindView
	case "active":
		return KindActive
	case "committed":
		return KindCommitted
	default:
		return KindUnknown
	}
}

func kindName(k Kind) string {
	switch k {
	case KindView:
		return "view"
	case KindActive:
		return "active"
	case KindCommitted:
		return "committed"
	default:
		return "unknown"
	}
}

func (r *snapRec) info() Info {
	return Info{
		Name:    r.Name,
		Parent:  r.Parent,
		Kind:    snapKind(r.Kind),
		Created: time.Unix(0, r.Created).UTC(),
		Updated: time.Unix(0, r.Updated).UTC(),
	}
}

func (s *store) Stat(ctx context.Context, key string) (Info, error) {
	if err := ctx.Err(); err != nil {
		return Info{}, err
	}
	var info Info
	err := s.withMeta(false, func(doc *metaDoc) error {
		rec, ok := doc.byName()[key]
		if !ok {
			return errNotFound
		}
		info = rec.info()
		return nil
	})
	return info, err
}

func (s *store) Usage(ctx context.Context, key string) (Usage, error) {
	if err := ctx.Err(); err != nil {
		return Usage{}, err
	}
	var rec snapRec
	var found bool
	err := s.withMeta(false, func(doc *metaDoc) error {
		r, ok := doc.byName()[key]
		if !ok {
			return errNotFound
		}
		rec = *r
		found = true
		return nil
	})
	if err != nil || !found {
		return Usage{}, err
	}
	if snapKind(rec.Kind) == KindActive {
		usage, err := diskUsage(ctx, s.upper(rec.ID))
		if err != nil {
			return Usage{}, fmt.Errorf("snapshot %q upper %s: %w", key, s.upper(rec.ID), err)
		}
		return usage, nil
	}
	return Usage{Inodes: rec.Inodes, Size: rec.Size}, nil
}

func (s *store) Mounts(ctx context.Context, key string) ([]Mount, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	var mounts []Mount
	err := s.withMeta(false, func(doc *metaDoc) error {
		rec, ok := doc.byName()[key]
		if !ok {
			return errNotFound
		}
		var err error
		mounts, err = s.mounts(doc, rec)
		return err
	})
	return mounts, err
}

func (s *store) Prepare(ctx context.Context, key, parent string, _ ...Opt) ([]Mount, error) {
	return s.create(ctx, KindActive, key, parent)
}

func (s *store) View(ctx context.Context, key, parent string, _ ...Opt) ([]Mount, error) {
	return s.create(ctx, KindView, key, parent)
}

func (s *store) create(ctx context.Context, kind Kind, key, parent string) ([]Mount, error) {
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	if key == "" {
		return nil, errors.New("snapshot store: empty snapshot name")
	}
	var mounts []Mount
	var id string
	var placed bool
	err := s.withMeta(true, func(doc *metaDoc) error {
		names := doc.byName()
		if _, ok := names[key]; ok {
			return fmt.Errorf("snapshot %q: %w", key, errAlreadyExists)
		}
		if parent != "" {
			p, ok := names[parent]
			if !ok {
				return fmt.Errorf("parent %q: %w", parent, errNotFound)
			}
			if snapKind(p.Kind) != KindCommitted {
				return fmt.Errorf("parent %q is not committed: %w", parent, errFailedPrecondition)
			}
		}
		var err error
		id, err = s.allocID(doc)
		if err != nil {
			return err
		}
		// The marker is durable before the directory exists. A kill after
		// the directory rename and before saveMeta leaves a marked orphan
		// open/Cleanup may reclaim. An unmarked directory is not that kill.
		if err := markPreparing(s.root, id); err != nil {
			return err
		}
		if err := s.placeSnapshotDir(id, kind); err != nil {
			return err
		}
		placed = true
		if parent != "" {
			p := names[parent]
			if err := chownLike(s.upper(id), s.upper(p.ID)); err != nil {
				return err
			}
		}
		now := time.Now().UTC().UnixNano()
		doc.Snaps = append(doc.Snaps, snapRec{
			ID: id, Name: key, Parent: parent, Kind: kindName(kind), Created: now, Updated: now,
		})
		rec := &doc.Snaps[len(doc.Snaps)-1]
		mounts, err = s.mounts(doc, rec)
		return err
	})
	if err != nil && placed {
		// Discard only a directory the durable document does not name.
		// saveMeta can fail after writeAtomic's rename (the directory
		// fsync): the document already names this id, and deleting the
		// directory would leave a record whose mounts point nowhere. A
		// callback error, or a save that fails before the rename, leaves
		// the previous document, which does not name the id.
		named, nerr := s.idNamed(id)
		if nerr == nil && !named {
			_ = s.discardSnapshotDir(id)
			_ = clearPreparing(s.root, id)
		}
		return mounts, err
	}
	if cerr := clearPreparing(s.root, id); cerr != nil {
		logger.Warn("snapshot store: pre-publication marker left after a durable save", "id", id, "error", cerr)
	}
	return mounts, err
}

// idNamed reports whether the durable document names id. A read error is
// not "unnamed": the caller must not delete a directory it cannot prove
// is absent from the document.
func (s *store) idNamed(id string) (bool, error) {
	// Read the file directly. load refuses an empty version-1 document
	// beside snapshot directories, and that refusal must not be taken as
	// "this id might be named": an unpublished directory would then be kept.
	b, err := os.ReadFile(filepath.Join(s.root, metaName))
	if errors.Is(err, os.ErrNotExist) || (err == nil && len(bytesTrimSpace(b)) == 0) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	var doc metaDoc
	if err := json.Unmarshal(b, &doc); err != nil {
		return false, err
	}
	for _, rec := range doc.Snaps {
		if rec.ID == id {
			return true, nil
		}
	}
	return false, nil
}

func (s *store) Commit(ctx context.Context, name, key string, _ ...Opt) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	if name == "" || key == "" {
		return errors.New("snapshot store: empty snapshot name")
	}
	var id string
	err := s.withMeta(false, func(doc *metaDoc) error {
		rec, ok := doc.byName()[key]
		if !ok {
			return fmt.Errorf("snapshot %q: %w", key, errNotFound)
		}
		if snapKind(rec.Kind) != KindActive {
			return fmt.Errorf("snapshot %q is %s, not active: %w", key, rec.Kind, errFailedPrecondition)
		}
		id = rec.ID
		return nil
	})
	if err != nil {
		return err
	}
	usage, err := diskUsage(ctx, s.upper(id))
	if err != nil {
		return fmt.Errorf("snapshot store: usage of %q: %w", key, err)
	}
	return s.withMeta(true, func(doc *metaDoc) error {
		names := doc.byName()
		if _, ok := names[name]; ok {
			return fmt.Errorf("snapshot %q: %w", name, errAlreadyExists)
		}
		rec, ok := names[key]
		if !ok {
			return fmt.Errorf("snapshot %q: %w", key, errNotFound)
		}
		if snapKind(rec.Kind) != KindActive || rec.ID != id {
			return fmt.Errorf("snapshot %q changed while it was measured: %w", key, errFailedPrecondition)
		}
		rec.Name = name
		rec.Kind = kindName(KindCommitted)
		rec.Size = usage.Size
		rec.Inodes = usage.Inodes
		rec.Updated = time.Now().UTC().UnixNano()
		return nil
	})
}

func (s *store) Remove(ctx context.Context, key string) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	var id string
	err := s.withMeta(false, func(doc *metaDoc) error {
		rec, ok := doc.byName()[key]
		if !ok {
			return errNotFound
		}
		id = rec.ID
		return nil
	})
	if err != nil {
		return err
	}
	// The marker is durable before the document drops the name. A kill after
	// that rename and before the directory removal leaves a marked directory
	// Cleanup may reclaim, not an unmarked one it must keep.
	if err := markPreparing(s.root, id); err != nil {
		return err
	}
	err = s.withMeta(true, func(doc *metaDoc) error {
		names := doc.byName()
		rec, ok := names[key]
		if !ok {
			return errNotFound
		}
		for _, other := range doc.Snaps {
			if other.Parent == key {
				return fmt.Errorf("snapshot %q has child %q: %w", key, other.Name, errFailedPrecondition)
			}
		}
		id = rec.ID
		kept := doc.Snaps[:0]
		for _, other := range doc.Snaps {
			if other.Name != key {
				kept = append(kept, other)
			}
		}
		doc.Snaps = kept
		return nil
	})
	if err != nil {
		return err
	}
	// The document no longer names the directory. A failed removal leaves an
	// orphan; Cleanup removes it. The caller sees success, as containerd's
	// Remove did when the directory removal failed after the record was gone.
	if err := s.discardSnapshotDir(id); err != nil {
		logger.Warn("snapshot store: directory left for cleanup", "id", id, "error", err)
		return nil
	}
	if err := clearPreparing(s.root, id); err != nil {
		logger.Warn("snapshot store: pre-publication marker left after remove", "id", id, "error", err)
	}
	return nil
}

func (s *store) Walk(ctx context.Context, fn WalkFunc, filters ...string) error {
	if len(filters) != 0 {
		return fmt.Errorf("snapshot store: filters are not used by any caller (%v)", filters)
	}
	if err := ctx.Err(); err != nil {
		return err
	}
	var infos []Info
	err := s.withMeta(false, func(doc *metaDoc) error {
		infos = make([]Info, len(doc.Snaps))
		for i := range doc.Snaps {
			infos[i] = doc.Snaps[i].info()
		}
		return nil
	})
	if err != nil {
		return err
	}
	for _, info := range infos {
		if err := fn(ctx, info); err != nil {
			return err
		}
	}
	return nil
}

// Cleanup removes snapshot directories the document does not name only when
// they carry a pre-publication marker, plus placement temps. An unmarked
// directory the document does not name is left in place and reported.
func (s *store) Cleanup(ctx context.Context) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	class, err := classifySnapshotDirs(s.root)
	if err != nil {
		return err
	}
	doc, err := s.readDocForCleanup()
	if err != nil {
		return err
	}
	known := map[string]bool{}
	for _, rec := range doc.Snaps {
		known[rec.ID] = true
	}
	for _, id := range class.unmarked {
		if !known[id] {
			return unmarkedSnapshot(s.root, filepath.Join(s.root, metaName), id)
		}
	}
	var first error
	for _, id := range class.marked {
		if err := ctx.Err(); err != nil {
			return err
		}
		if known[id] {
			if err := clearPreparing(s.root, id); err != nil && first == nil {
				first = err
			}
			continue
		}
		if err := s.discardSnapshotDir(id); err != nil && first == nil {
			first = err
		}
		if err := clearPreparing(s.root, id); err != nil && first == nil {
			first = err
		}
	}
	for _, name := range class.temps {
		if err := s.discardSnapshotDir(name); err != nil && first == nil {
			first = err
		}
	}
	return first
}

func (s *store) readDocForCleanup() (*metaDoc, error) {
	b, err := os.ReadFile(filepath.Join(s.root, metaName))
	if errors.Is(err, os.ErrNotExist) || (err == nil && len(bytesTrimSpace(b)) == 0) {
		return &metaDoc{Version: metaVersion}, nil
	}
	if err != nil {
		return nil, err
	}
	var doc metaDoc
	if err := json.Unmarshal(b, &doc); err != nil {
		return nil, fmt.Errorf("snapshot store: %s is not this store's document (refusing to replace it, its directories would be reused): %w", filepath.Join(s.root, metaName), err)
	}
	return &doc, nil
}

func (s *store) upper(id string) string {
	return filepath.Join(s.root, "snapshots", id, "fs")
}

func (s *store) work(id string) string {
	return filepath.Join(s.root, "snapshots", id, "work")
}

func (s *store) mounts(doc *metaDoc, rec *snapRec) ([]Mount, error) {
	parents, err := s.parentPaths(doc, rec.Parent)
	if err != nil {
		return nil, err
	}
	kind := snapKind(rec.Kind)
	if len(parents) == 0 {
		flag := "rw"
		if kind == KindView {
			flag = "ro"
		}
		return []Mount{{
			Source:  s.upper(rec.ID),
			Type:    "bind",
			Options: []string{flag, "rbind"},
		}}, nil
	}
	if kind == KindActive {
		opts := []string{
			"workdir=" + s.work(rec.ID),
			"upperdir=" + s.upper(rec.ID),
			"lowerdir=" + strings.Join(parents, ":"),
		}
		opts = append(opts, s.options...)
		return []Mount{{Type: "overlay", Source: "overlay", Options: opts}}, nil
	}
	if len(parents) == 1 {
		return []Mount{{
			Source:  parents[0],
			Type:    "bind",
			Options: []string{"ro", "rbind"},
		}}, nil
	}
	opts := append([]string{"lowerdir=" + strings.Join(parents, ":")}, s.options...)
	return []Mount{{Type: "overlay", Source: "overlay", Options: opts}}, nil
}

func (s *store) parentPaths(doc *metaDoc, parent string) ([]string, error) {
	names := doc.byName()
	var paths []string
	seen := map[string]bool{}
	for parent != "" {
		if seen[parent] {
			return nil, fmt.Errorf("snapshot store: parent cycle at %q", parent)
		}
		seen[parent] = true
		rec, ok := names[parent]
		if !ok {
			return nil, fmt.Errorf("parent %q: %w", parent, errNotFound)
		}
		paths = append(paths, s.upper(rec.ID))
		parent = rec.Parent
	}
	return paths, nil
}

func (s *store) allocID(doc *metaDoc) (string, error) {
	max := doc.Next
	for _, rec := range doc.Snaps {
		if n, err := strconv.Atoi(rec.ID); err == nil && n > max {
			max = n
		}
	}
	entries, err := os.ReadDir(filepath.Join(s.root, "snapshots"))
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		return "", err
	}
	for _, e := range entries {
		if n, err := strconv.Atoi(e.Name()); err == nil && n > max {
			max = n
		}
	}
	id := strconv.Itoa(max + 1)
	doc.Next = max + 1
	return id, nil
}

// placeSnapshotDir creates snapshots/<id> as a temp directory and renames it
// into place. The rename is the point a kill leaves an orphan directory.
func (s *store) placeSnapshotDir(id string, kind Kind) error {
	parent := filepath.Join(s.root, "snapshots")
	td, err := os.MkdirTemp(parent, "new-")
	if err != nil {
		return fmt.Errorf("snapshot store: create snapshot directory: %w", err)
	}
	if err := os.Mkdir(filepath.Join(td, "fs"), 0755); err != nil {
		_ = s.discardSnapshotDir(filepath.Base(td))
		return err
	}
	if kind == KindActive {
		if err := os.Mkdir(filepath.Join(td, "work"), 0711); err != nil {
			_ = s.discardSnapshotDir(filepath.Base(td))
			return err
		}
	}
	dest := filepath.Join(parent, id)
	if err := os.Rename(td, dest); err != nil {
		_ = os.RemoveAll(td)
		return fmt.Errorf("snapshot store: place snapshot directory %s: %w", id, err)
	}
	dir, err := os.Open(parent)
	if err != nil {
		return err
	}
	defer dir.Close()
	return dir.Sync()
}

// discardSnapshotDir removes a snapshot directory, restoring owner access to
// the workdir OverlayFS leaves mode 000. A failure is the caller's to retry
// (Cleanup).
func (s *store) discardSnapshotDir(id string) error {
	dir := filepath.Join(s.root, "snapshots", id)
	work := filepath.Join(dir, "work", "work")
	var st unix.Stat_t
	if unix.Lstat(work, &st) == nil && st.Mode&0700 != 0700 {
		_ = unix.Chmod(work, 0700)
	}
	if err := os.RemoveAll(dir); err != nil {
		return fmt.Errorf("snapshot store: remove %s: %w", dir, err)
	}
	return nil
}

func chownLike(dst, src string) error {
	st, err := os.Stat(src)
	if err != nil {
		return fmt.Errorf("snapshot store: stat parent layer: %w", err)
	}
	sys, ok := st.Sys().(*syscall.Stat_t)
	if !ok {
		return nil
	}
	if err := os.Lchown(dst, int(sys.Uid), int(sys.Gid)); err != nil {
		return fmt.Errorf("snapshot store: chown layer: %w", err)
	}
	return nil
}

func diskUsage(ctx context.Context, root string) (Usage, error) {
	var size int64
	inodes := map[[2]uint64]struct{}{}
	err := filepath.Walk(root, func(path string, fi os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		if err := ctx.Err(); err != nil {
			return err
		}
		st, ok := fi.Sys().(*syscall.Stat_t)
		if !ok {
			return nil
		}
		key := [2]uint64{uint64(st.Dev), uint64(st.Ino)}
		if _, seen := inodes[key]; seen {
			return nil
		}
		inodes[key] = struct{}{}
		size += st.Blocks * 512
		return nil
	})
	if err != nil {
		return Usage{}, err
	}
	return Usage{Inodes: int64(len(inodes)), Size: size}, nil
}

// probeSnapshotter is the readiness Stat: the plugin answers notfound only
// after it has opened the store and downgraded its boot lock. A server that
// accepts and never answers (PLUGIN_SILENT) leaves this call blocked until
// ctx ends.
func probeSnapshotter(ctx context.Context, socket string) error {
	var d net.Dialer
	conn, err := d.DialContext(ctx, "unix", socket)
	if err != nil {
		return err
	}
	defer conn.Close()
	if deadline, ok := ctx.Deadline(); ok {
		_ = conn.SetDeadline(deadline)
	}
	if _, err := io.WriteString(conn, readinessProbe); err != nil {
		return err
	}
	line, err := bufio.NewReader(conn).ReadString('\n')
	if err != nil {
		return err
	}
	if line != readinessReply && line != "ok\n" {
		return fmt.Errorf("snapshot store: readiness reply %q", strings.TrimSpace(line))
	}
	return nil
}

// serveReadiness answers the readiness Stat until ctx ends. It does not
// serve snapshot operations; those open the store directly.
func serveReadiness(ctx context.Context, listener *net.UnixListener, sn Snapshotter) error {
	go func() { <-ctx.Done(); listener.Close() }()
	for {
		conn, err := listener.Accept()
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			return err
		}
		go answerReadiness(conn, sn)
	}
}

func answerReadiness(conn net.Conn, sn Snapshotter) {
	defer conn.Close()
	line, err := bufio.NewReader(conn).ReadString('\n')
	if err != nil || line != readinessProbe {
		return
	}
	_, err = sn.Stat(context.Background(), readinessKey)
	if err != nil && !isNotFound(err) {
		_, _ = io.WriteString(conn, "err\n")
		return
	}
	_, _ = io.WriteString(conn, readinessReply)
}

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
//	metadata.lock   flock taken by withLock for every inspect and reclaim
//	boot.lock       exclusive while this process opens the store, then shared
//	                until Close; a successor's exclusive open waits here
//	snapshots/<id>/fs
//	snapshots/<id>/work   active snapshots only
//
// The document is the transaction. txn is written before the directory
// exists or the name is dropped. recoverTxnLocked, under metadata.lock,
// deletes a directory only when txn names that id, and clears txn only
// after that delete succeeds. It sets next to at least txn.id before
// clearing txn. A directory the document does not account for is refused:
// nothing is rewritten and nothing is deleted.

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

type txnRec struct {
	Op     string `json:"op"`
	ID     string `json:"id"`
	Name   string `json:"name,omitempty"`
	Parent string `json:"parent,omitempty"`
	Kind   string `json:"kind,omitempty"`
}

type metaDoc struct {
	Version int       `json:"version"`
	Next    int       `json:"next"`
	Snaps   []snapRec `json:"snaps"`
	Txn     *txnRec   `json:"txn,omitempty"`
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

// openMeta loads the document under metadata.lock, rolls back one
// in-flight transaction, and initializes a missing document only when no
// snapshot directory is unexplained.
func openMeta(root string) (*store, error) {
	s := &store{root: root, options: overlayOptions()}
	err := s.withLock(func() error {
		doc, err := s.readDocLocked()
		if err != nil {
			return err
		}
		if err := s.refuseUnexplained(doc); err != nil {
			return err
		}
		if err := s.recoverTxnLocked(); err != nil {
			return err
		}
		path := filepath.Join(root, metaName)
		b, err := os.ReadFile(path)
		if errors.Is(err, os.ErrNotExist) || (err == nil && len(bytesTrimSpace(b)) == 0) {
			if err := os.MkdirAll(filepath.Join(root, "snapshots"), 0700); err != nil {
				return err
			}
			return s.saveMeta(&metaDoc{Version: metaVersion})
		}
		return err
	})
	if err != nil {
		return nil, err
	}
	return s, nil
}

// lostMetadata is the check serveOn and every dial share. It holds the
// metadata lock. A directory the document does not name, and that is not the
// single in-flight transaction, is refused. Nothing is rewritten or deleted.
func lostMetadata(root string) error {
	s := &store{root: root}
	return s.withLock(func() error {
		doc, err := s.readDocLocked()
		if err != nil {
			return err
		}
		return s.refuseUnexplained(doc)
	})
}

// version1NamesNothing reports whether b is a version-1 document with no
// snapshot records. Other bytes are not this shape: load refuses them.
// openStoreShared is what a command uses after the plugin has answered a
// Stat. The boot lock stays shared until Close so a successor waits.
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

func version1NamesNothing(b []byte) bool {
	var doc metaDoc
	if err := json.Unmarshal(b, &doc); err != nil {
		return false
	}
	return doc.Version == metaVersion && len(doc.Snaps) == 0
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
	return s.withLock(func() error {
		doc, err := s.readDocLocked()
		if err != nil {
			return err
		}
		if err := s.refuseUnexplained(doc); err != nil {
			return err
		}
		if err := s.recoverTxnLocked(); err != nil {
			return err
		}
		doc, err = s.load()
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
	})
}

func (s *store) load() (*metaDoc, error) {
	path := filepath.Join(s.root, metaName)
	b, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) {
		return &metaDoc{Version: metaVersion}, nil
	}
	if err != nil {
		return nil, fmt.Errorf("snapshot store: read %s: %w", path, err)
	}
	if len(bytesTrimSpace(b)) == 0 {
		return &metaDoc{Version: metaVersion}, nil
	}
	var doc metaDoc
	if err := json.Unmarshal(b, &doc); err != nil {
		return nil, fmt.Errorf("snapshot store: %s is not this store's document (refusing to replace it, its directories would be reused): %w", path, err)
	}
	if doc.Version != metaVersion {
		return nil, fmt.Errorf("snapshot store: %s version %d, this store writes %d", path, doc.Version, metaVersion)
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
	err := s.withLock(func() error {
		var err error
		mounts, err = s.finishCreateLocked(kind, key, parent)
		return err
	})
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
	return s.withLock(func() error { return s.finishRemoveLocked(key) })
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

// Cleanup retries a transaction whose directory delete failed, under the
// metadata lock. It does not delete a directory the document does not account for.
func (s *store) Cleanup(ctx context.Context) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	return s.withLock(func() error {
		doc, err := s.readDocLocked()
		if err != nil {
			return err
		}
		if err := s.refuseUnexplained(doc); err != nil {
			return err
		}
		return s.recoverTxnLocked()
	})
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

// placeSnapshotDir creates snapshots/<id> directly. A temp name would be an
// unmarked directory, and the transaction record already names this id.
func (s *store) placeSnapshotDir(id string, kind Kind) error {
	dest := filepath.Join(s.root, "snapshots", id)
	if err := os.MkdirAll(filepath.Join(dest, "fs"), 0755); err != nil {
		return fmt.Errorf("snapshot store: create snapshot directory %s: %w", id, err)
	}
	if kind == KindActive {
		if err := os.Mkdir(filepath.Join(dest, "work"), 0711); err != nil && !errors.Is(err, os.ErrExist) {
			return err
		}
	}
	return fsyncDir(filepath.Join(s.root, "snapshots"))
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

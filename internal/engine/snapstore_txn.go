package engine

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"time"

	"golang.org/x/sys/unix"
)

// withLock holds metadata.lock exclusive for the whole inspect-and-reclaim
// or inspect-and-publish sequence. Cleanup, open, Prepare and Remove all use
// it, so one cannot observe the other's half-finished directory.
func (s *store) withLock(fn func() error) error {
	if err := os.MkdirAll(s.root, 0700); err != nil {
		return err
	}
	f, err := os.OpenFile(filepath.Join(s.root, metaLockName), os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return fmt.Errorf("snapshot store: open metadata lock: %w", err)
	}
	defer f.Close()
	if err := unix.Flock(int(f.Fd()), unix.LOCK_EX); err != nil {
		return fmt.Errorf("snapshot store: lock metadata: %w", err)
	}
	defer unix.Flock(int(f.Fd()), unix.LOCK_UN)
	return fn()
}

// unexplainedDirs are snapshot directories the document does not account for.
// A txn id is accounted for. Anything else beside a missing or empty document
// is lost: the caller must not rewrite metadata and must not delete the directory.
func (s *store) unexplainedDirs(doc *metaDoc) ([]string, error) {
	entries, err := os.ReadDir(filepath.Join(s.root, "snapshots"))
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, fmt.Errorf("serve: inspect %s/snapshots: %w", s.root, err)
	}
	known := map[string]bool{}
	if doc != nil {
		for _, rec := range doc.Snaps {
			known[rec.ID] = true
		}
		if doc.Txn != nil && doc.Txn.ID != "" {
			known[doc.Txn.ID] = true
		}
	}
	var bad []string
	for _, entry := range entries {
		if !entry.IsDir() {
			continue // a file is not a snapshot directory
		}
		name := entry.Name()
		if _, err := strconv.Atoi(name); err != nil {
			bad = append(bad, name)
			continue
		}
		if !known[name] {
			bad = append(bad, name)
		}
	}
	return bad, nil
}

func (s *store) refuseUnexplained(doc *metaDoc) error {
	bad, err := s.unexplainedDirs(doc)
	if err != nil {
		return err
	}
	if len(bad) == 0 {
		return nil
	}
	return fmt.Errorf("serve: %s/snapshots/%s is not named by %s and is not the in-flight transaction; refusing to start, because deleting it can destroy a snapshot whose record was lost. Restore metadata.db, or move the snapshot directories away yourself", s.root, bad[0], filepath.Join(s.root, metaName))
}

// readDocLocked reads the document. A missing or blank file is an empty
// version-1 document. A foreign file is an error and must not be replaced.
func (s *store) readDocLocked() (*metaDoc, error) {
	path := filepath.Join(s.root, metaName)
	b, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) || (err == nil && len(bytesTrimSpace(b)) == 0) {
		return &metaDoc{Version: metaVersion}, nil
	}
	if err != nil {
		return nil, fmt.Errorf("snapshot store: read %s: %w", path, err)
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

// recoverTxnLocked finishes or rolls back the one transaction. It deletes a
// directory only when txn names that id, and it clears txn only after that
// delete succeeds or the directory is already gone. next is not lowered.
func (s *store) recoverTxnLocked() error {
	doc, err := s.readDocLocked()
	if err != nil {
		return err
	}
	if err := s.refuseUnexplained(doc); err != nil {
		return err
	}
	if doc.Txn == nil || doc.Txn.ID == "" {
		return nil
	}
	id := doc.Txn.ID
	// Defensive: a writer may have stored txn.id without raising next.
	// Persist the raised next before clearing txn, so a kill in between
	// cannot lose the id.
	if n, nerr := strconv.Atoi(id); nerr == nil && n > doc.Next {
		doc.Next = n
		if err := s.saveMeta(doc); err != nil {
			return err
		}
		doc, err = s.readDocLocked()
		if err != nil {
			return err
		}
		if doc.Txn == nil || doc.Txn.ID != id {
			return nil
		}
	}
	dir := filepath.Join(s.root, "snapshots", id)
	if _, err := os.Stat(dir); err == nil {
		if err := s.discardSnapshotDir(id); err != nil {
			return err // txn stays; the next locked recovery retries
		}
	} else if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	doc.Txn = nil
	if n, nerr := strconv.Atoi(id); nerr == nil && n > doc.Next {
		doc.Next = n
	}
	return s.saveMeta(doc)
}

// finishCreateLocked writes the transaction, creates the directory, then
// publishes the snap. A saveMeta error after the publish rename does not
// delete the directory.
func (s *store) finishCreateLocked(kind Kind, key, parent string) ([]Mount, error) {
	doc, err := s.readDocLocked()
	if err != nil {
		return nil, err
	}
	if err := s.refuseUnexplained(doc); err != nil {
		return nil, err
	}
	if err := s.recoverTxnLocked(); err != nil {
		return nil, err
	}
	doc, err = s.readDocLocked()
	if err != nil {
		return nil, err
	}
	if _, ok := doc.byName()[key]; ok {
		return nil, fmt.Errorf("snapshot %q: %w", key, errAlreadyExists)
	}
	if parent != "" {
		p, ok := doc.byName()[parent]
		if !ok {
			return nil, fmt.Errorf("parent %q: %w", parent, errNotFound)
		}
		if snapKind(p.Kind) != KindCommitted {
			return nil, fmt.Errorf("parent %q is not committed: %w", parent, errFailedPrecondition)
		}
	}
	id, err := s.allocID(doc)
	if err != nil {
		return nil, err
	}
	doc.Txn = &txnRec{Op: "create", ID: id, Name: key, Parent: parent, Kind: kindName(kind)}
	if err := s.saveMeta(doc); err != nil {
		return nil, err
	}
	if err := s.placeSnapshotDir(id, kind); err != nil {
		return nil, err // txn remains; recovery deletes the partial directory
	}
	if parent != "" {
		if err := chownLike(s.upper(id), s.upper(doc.byName()[parent].ID)); err != nil {
			return nil, err
		}
	}
	now := time.Now().UTC().UnixNano()
	doc.Snaps = append(doc.Snaps, snapRec{
		ID: id, Name: key, Parent: parent, Kind: kindName(kind), Created: now, Updated: now,
	})
	doc.Txn = nil
	mounts, err := s.mounts(doc, &doc.Snaps[len(doc.Snaps)-1])
	if err != nil {
		return nil, err
	}
	if err := s.saveMeta(doc); err != nil {
		named, nerr := s.idNamed(id)
		if nerr == nil && named {
			return mounts, err // published; do not delete the directory
		}
		return nil, err
	}
	return mounts, nil
}

func (s *store) finishRemoveLocked(key string) error {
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
	doc, err = s.readDocLocked()
	if err != nil {
		return err
	}
	rec, ok := doc.byName()[key]
	if !ok {
		return errNotFound
	}
	for _, other := range doc.Snaps {
		if other.Parent == key {
			return fmt.Errorf("snapshot %q has child %q: %w", key, other.Name, errFailedPrecondition)
		}
	}
	id := rec.ID
	kept := doc.Snaps[:0]
	for _, other := range doc.Snaps {
		if other.Name != key {
			kept = append(kept, other)
		}
	}
	doc.Snaps = kept
	doc.Txn = &txnRec{Op: "remove", ID: id}
	if err := s.saveMeta(doc); err != nil {
		return err
	}
	if err := s.discardSnapshotDir(id); err != nil {
		return err // txn remains; Cleanup retries the delete
	}
	doc.Txn = nil
	return s.saveMeta(doc)
}

func metadataLockBusy(root string) bool {
	f, err := os.OpenFile(filepath.Join(root, metaLockName), os.O_RDWR, 0600)
	if err != nil {
		return false
	}
	defer f.Close()
	err = unix.Flock(int(f.Fd()), unix.LOCK_EX|unix.LOCK_NB)
	if err != nil {
		return true
	}
	_ = unix.Flock(int(f.Fd()), unix.LOCK_UN)
	return false
}

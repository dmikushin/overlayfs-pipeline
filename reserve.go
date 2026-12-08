package main

// E, the engine's own budget (ENGINE-GOALS B4, B7), on the state
// filesystem: a directory of spare files preallocated with fallocate while
// space exists, and a preallocated counter of audit records the filesystem
// refused. worktree.py keeps the same layout (class Reserve) in the worktree
// layer store and in every caller's uppers. Not exclusive capacity: an
// outside writer can take the blocks a refill would have used.

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"

	"golang.org/x/sys/unix"
)

const (
	reserveSpares     = 4
	reserveSpareBytes = 64 << 10
	reserveCounter    = "audit-dropped"
)

func reserveDir(cfg *Config) string { return filepath.Join(cfg.State, ".reserve") }

// fillReserve creates or regrows the spares and the counter; a full
// filesystem leaves the pool short (that is when it is used, not refilled).
func fillReserve(cfg *Config) {
	dir := reserveDir(cfg)
	if os.MkdirAll(dir, 0700) != nil {
		return
	}
	type want struct {
		name string
		size int64
	}
	wants := []want{{reserveCounter, 4096}}
	for i := range reserveSpares {
		wants = append(wants, want{fmt.Sprintf("spare-%d", i), reserveSpareBytes})
	}
	for _, w := range wants {
		path := filepath.Join(dir, w.name)
		var st unix.Stat_t
		if unix.Lstat(path, &st) == nil && st.Blocks*512 >= w.size {
			continue
		}
		fd, err := unix.Open(path, unix.O_WRONLY|unix.O_CREAT|unix.O_CLOEXEC, 0600)
		if err != nil {
			continue
		}
		_ = unix.Fallocate(fd, 0, 0, w.size)
		unix.Close(fd)
	}
}

// writeReserved replaces PATH with DATA through a preallocated spare (no new
// inode, no new block), falling back to writeAtomic when no spare fits.
func writeReserved(cfg *Config, path string, data []byte) error {
	dir := reserveDir(cfg)
	entries, _ := os.ReadDir(dir)
	for _, e := range entries {
		if !strings.HasPrefix(e.Name(), "spare-") {
			continue
		}
		spare := filepath.Join(dir, e.Name())
		var st unix.Stat_t
		if unix.Lstat(spare, &st) != nil || st.Blocks*512 < int64(len(data)) {
			continue
		}
		tmp := fmt.Sprintf("%s.tmp-%d", path, os.Getpid())
		if os.Rename(spare, tmp) != nil {
			continue // taken meanwhile, or another filesystem
		}
		f, err := os.OpenFile(tmp, os.O_WRONLY, 0)
		if err == nil {
			if _, err = f.WriteAt(data, 0); err == nil {
				if err = f.Truncate(int64(len(data))); err == nil {
					err = f.Sync()
				}
			}
			f.Close()
		}
		if err == nil {
			err = os.Rename(tmp, path)
		}
		if err != nil {
			os.Remove(tmp)
			return fmt.Errorf("write %s from the reserve: %w", path, err)
		}
		fillReserve(cfg)
		return nil
	}
	return writeAtomic(path, data)
}

// auditDrops is the preallocated counter of refused audit records, shared
// by every process of the engine (flock; rewritten in place).
type auditDrops struct{ path string }

func (d auditDrops) update(change func(int) int) (int, error) {
	f, err := os.OpenFile(d.path, os.O_RDWR, 0)
	if err != nil {
		return 0, err
	}
	defer f.Close()
	if err := unix.Flock(int(f.Fd()), unix.LOCK_EX); err != nil {
		return 0, err
	}
	buf := make([]byte, 32)
	n, _ := f.ReadAt(buf, 0)
	field := strings.TrimSpace(string(bytes.Trim(buf[:n], "\x00")))
	if i := strings.IndexByte(field, '\n'); i >= 0 {
		field = field[:i]
	}
	old, _ := strconv.Atoi(strings.TrimSpace(field))
	now := change(old)
	if now != old {
		if _, err := f.WriteAt([]byte(fmt.Sprintf("%-31d\n", now)), 0); err != nil {
			return old, err
		}
	}
	return now, nil
}

func (d auditDrops) count() int {
	n, _ := d.update(func(n int) int { return n })
	return n
}

// auditFile is the audit log writer: a record the filesystem refuses is
// counted (never silent), and the next record that is written is preceded
// by one naming how many were lost.
type auditFile struct {
	mu    sync.Mutex
	file  *os.File
	drops auditDrops
}

func (a *auditFile) Write(p []byte) (int, error) {
	a.mu.Lock()
	defer a.mu.Unlock()
	lost := a.drops.count()
	if lost > 0 {
		note := fmt.Sprintf(`{"time":%q,"level":"WARN","msg":"audit records dropped","component":%q,"audit_dropped_before":%d,"pid":%d}`+"\n",
			time.Now().Format(time.RFC3339Nano), componentName, lost, os.Getpid())
		if _, err := a.file.Write([]byte(note)); err == nil {
			_, _ = a.drops.update(func(n int) int { return n - lost })
		}
	}
	n, err := a.file.Write(p)
	if err == nil && n < len(p) {
		err = io.ErrShortWrite
	}
	if err != nil {
		if _, cerr := a.drops.update(func(n int) int { return n + 1 }); cerr != nil {
			err = errors.Join(err, fmt.Errorf("count the dropped audit record: %w", cerr))
		}
	}
	return n, err
}

func (a *auditFile) Close() error { return a.file.Close() }

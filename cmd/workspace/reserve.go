package main

// E, the engine's own budget (ENGINE-GOALS B4, B7), on the state
// filesystem: a directory of spare files preallocated with fallocate while
// space exists, and a preallocated counter of audit records the filesystem
// refused. the retired worktree client keeps the same layout (class Reserve) in the worktree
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
		// Named as writeAtomic names its temporaries (".<base>-<digits>"):
		// one killed before the rename below is swept by recoveryPass
		// (sweepAtomicTemps), like writeAtomic's (R4).
		tmp := filepath.Join(filepath.Dir(path), fmt.Sprintf(".%s-%d", filepath.Base(path), os.Getpid()))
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
			killPoint("atomic-temp:" + filepath.Base(path))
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
	var st unix.Stat_t
	if err := unix.Fstat(int(f.Fd()), &st); err != nil {
		return 0, err
	}
	if st.Blocks*512 < 4096 {
		return 0, fmt.Errorf("audit drop counter %s has no allocated block (recreated on a full filesystem)", d.path)
	}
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

// count is the drops not yet reported; ok is false when the counter is
// missing (drops cannot be counted then). It only reads: the counter is
// opened O_RDONLY under a shared lock, so a read-only command (status) never
// takes write access to the filesystem (on a frozen one, the open for
// writing itself blocks in mnt_want_write).
func (d auditDrops) count() (int, bool) {
	f, err := os.Open(d.path)
	if err != nil {
		return 0, false
	}
	defer f.Close()
	var st unix.Stat_t
	if unix.Fstat(int(f.Fd()), &st) != nil || st.Blocks*512 < 4096 {
		return 0, false
	}
	if unix.Flock(int(f.Fd()), unix.LOCK_SH) != nil {
		return 0, false
	}
	buf := make([]byte, 32)
	n, _ := f.ReadAt(buf, 0)
	field := strings.TrimSpace(string(bytes.Trim(buf[:n], "\x00")))
	if i := strings.IndexByte(field, '\n'); i >= 0 {
		field = field[:i]
	}
	v, _ := strconv.Atoi(strings.TrimSpace(field))
	return v, true
}

// reserveState describes one pool (Go's in the state directory, or
// the retired worktree client's in a layer store or an uppers directory, same layout).
type reserveState struct {
	Dir       string   `json:"dir"`
	Spares    int      `json:"spares"`
	Want      int      `json:"want"`
	FreeBytes int64    `json:"free_bytes"`
	Missing   []string `json:"missing,omitempty"`
	Short     []string `json:"short,omitempty"`
	Counter   bool     `json:"counter"`
	OK        bool     `json:"ok"`
}

func readReserve(dir string) reserveState {
	st := reserveState{Dir: dir, Want: reserveSpares}
	check := func(name string, size int64) int64 {
		var s unix.Stat_t
		if unix.Lstat(filepath.Join(dir, name), &s) != nil {
			st.Missing = append(st.Missing, name)
			return -1
		}
		got := s.Blocks * 512
		if got < size {
			st.Short = append(st.Short, fmt.Sprintf("%s:%d/%d", name, got, size))
		}
		return got
	}
	for i := range reserveSpares {
		if got := check(fmt.Sprintf("spare-%d", i), reserveSpareBytes); got >= 0 {
			st.FreeBytes += got
			if got >= reserveSpareBytes {
				st.Spares++ // full ones only
			}
		}
	}
	st.Counter = check(reserveCounter, 4096) >= 0
	st.OK = len(st.Missing) == 0 && len(st.Short) == 0
	return st
}

func (r reserveState) String() string {
	text := fmt.Sprintf("reserve dir=%s spares=%d/%d free_bytes=%d ok=%t", r.Dir, r.Spares, r.Want, r.FreeBytes, r.OK)
	if len(r.Missing) > 0 {
		text += " missing=" + strings.Join(r.Missing, ",")
	}
	if len(r.Short) > 0 {
		text += " short=" + strings.Join(r.Short, ",")
	}
	return text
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
	// Whole records only: under the file's lock a refused or short write is
	// cut back to where it began, so no reader meets a broken line.
	if err := unix.Flock(int(a.file.Fd()), unix.LOCK_EX); err == nil {
		defer unix.Flock(int(a.file.Fd()), unix.LOCK_UN)
	}
	lost, _ := a.drops.count()
	if lost > 0 {
		note := fmt.Sprintf(`{"time":%q,"level":"WARN","msg":"audit records dropped","component":%q,"audit_dropped_before":%d,"pid":%d}`+"\n",
			time.Now().Format(time.RFC3339Nano), componentName, lost, os.Getpid())
		if _, err := a.file.Write([]byte(note)); err == nil {
			_, _ = a.drops.update(func(n int) int { return n - lost })
		}
	}
	var start int64 = -1
	if info, err := a.file.Stat(); err == nil {
		start = info.Size()
	}
	n, err := a.file.Write(p)
	if err == nil && n < len(p) {
		err = io.ErrShortWrite
	}
	if errors.Is(err, os.ErrClosed) {
		// A record logged after this process closed its audit log (its
		// exit path) is not one the filesystem refused: nothing to count,
		// and nothing is written into the state.
		return n, err
	}
	if err != nil {
		if start >= 0 {
			_ = a.file.Truncate(start)
		}
		if _, cerr := a.drops.update(func(n int) int { return n + 1 }); cerr != nil {
			err = errors.Join(err, fmt.Errorf("count the dropped audit record: %w", cerr))
		}
	}
	return n, err
}

func (a *auditFile) Close() error { return a.file.Close() }

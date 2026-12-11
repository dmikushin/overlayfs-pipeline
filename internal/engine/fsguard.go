package engine

import (
	"errors"
	"fmt"
	"os"
	"sync"
	"time"

	"golang.org/x/sys/unix"
)

// A filesystem call can hang (a stuck journal, a dead FUSE server) and no
// deadline interrupts it. boundedFS runs such a call on its own goroutine and
// waits at most timeout; the call is keyed by its operation, so concurrent
// callers of one operation share one in-flight call: however many requests
// arrive while it hangs, it holds one goroutine, and every caller after the
// deadline is refused at once naming the operation and how long it has hung.
type fsCall struct {
	done    chan struct{}
	started time.Time
	value   any
	err     error
}

var fsCalls = struct {
	sync.Mutex
	inFlight map[string]*fsCall
}{inFlight: map[string]*fsCall{}}

// errFSUnresponsive is wrapped by every refusal of boundedFS.
var errFSUnresponsive = errors.New("filesystem unresponsive")

func boundedFS[T any](op string, timeout time.Duration, fn func() (T, error)) (T, error) {
	fsCalls.Lock()
	c := fsCalls.inFlight[op]
	if c == nil {
		c = &fsCall{done: make(chan struct{}), started: time.Now()}
		fsCalls.inFlight[op] = c
		go func() {
			v, err := fn()
			fsCalls.Lock()
			c.value, c.err = v, err
			if fsCalls.inFlight[op] == c {
				delete(fsCalls.inFlight, op)
			}
			fsCalls.Unlock()
			close(c.done)
		}()
	}
	fsCalls.Unlock()
	var zero T
	select {
	case <-c.done:
		v, _ := c.value.(T)
		return v, c.err
	case <-time.After(time.Until(c.started.Add(timeout))):
		select {
		case <-c.done: // answered just at the bound: never reported
			v, _ := c.value.(T)
			return v, c.err
		default:
		}
		return zero, fmt.Errorf("%w: %s has not returned for %s (bound %s)",
			errFSUnresponsive, op, time.Since(c.started).Round(100*time.Millisecond), timeout)
	}
}

// fsTimeout bounds one filesystem call of the daemon and its commands.
func (c *Config) fsTimeout() time.Duration {
	return time.Duration(c.RequestTimeoutSeconds) * time.Second
}

func boundedStat(cfg *Config, path string) (os.FileInfo, error) {
	return boundedFS("stat "+path, cfg.fsTimeout(), func() (os.FileInfo, error) { return os.Stat(path) })
}

func boundedStatfs(cfg *Config, path string) (unix.Statfs_t, error) {
	return boundedFS("statfs "+path, cfg.fsTimeout(), func() (unix.Statfs_t, error) {
		var fs unix.Statfs_t
		err := unix.Statfs(path, &fs)
		return fs, err
	})
}

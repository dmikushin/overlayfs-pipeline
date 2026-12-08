package main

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
	return boundedFSUntil(op, timeout, time.Time{}, fn)
}

// fsCallHook, nil outside tests, runs on the call's goroutine before the
// call: a test blocks in it to stand for a hung filesystem under OP.
var fsCallHook func(op string)

// fsDeadlineFloor is how long a call is still waited for after the shared
// DEADLINE of boundedFSUntil has passed: a read that answers at once is not
// refused because earlier reads of the same command hung.
const fsDeadlineFloor = 100 * time.Millisecond

// boundedFSUntil is boundedFS whose wait also ends at DEADLINE (zero: none),
// but not before fsDeadlineFloor: the reads of one command (status) share one
// deadline, so a hung filesystem costs the command about one bound however
// many of its reads hang, not one bound per read.
func boundedFSUntil[T any](op string, timeout time.Duration, deadline time.Time, fn func() (T, error)) (T, error) {
	fsCalls.Lock()
	c := fsCalls.inFlight[op]
	if c == nil {
		c = &fsCall{done: make(chan struct{}), started: time.Now()}
		fsCalls.inFlight[op] = c
		hook := fsCallHook
		go func() {
			if hook != nil {
				hook(op)
			}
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
	wait := time.Until(c.started.Add(timeout))
	if !deadline.IsZero() {
		wait = min(wait, max(time.Until(deadline), fsDeadlineFloor))
	}
	var zero T
	select {
	case <-c.done:
		v, _ := c.value.(T)
		return v, c.err
	case <-time.After(wait):
		select {
		case <-c.done: // answered just at the bound
			v, _ := c.value.(T)
			return v, c.err
		default:
		}
		return zero, fmt.Errorf("%w: %s has not returned for %s (bound %s)",
			errFSUnresponsive, op, time.Since(c.started).Round(time.Second), timeout)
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

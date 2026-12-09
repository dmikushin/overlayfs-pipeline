package main

import (
	"bytes"
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// Exit codes. Build commands keep their own exit status.
const (
	exitFailure   = 1
	exitUsage     = 2
	exitTempfail  = 75 // EX_TEMPFAIL: paused, low space or lock timeout; retry later
	exitConfig    = 78 // EX_CONFIG: the service's configuration does not allow it; retrying does not help
	componentName = "build-snapshotter"
)

// usageError marks invalid invocations (exit 2).
type usageError struct{ error }

func (e usageError) Unwrap() error { return e.error }

// sessionCommand is exec.Command for a child in a session (and process
// group) of its own: a kill(0) by it or by anything it starts never reaches
// this process or the one that started it (TestSpawnsLeadSessions).
func sessionCommand(name string, args ...string) *exec.Cmd {
	cmd := exec.Command(name, args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	return cmd
}

// sessionCommandContext is exec.CommandContext in a session of its own.
func sessionCommandContext(ctx context.Context, name string, args ...string) *exec.Cmd {
	cmd := exec.CommandContext(ctx, name, args...)
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	return cmd
}

// refusal marks an admission refused for an operational reason (exit 75).
type refusal struct{ error }

func (e refusal) Unwrap() error { return e.error }

var logger = slog.New(slog.NewTextHandler(os.Stderr, nil)).With("component", componentName)

func newID() string {
	var nonce [16]byte
	if _, err := rand.Read(nonce[:]); err != nil {
		panic(fmt.Sprintf("crypto/rand failed: %v", err))
	}
	return hex.EncodeToString(nonce[:])
}

// setupLogging attaches the invocation identity to every record and, when the
// config names a log file, mirrors records there as JSON lines.
// invocationID identifies this process's invocation in the audit log.
var invocationID string

func setupLogging(cfg *Config, op string) io.Closer {
	invocation := newID()[:12]
	invocationID = invocation
	// One request id per client request: the daemon chooses it and passes
	// it down; every invocation the request starts (train, phases, nested
	// commands) records it next to its own invocation id. A command run
	// without the daemon is its own request.
	requestID = os.Getenv(requestEnv)
	topOfRequest := requestID != "" && os.Getenv(requestTopEnv) == ""
	if requestID == "" {
		requestID = invocation
	}
	// The daemon serves many requests: its records name each one
	// themselves (handle), not a request of its own.
	requestAttr := []any{"request", requestID}
	if op == "daemon" {
		requestAttr = nil
	}
	if topOfRequest {
		// The first process of a daemon request tells the client its id
		// and keeps the request's transcript; its descendants do neither.
		// The id line is written before the transcript exists, so a
		// request that prints nothing else leaves no transcript file.
		os.Setenv(requestTopEnv, "1")
		if os.Getenv(requestQuietEnv) == "" {
			fmt.Fprintf(clientStderr, "build-snapshotter: request %s (explain: build-snapshotter explain %s)\n", requestID, requestID)
		}
		if cfg != nil && cfg.LogFile != "" {
			requestTranscript = newTranscript(cfg, requestID)
		}
	}
	// The client's copy of the log never blocks the logging caller, which may
	// hold the maintenance lock or a project's state lock: lines are queued
	// and written by one goroutine; when the queue is full (a client that
	// does not read its stderr) lines are dropped and counted. The audit log
	// below receives every record at once.
	stderr := slog.NewTextHandler(clientStderr, nil)
	handler := slog.Handler(stderr)
	var closer io.Closer = io.NopCloser(nil)
	if cfg != nil && cfg.LogFile != "" {
		file, err := openRotating(cfg)
		if err != nil {
			slog.New(stderr).Warn("audit log unavailable; logging to stderr only", "component", componentName, "op", op, "path", cfg.LogFile, "error", err)
		} else {
			// Synchronous by design: every record reaches the audit log before
			// the caller goes on. A stalled audit filesystem therefore stalls
			// callers, lock holders included.
			// Command lines reach the audit log (and stderr) only redacted;
			// the full ones go to the service-only argv file (argv.go).
			sink := &argvSink{}
			if side, err := openRotatingPath(cfg, argvFile(cfg), argvFileMode); err == nil {
				sink.file = side
			} else {
				slog.New(stderr).Warn("argv file unavailable; full command lines are not kept", "component", componentName, "op", op, "error", err)
			}
			var hide *strings.Replacer
			if topOfRequest {
				hide = argRedactor(ownRequestArgv())
			}
			// Refused records are counted in E's counter (reserve.go).
			fillReserve(cfg)
			counted := &auditFile{file: file, drops: auditDrops{filepath.Join(reserveDir(cfg), reserveCounter)}}
			jsonl := slog.NewJSONHandler(counted, nil)
			audit := &redactingHandler{inner: jsonl, sink: sink, hide: hide}
			handler = &redactingHandler{inner: slog.NewMultiHandler(stderr, jsonl), sink: sink, hide: hide}
			auditLogger = slog.New(audit).With("component", componentName, "op", op).With(requestAttr...).With("invocation", invocation, "pid", os.Getpid())
			closer = counted
		}
	}
	logger = slog.New(handler).With("component", componentName, "op", op).With(requestAttr...).With("invocation", invocation, "pid", os.Getpid())
	if cfg != nil {
		// The client-facing writers bound their pending line by the config's
		// line_max_bytes (0: the default, 1 MiB).
		buildOutput.setLineMax(cfg.lineMaxBytes())
		clientStderr.setLineMax(cfg.lineMaxBytes())
	}
	return closer
}

// openRotating opens the audit log for appending. Rotation happens at open
// time under a lock, so the file is bounded by log_max_bytes plus the output
// of the invocations that opened it before it crossed the limit.
func openRotating(cfg *Config) (*os.File, error) {
	return openRotatingPath(cfg, cfg.LogFile, auditLogMode)
}

// openRotatingPath opens path for appending with the audit log's rotation
// (log_max_bytes, log_keep) and keeps it at mode.
func openRotatingPath(cfg *Config, path string, mode os.FileMode) (*os.File, error) {
	if err := os.MkdirAll(filepath.Dir(path), 0750); err != nil {
		return nil, err
	}
	lock, err := os.OpenFile(path+".lock", os.O_CREATE|os.O_RDWR, 0640)
	if err != nil {
		return nil, err
	}
	defer lock.Close()
	if err := unix.Flock(int(lock.Fd()), unix.LOCK_EX); err != nil {
		return nil, err
	}
	if info, err := os.Stat(path); err == nil && info.Size() >= cfg.LogMaxBytes {
		// The shift starts at the lowest free slot (none: the oldest kept
		// file is overwritten, as intended). A rotation killed after some
		// renames left that slot free, so the next process resumes it
		// instead of shifting the kept files again and losing one (R4).
		gap := cfg.LogKeep
		for i := 1; i < cfg.LogKeep; i++ {
			if _, err := os.Stat(fmt.Sprintf("%s.%d", path, i)); errors.Is(err, os.ErrNotExist) {
				gap = i
				break
			}
		}
		for i := gap - 1; i >= 1; i-- {
			_ = os.Rename(fmt.Sprintf("%s.%d", path, i), fmt.Sprintf("%s.%d", path, i+1))
		}
		// Here a rerun without the journal would shift the kept files again
		// and lose one more.
		killPoint("log-rotating")
		if err := os.Rename(path, path+".1"); err != nil {
			return nil, err
		}
		_ = os.Remove(fmt.Sprintf("%s.%d", path, cfg.LogKeep+1))
	}
	file, err := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, mode)
	if err != nil {
		return nil, err
	}
	// The audit log is the group's (the project's clients) to read:
	// explain and logs answer from it, and an operator reads it without
	// sudo. A log created by an older release (0600) is opened up here.
	if info, err := file.Stat(); err == nil && info.Mode().Perm() != mode {
		_ = file.Chmod(mode)
	}
	return file, nil
}

// flockWithin takes a flock, polling until the deadline. On timeout it names
// the processes holding the lock, read from /proc/locks.
func flockWithin(file *os.File, how int, timeout time.Duration, what string) error {
	deadline := time.Now().Add(timeout)
	for contended := false; ; {
		err := unix.Flock(int(file.Fd()), how|unix.LOCK_NB)
		if err == nil {
			return nil
		}
		if !errors.Is(err, unix.EWOULDBLOCK) {
			return fmt.Errorf("lock %s (%s): %w", what, file.Name(), err)
		}
		if !contended {
			// Test barrier: a test learns that this process waits for the
			// lock (BUILD_SNAPSHOTTER_TEST_PAUSE=contended-<what>:DIR).
			contended = true
			testMark("contended-" + what)
			testPause("contended-" + what)
		}
		if time.Now().After(deadline) {
			return refusal{fmt.Errorf("lock %s (%s) not acquired within %s; held by pids %s", what, file.Name(), timeout, lockHolders(file))}
		}
		time.Sleep(20 * time.Millisecond)
	}
}

func lockHolders(file *os.File) string {
	var st unix.Stat_t
	if unix.Fstat(int(file.Fd()), &st) != nil {
		return "unknown"
	}
	data, err := os.ReadFile("/proc/locks")
	if err != nil {
		return "unknown"
	}
	suffix := fmt.Sprintf(":%d", st.Ino)
	var pids []string
	for _, line := range strings.Split(string(data), "\n") {
		fields := strings.Fields(line)
		if len(fields) >= 6 && fields[1] == "FLOCK" && strings.HasSuffix(fields[5], suffix) {
			pids = append(pids, fields[4])
		}
	}
	if len(pids) == 0 {
		return "none-visible"
	}
	return strings.Join(pids, ",")
}

// maintenance is the backend-wide lock: sweep and remove hold it exclusively;
// builds hold it shared only around name resolution + Prepare and around
// Commit + publication, never during the build command.
// lockMaintenance takes the maintenance lock. flock has no writer
// preference: overlapping shared holders (builds around Prepare and Commit)
// can keep an exclusive waiter (a sweep) out indefinitely. So every taker
// first passes maintenance.gate, in the same mode, and leaves it once it
// holds the maintenance lock: a sweep holding the gate exclusively while it
// waits lets no new shared holder in, so it gets the lock as soon as the
// current holders are done.
func lockMaintenance(cfg *Config, how int) (*os.File, error) {
	gate, err := lockFile(cfg, "maintenance.gate", how, cfg.lockTimeout(), "maintenance gate")
	if err != nil {
		return nil, err
	}
	defer gate.Close()
	return lockFile(cfg, filepath.Base(cfg.maintLock()), how, cfg.lockTimeout(), "maintenance")
}

// lockFile takes a named lock in state/locks with a bounded wait.
func lockFile(cfg *Config, name string, how int, timeout time.Duration, what string) (*os.File, error) {
	if err := os.MkdirAll(cfg.lockDir(), 0700); err != nil {
		return nil, err
	}
	path := filepath.Join(cfg.lockDir(), name)
	file, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR|syscall.O_CLOEXEC, 0600)
	if err != nil {
		return nil, fmt.Errorf("open %s lock: %w", what, err)
	}
	if err := flockWithin(file, how, timeout, what); err != nil {
		file.Close()
		return nil, err
	}
	return file, nil
}

// Leases. A snapshot whose lease file is flocked (shared or exclusive) by a
// live process is never reclaimed. Managed transient records carry the
// lease of their owner: build-<id>, ckpt-<id>-{view,root}, arch-<id>-view,
// rest-<id>-root.
var managedName = regexp.MustCompile(`^(build|ckpt|arch|rest)-[0-9a-f]{32}`)

func leaseKey(name string) string {
	if prefix := managedName.FindString(name); prefix != "" {
		return prefix
	}
	return name
}

func leasePath(cfg *Config, name string) string {
	return filepath.Join(cfg.leaseDir(), leaseKey(name)+".lease")
}

// acquireLease locks the lease file and verifies that the locked inode is the
// one at the path, so a concurrent sweep unlinking a free lease cannot leave
// the holder protecting an orphaned inode. A sweep unlinks only free leases,
// so a mismatch means a sweep pruned the file between open and flock; the
// retry is bounded with exponential backoff.
func acquireLease(cfg *Config, name string, how int) (*os.File, error) {
	if err := os.MkdirAll(cfg.leaseDir(), 0700); err != nil {
		return nil, err
	}
	return lockVerified(leasePath(cfg, name), how, cfg.lockTimeout(), "lease "+name, leaseRaceHook)
}

// lockVerified locks the file at PATH (created if absent) and verifies that
// the locked inode is still the one at the path: a sweep unlinks only a free
// lock file, so a mismatch means it was pruned between open and flock, and
// the lock is taken again on the new file (bounded, exponential backoff).
// Used for every lock file a sweep may remove (leases, flat-*.lock).
func lockVerified(path string, how int, timeout time.Duration, what string, hook func(string)) (*os.File, error) {
	backoff := 10 * time.Millisecond
	for attempt := 1; ; attempt++ {
		file, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR|syscall.O_CLOEXEC, 0600)
		if err != nil {
			return nil, fmt.Errorf("open %s %s: %w", what, path, err)
		}
		if err := flockWithin(file, how, timeout, what); err != nil {
			file.Close()
			return nil, err
		}
		if hook != nil {
			hook(path)
		}
		var held, current unix.Stat_t
		if unix.Fstat(int(file.Fd()), &held) == nil && unix.Stat(path, &current) == nil && held.Ino == current.Ino {
			return file, nil
		}
		file.Close()
		if attempt == leaseAttempts {
			return nil, fmt.Errorf("%s %s was replaced %d times while being locked (concurrent sweep pruning it?); giving up", what, path, attempt)
		}
		time.Sleep(backoff)
		backoff *= 2
	}
}

const leaseAttempts = 6

// leaseRaceHook lets tests replace the lease file between flock and the
// inode check; nil in production.
var leaseRaceHook func(path string)

// probeLease reports whether a live process holds the lease; when it is free
// the returned file holds it exclusively until closed.
func probeLease(path string) (held bool, file *os.File, err error) {
	file, err = os.OpenFile(path, os.O_RDWR|syscall.O_CLOEXEC, 0)
	if errors.Is(err, os.ErrNotExist) {
		return false, nil, nil
	}
	if err != nil {
		return false, nil, err
	}
	if err := unix.Flock(int(file.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
		file.Close()
		if errors.Is(err, unix.EWOULDBLOCK) {
			return true, nil, nil
		}
		return false, nil, err
	}
	return false, file, nil
}

func atoiFile(path string) (int, bool, error) {
	data, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) {
		return 0, true, nil
	}
	if err != nil {
		return 0, false, err
	}
	value, err := strconv.Atoi(strings.TrimSpace(string(data)))
	return value, err == nil && value >= 0, nil
}

// writeAtomic replaces path with data via a synced temporary file in the
// same directory; the temporary is removed on every failure path.
func writeAtomic(path string, data []byte) error {
	file, err := os.CreateTemp(filepath.Dir(path), "."+filepath.Base(path)+"-")
	if err != nil {
		return err
	}
	defer os.Remove(file.Name())
	_, werr := file.Write(data)
	if werr == nil {
		werr = file.Sync()
	}
	if err := errors.Join(werr, file.Close()); err != nil {
		return err
	}
	killPoint("atomic-temp")
	killPoint("atomic-temp:" + filepath.Base(path))
	if err := os.Rename(file.Name(), path); err != nil {
		return err
	}
	dir, err := os.Open(filepath.Dir(path))
	if err != nil {
		return err
	}
	defer dir.Close()
	return dir.Sync()
}

// asyncWriter queues writes for a goroutine that writes them to out, so a
// writer never waits for out's reader. Overflow is dropped and counted. Lines
// that decide or explain an outcome (decisive) are also kept aside: when
// anything was dropped they are written again at the end, after the count,
// so the client always learns why. Adapter lines (overlay-land:) also go to
// the audit log. The incomplete last line is kept in partial, bounded by
// lineMax: a command that prints without newlines cannot grow it without
// limit; past the bound the writer flushes what it has as one line with a
// truncation marker and keeps going.
type asyncWriter struct {
	name     string
	out      io.Writer
	queue    chan []byte
	dropped  atomic.Int64
	done     chan struct{}
	once     sync.Once
	mu       sync.Mutex
	partial  []byte
	decisive [][]byte
	closed   bool // set by flush under mu: a later Write queues nothing
	// lineMax bounds partial (0: the default, 1 MiB); tests shrink it.
	lineMax int
	// transcribe: every complete line also goes to the request's transcript.
	transcribe bool
}

const keptLines = 64

// defaultLineMaxBytes is the default bound of one pending line in an
// asyncWriter (config line_max_bytes; 0 or absent: this).
const defaultLineMaxBytes = 1 << 20

// lineTruncationMarker ends a flushed over-long line; it names the byte count
// the line had reached when it was cut.
func lineTruncationMarker(n int) []byte {
	return []byte(fmt.Sprintf("[line truncated after %d bytes]\n", n))
}

func newAsyncWriter(name string, out io.Writer, depth int) *asyncWriter {
	if n, err := strconv.Atoi(testHook("QUEUE")); err == nil && n > 0 {
		depth = n // tests only: make overflow reachable
	}
	w := &asyncWriter{name: name, out: out, queue: make(chan []byte, depth), done: make(chan struct{}), lineMax: defaultLineMaxBytes}
	if n, err := strconv.Atoi(testHook("LINE_MAX")); err == nil && n > 0 {
		w.lineMax = n // tests only: make the bound reachable
	}
	go func() {
		for line := range w.queue {
			_, _ = w.out.Write(line)
		}
		close(w.done)
	}()
	return w
}

// setLineMax sets the pending-line bound (config line_max_bytes); called once
// at startup from setupLogging, under mu like every other write of it.
func (w *asyncWriter) setLineMax(n int) {
	w.mu.Lock()
	w.lineMax = n
	w.mu.Unlock()
}

func isDecisive(line []byte) bool {
	return bytes.HasPrefix(line, []byte("overlay-land:")) || bytes.Contains(line, []byte("level=ERROR")) || cutLine(line)
}

// emitLine handles one complete line (ending in '\n') out of partial.
func (w *asyncWriter) emitLine(line []byte) {
	if w.transcribe {
		requestTranscript.write(line)
	}
	if isDecisive(line) {
		w.decisive = append(w.decisive, line)
		if len(w.decisive) > keptLines {
			w.decisive = w.decisive[len(w.decisive)-keptLines:]
		}
		if bytes.HasPrefix(line, []byte("overlay-land:")) {
			auditLogger.Info("adapter", "line", string(bytes.TrimSpace(line)))
		}
	}
}

// cutLine reports whether line is a truncated one (it ends in the marker).
func cutLine(line []byte) bool {
	return bytes.Contains(line, []byte("[line truncated after"))
}

// queueOrDrop queues one segment for the writer goroutine, counting a drop
// when the queue is full (the caller holds mu, so a flush cannot close the
// queue here).
func (w *asyncWriter) queueOrDrop(seg []byte) {
	if w.closed {
		return
	}
	select {
	case w.queue <- seg:
	default:
		w.dropped.Add(1)
	}
}

// Write passes p through to the output in order, segment by segment. The
// incomplete last line is kept in partial for emitLine (transcript, decisive
// lines), never longer than lineMax: when a line reaches the bound and more
// of it follows, the writer emits what it has as one line ending in the
// truncation marker, writes the marker to the output right after the line's
// bytes, and starts a new line; the stream's bytes are all written, in order.
func (w *asyncWriter) Write(p []byte) (int, error) {
	w.mu.Lock()
	defer w.mu.Unlock()
	// Queued under mu: flush closes the queue under mu, so a write racing
	// the process's end (a daemon goroutine logging while it stops) cannot
	// send on the closed channel (gpt P2: that panic was seen at a stop).
	rest := p
	for len(rest) > 0 {
		if len(w.partial) >= w.lineMax && rest[0] != '\n' {
			// The pending line is at the bound and goes on: cut it.
			marker := lineTruncationMarker(len(w.partial))
			line := append(bytes.Clone(w.partial), marker...)
			w.partial = w.partial[:0]
			w.emitLine(line)
			w.queueOrDrop(marker)
			continue
		}
		room := w.lineMax - len(w.partial)
		if room <= 0 {
			room = len(rest) // only a '\n' follows a line at the bound
		}
		seg := rest[:min(len(rest), room)]
		end := len(seg)
		if i := bytes.IndexByte(seg, '\n'); i >= 0 {
			end = i + 1
		}
		seg, rest = seg[:end], rest[end:]
		// Grow partial by doubling, but never past lineMax while the line
		// fits in it: append's own growth would round the capacity up past
		// the bound the writer promises on the memory it holds.
		if need := len(w.partial) + len(seg); need > cap(w.partial) {
			c := max(2*cap(w.partial), need)
			if need <= w.lineMax {
				c = min(c, w.lineMax)
			}
			grown := make([]byte, len(w.partial), c)
			copy(grown, w.partial)
			w.partial = grown
		}
		w.partial = append(w.partial, seg...)
		if seg[len(seg)-1] == '\n' {
			w.emitLine(bytes.Clone(w.partial))
			w.partial = w.partial[:0]
		}
		w.queueOrDrop(bytes.Clone(seg))
	}
	return len(p), nil
}

// flush writes what is queued, then, if anything was dropped, the count and
// the decisive lines again; it waits for the reader and is called only when
// the process ends, holding no lock.
func (w *asyncWriter) flush() {
	w.once.Do(func() {
		w.mu.Lock()
		w.closed = true
		close(w.queue)
		w.mu.Unlock()
		<-w.done
		// A line cut at the bound is decisive: when its marker's queue slot
		// was dropped, the re-write below repeats it after the count.
		if n := w.dropped.Load(); n > 0 {
			auditLogger.Warn("client output dropped", "stream", w.name, "segments", n)
			fmt.Fprintf(w.out, "build-snapshotter: %d output segments of %s were not written to stderr because it was not read in time; the lines that explain the outcome follow again\n", n, w.name)
			w.mu.Lock()
			for _, line := range w.decisive {
				_, _ = w.out.Write(line)
			}
			w.mu.Unlock()
		}
	})
}

// auditLogger writes to the audit log only (set by setupLogging).
var auditLogger = slog.New(slog.DiscardHandler)

var clientStderr = transcribed(newAsyncWriter("the log", os.Stderr, 256))

// clientStdout holds everything a command prints for its client; it is
// written when the process ends, after every lock is released, so a client
// that does not read (or closed) its stdout can neither keep a lock nor
// change an outcome. The commands print little; nothing streams through it.
var clientStdout = &lockedBuffer{}

type lockedBuffer struct {
	mu  sync.Mutex
	buf bytes.Buffer
}

func (b *lockedBuffer) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.Write(p)
}

// flush writes the buffered output; errors (a closed stdout) are ignored.
func (b *lockedBuffer) flush() {
	b.mu.Lock()
	defer b.mu.Unlock()
	_, _ = os.Stdout.Write(b.buf.Bytes())
	b.buf.Reset()
}

// buildOutput carries the output of the train's phases (the project's
// verify build among them) to the client without ever blocking the train,
// which holds a ticket every later landing waits for. It drops and counts
// only beyond 65536 queued writes.
var buildOutput = transcribed(newAsyncWriter("build output", os.Stderr, 65536))

func transcribed(w *asyncWriter) *asyncWriter {
	w.transcribe = true
	return w
}

// flushClient writes what the client is owed; called when no lock is held.
// A client that never reads gets flushWait to start reading; then the
// process ends anyway (the audit log has every record), so it neither hangs
// forever nor ignores a SIGTERM.
func flushClient() {
	done := make(chan struct{})
	go func() {
		clientStdout.flush()
		buildOutput.flush()
		clientStderr.flush()
		close(done)
	}()
	select {
	case <-done:
	case <-time.After(flushWait):
		auditLogger.Warn("client did not read its output; exiting without it", "waited", flushWait)
	}
	requestTranscript.close()
}

const flushWait = 10 * time.Second

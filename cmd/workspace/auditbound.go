package main

// The audit log's own write must not stall the daemon on a hung log
// filesystem: a thread that enters the kernel for a blocked write stays
// there for the whole outage (measured for the fs-read helpers in
// slice-hygiene3), and the audit log used to be written by the logging
// goroutine's own thread, synchronously. So the append is done by a bounded
// helper process (`build-snapshotter audit-append ...`, the same bound as the
// fs-read groups: request_timeout_seconds), exactly like the read-only
// commands' reads (fsread.go): past the bound the helper's session is
// SIGKILLed, the record is dropped, and the preallocated drop counter of the
// engine's reserve E (reserve.go, the ENOSPC-proof counter of the breakdown
// slice) is incremented in place, so counting a drop never needs the hung
// filesystem. `status` shows the counter as audit_records_dropped.
//
// Records are queued and appended by one goroutine of this process, in order,
// so the non-hung case keeps its ordering (one helper in flight per state,
// runHelper's mark; each helper holds the file's flock while appending, as
// auditFile did). The record format is unchanged: the slog JSON handler
// formats the record here and the helper appends the bytes verbatim.

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"os"
	"path/filepath"
	"sync"
	"time"

	"golang.org/x/sys/unix"
)

// auditAppendRequest is the audit-append helper's stdin.
type auditAppendRequest struct {
	ConfigPath string          `json:"config_path"`
	Config     json.RawMessage `json:"config,omitempty"`
	Records    []string        `json:"records,omitempty"` // audit log lines
	Argv       []string        `json:"argv,omitempty"`    // argv file lines
}

// auditAppendReply is the helper's stdout.
type auditAppendReply struct {
	Error string `json:"error,omitempty"`
}

// auditAppendMain is the helper (`build-snapshotter audit-append`): one
// request on stdin, one reply on stdout. It appends the records to the
// rotating audit log under the file's lock (whole records only, as
// auditFile.Write did) and the argv lines to the service-only argv file.
func auditAppendMain() int {
	var req auditAppendRequest
	if err := json.NewDecoder(os.Stdin).Decode(&req); err != nil {
		fmt.Fprintln(os.Stderr, "audit-append: read the request on stdin:", err)
		return exitUsage
	}
	cfg := &Config{}
	if err := json.Unmarshal(req.Config, cfg); err != nil {
		fmt.Fprintln(os.Stderr, "audit-append: parse the config on stdin:", err)
		return exitUsage
	}
	cfg.path = req.ConfigPath
	logger = slog.New(slog.DiscardHandler)
	if fsWriteProbe("audit-append") {
		// Test hook (integration_test.py auditbound_dstate_selftest): open a
		// file for writing in the log's directory first, which on a frozen log
		// filesystem sleeps where SIGKILL does not reach (the helper would
		// hang on the log's own open for append anyway).
		if f, err := os.Create(filepath.Join(filepath.Dir(cfg.LogFile), ".fs-read-write-probe")); err == nil {
			f.Close()
		}
	}
	var reply auditAppendReply
	if len(req.Records) > 0 {
		file, err := openRotatingPath(cfg, cfg.LogFile, auditLogMode)
		if err != nil {
			reply.Error = fmt.Sprintf("open the audit log %s: %v", cfg.LogFile, err)
		} else {
			if err := unix.Flock(int(file.Fd()), unix.LOCK_EX); err == nil {
				for _, line := range req.Records {
					if _, werr := file.Write([]byte(line)); werr != nil && reply.Error == "" {
						reply.Error = fmt.Sprintf("append to %s: %v", cfg.LogFile, werr)
					}
				}
				_ = unix.Flock(int(file.Fd()), unix.LOCK_UN)
			} else {
				reply.Error = fmt.Sprintf("lock the audit log %s: %v", cfg.LogFile, err)
			}
			file.Close()
		}
	}
	if reply.Error == "" && len(req.Argv) > 0 {
		file, err := openRotatingPath(cfg, argvFile(cfg), argvFileMode)
		if err != nil {
			reply.Error = fmt.Sprintf("open the argv file %s: %v", argvFile(cfg), err)
		} else {
			for _, line := range req.Argv {
				if _, werr := file.Write([]byte(line)); werr != nil && reply.Error == "" {
					reply.Error = fmt.Sprintf("append to %s: %v", argvFile(cfg), werr)
				}
			}
			file.Close()
		}
	}
	data, _ := json.Marshal(reply)
	os.Stdout.Write(append(data, '\n'))
	if reply.Error != "" {
		return exitFailure
	}
	return 0
}

// auditAppendViaHelper sends one batch to the audit-append helper, waited for
// at most BOUND from its start; past it (or when a helper of the group is
// still stuck) the error wraps errFSUnresponsive.
func auditAppendViaHelper(cfg *Config, records, argvs []string, bound time.Duration) error {
	cfgJSON, err := json.Marshal(cfg)
	if err != nil {
		return fmt.Errorf("audit-append: encode the config: %w", err)
	}
	request, _ := json.Marshal(auditAppendRequest{ConfigPath: cfg.path, Config: cfgJSON, Records: records, Argv: argvs})
	op := fmt.Sprintf("audit-append (%s)", cfg.State)
	stdout, stderr, code, err := runHelper(op, fsReadName("audit-append", cfg.State), []string{"audit-append"}, request, bound)
	if err != nil {
		return err
	}
	var reply auditAppendReply
	if err := json.Unmarshal(stdout, &reply); err != nil {
		return fmt.Errorf("%s: the helper gave no reply (%v; exit %d): %s", op, err, code, bytes.TrimSpace(stderr))
	}
	if reply.Error != "" {
		return errors.New(reply.Error)
	}
	return nil
}

// auditItem is one queued write: a record line for the audit log, or a line
// for the argv file.
type auditItem struct {
	line []byte
	argv bool
}

// auditBounded is the audit log's sink. Write never blocks and never touches
// the log filesystem: it queues the record and one goroutine appends the
// queue, batch by batch, through bounded helpers, in order.
type auditBounded struct {
	cfg     *Config
	drops   auditDrops
	argvOut *os.File // tests only (TestRedactingHandler): argv lines go direct

	mu         sync.Mutex
	cond       *sync.Cond
	queue      []auditItem
	closed     bool
	generation int // queued batches seen
	drained    int // batches appended (or counted as dropped)
	wg         sync.WaitGroup
}

// auditSinkGlobal is the process's one audit sink (set by setupLogging); nil
// when the log file is disabled.
var auditSinkGlobal *auditBounded

// flushAudit blocks until every record queued so far has been appended (or
// counted as dropped), each helper call bounded by request_timeout_seconds.
// The daemon calls it before answering a refused request, so a refusal is in
// the audit log before the client sees its reply (a bounded wait; the
// non-hung case is one quick helper round-trip).
func flushAudit() {
	if sink := auditSinkGlobal; sink != nil {
		sink.flush()
	}
}

// flush waits until the queue is drained up to the current generation.
func (a *auditBounded) flush() {
	a.mu.Lock()
	gen := a.generation
	a.mu.Unlock()
	deadline := time.Now().Add(a.cfg.fsTimeout() + 2*time.Second)
	for {
		a.mu.Lock()
		done := a.drained >= gen
		a.mu.Unlock()
		if done || time.Now().After(deadline) {
			return
		}
		time.Sleep(5 * time.Millisecond)
	}
}

// newAuditSink returns the audit log's sink and starts its appending
// goroutine.
func newAuditSink(cfg *Config) *auditBounded {
	a := &auditBounded{cfg: cfg, drops: auditDrops{filepath.Join(reserveDir(cfg), reserveCounter)}}
	a.cond = sync.NewCond(&a.mu)
	a.wg.Add(1)
	go a.run()
	auditSinkGlobal = a
	return a
}

// Write queues one audit record; it returns at once, so a logging caller
// (lock holder included) is never held by the log filesystem.
func (a *auditBounded) Write(p []byte) (int, error) {
	a.enqueue(auditItem{line: bytes.Clone(p)})
	return len(p), nil
}

// enqueueArgv queues one full-command-line record for the argv file.
func (a *auditBounded) enqueueArgv(line []byte) {
	if a.argvOut != nil { // tests: direct, no helper (TestRedactingHandler)
		_, _ = a.argvOut.Write(line)
		return
	}
	a.enqueue(auditItem{line: bytes.Clone(line), argv: true})
}

// flushArgvForTest drains the queue synchronously (tests only).
func (a *auditBounded) flushArgvForTest() {
	if a.argvOut == nil {
		return
	}
	a.mu.Lock()
	batch := a.queue
	a.queue = nil
	a.mu.Unlock()
	for _, it := range batch {
		if it.argv {
			_, _ = a.argvOut.Write(it.line)
		}
	}
}

func (a *auditBounded) enqueue(it auditItem) {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.closed {
		return
	}
	a.queue = append(a.queue, it)
	a.generation++
	a.cond.Signal()
}

// run appends the queue in order, batch by batch, through the helper.
func (a *auditBounded) run() {
	defer a.wg.Done()
	for {
		a.mu.Lock()
		for len(a.queue) == 0 && !a.closed {
			a.cond.Wait()
		}
		if len(a.queue) == 0 {
			a.mu.Unlock()
			return
		}
		batch := a.queue
		a.queue = nil
		gen := a.generation
		a.mu.Unlock()
		var records, argvs []string
		for _, it := range batch {
			if it.argv {
				argvs = append(argvs, string(it.line))
			} else {
				records = append(records, string(it.line))
			}
		}
		a.appendOnce(records, argvs)
		a.mu.Lock()
		if gen > a.drained {
			a.drained = gen
		}
		a.mu.Unlock()
	}
}

// appendOnce appends one batch and reports "appended" or "dropped": a helper
// that does not answer within the bound has its record dropped and counted
// in E's preallocated counter; the next appended batch is preceded by one
// record naming how many were lost (the format auditFile wrote).
func (a *auditBounded) appendOnce(records, argvs []string) string {
	bound := a.cfg.fsTimeout()
	lost, _ := a.drops.count()
	lines := make([]string, 0, len(records)+1)
	if lost > 0 {
		lines = append(lines, dropNote(lost))
	}
	lines = append(lines, records...)
	err := a.appendBatch(lines, argvs)
	if err == nil {
		if lost > 0 {
			_, _ = a.drops.update(func(n int) int { return n - lost })
		}
		return "appended"
	}
	// The drop is counted without the hung filesystem: the counter is a
	// preallocated fixed-size file written in place (reserve.go).
	if n := len(records) + len(argvs); n > 0 {
		if _, cerr := a.drops.update(func(v int) int { return v + n }); cerr != nil {
			err = fmt.Errorf("%w (count the %d dropped audit records: %v)", err, n, cerr)
		}
	}
	// Reported on stderr directly, never through this sink (no recursion).
	slog.New(slog.NewTextHandler(os.Stderr, nil)).Warn("audit record dropped", "component", componentName,
		"op", a.cfg.path, "records", len(records), "argvs", len(argvs), "error", err.Error(), "bound", bound.String())
	return "dropped"
}

// appendBatch sends one batch to the audit log. The helper is the only
// writer: no thread of this process opens or writes the log filesystem.
func (a *auditBounded) appendBatch(records, argvs []string) error {
	return auditAppendViaHelper(a.cfg, records, argvs, a.cfg.fsTimeout())
}

// dropNote is the record a successful append writes first when the counter
// is non-zero (the format auditFile.Write used).
func dropNote(lost int) string {
	return fmt.Sprintf(`{"time":%q,"level":"WARN","msg":"audit records dropped","component":%q,"audit_dropped_before":%d,"pid":%d}`+"\n",
		time.Now().Format(time.RFC3339Nano), componentName, lost, os.Getpid())
}

// Close stops the queue and waits for the appending goroutine (each of its
// helper calls is bounded), so a process's last records reach the log; what
// it cannot send within one more bound is counted as dropped.
func (a *auditBounded) Close() error {
	a.mu.Lock()
	a.closed = true
	a.cond.Broadcast()
	a.mu.Unlock()
	done := make(chan struct{})
	go func() { a.wg.Wait(); close(done) }()
	select {
	case <-done:
	case <-time.After(a.cfg.fsTimeout() + 2*time.Second):
		a.mu.Lock()
		n := len(a.queue)
		a.queue = nil
		a.mu.Unlock()
		if n > 0 {
			_, _ = a.drops.update(func(v int) int { return v + n })
		}
	}
	return nil
}

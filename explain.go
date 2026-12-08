package main

// One request, one id (ENGINE-GOALS I2). The daemon gives every client
// request an id, passes it to the request's processes in $requestEnv, and
// every audit record they write carries it next to the writer's own
// invocation id, pid and (for a landing) the train ticket. The first process
// of the request prints the id to the client and keeps the request's
// transcript (everything it wrote to the client's stderr) in
// <log dir>/requests/<id>.log. `explain` and `logs ID` answer from these
// files only.

import (
	"bufio"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"sort"
	"strings"
	"sync"
	"time"
)

const (
	// requestEnv carries the daemon's request id to the request's processes.
	requestEnv = "BUILD_SNAPSHOTTER_REQUEST"
	// requestTopEnv marks the descendants of the request's first process.
	requestTopEnv = "BUILD_SNAPSHOTTER_REQUEST_NESTED"
	// requestQuietEnv: the client asked not to be told the id (controlRequest.Quiet).
	requestQuietEnv = "BUILD_SNAPSHOTTER_REQUEST_QUIET"
	// auditLogMode: the service writes, its group (the clients) reads.
	auditLogMode = 0640
)

// requestID is this process's request (its own invocation id when it was not
// started by the daemon).
var requestID string

var requestIDPattern = regexp.MustCompile(`^[0-9a-f]{12}$`)

// bareExit matches an error that only relays a child's exit status.
var bareExit = regexp.MustCompile(`^(build command: )?exit status [0-9]+$`)

// transcript is the request's copy of its client stderr, bounded by
// log_max_bytes (later lines are counted, not kept); the transcripts together
// are bounded by log_max_bytes * log_keep and by maxTranscripts files,
// oldest removed first.
type transcript struct {
	mu      sync.Mutex
	cfg     *Config
	path    string
	file    *os.File
	failed  bool
	written int64
	dropped int64
}

// requestTranscript is nil outside a daemon request's first process; its
// methods are no-ops on nil.
var requestTranscript *transcript

func requestsDir(cfg *Config) string { return filepath.Join(filepath.Dir(cfg.LogFile), "requests") }

func newTranscript(cfg *Config, id string) *transcript {
	return &transcript{cfg: cfg, path: filepath.Join(requestsDir(cfg), id+".log")}
}

func (t *transcript) write(line []byte) {
	if t == nil {
		return
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.file == nil && !t.failed {
		// Created at the first line: requests that print nothing (most
		// wtchain calls) leave no file.
		pruneTranscripts(t.cfg)
		f, err := createTranscript(t.path)
		if err != nil {
			t.failed = true
			auditLogger.Warn("request transcript unavailable", "path", t.path, "error", err)
			return
		}
		t.file = f
	}
	if t.file == nil {
		return
	}
	if t.written+int64(len(line)) > t.cfg.LogMaxBytes {
		t.dropped += int64(len(line))
		return
	}
	n, _ := t.file.Write(line)
	t.written += int64(n)
}

func createTranscript(path string) (*os.File, error) {
	if err := os.MkdirAll(filepath.Dir(path), 0750); err != nil {
		return nil, err
	}
	f, err := os.OpenFile(path, os.O_CREATE|os.O_APPEND|os.O_WRONLY, auditLogMode)
	if err != nil {
		return nil, err
	}
	_ = f.Chmod(auditLogMode)
	return f, nil
}

func (t *transcript) close() {
	if t == nil {
		return
	}
	t.mu.Lock()
	defer t.mu.Unlock()
	if t.file == nil {
		return
	}
	if t.dropped > 0 {
		fmt.Fprintf(t.file, "build-snapshotter: transcript ends here: %d later bytes not kept (log_max_bytes=%d)\n", t.dropped, t.cfg.LogMaxBytes)
	}
	t.file.Close()
	t.file = nil
	t.failed = true // nothing is written after close
}

// maxTranscripts bounds the number of kept transcripts (many small ones
// would otherwise stay within the byte bound by the hundred thousand).
const maxTranscripts = 4096

// pruneTranscripts removes the oldest transcripts while all of them together
// exceed log_max_bytes * log_keep or maxTranscripts-1 files (one is about to
// be created).
func pruneTranscripts(cfg *Config) {
	entries, err := os.ReadDir(requestsDir(cfg))
	if err != nil {
		return
	}
	type file struct {
		path string
		size int64
		mod  time.Time
	}
	var files []file
	var total int64
	for _, e := range entries {
		info, err := e.Info()
		if err != nil || !strings.HasSuffix(e.Name(), ".log") {
			continue
		}
		files = append(files, file{filepath.Join(requestsDir(cfg), e.Name()), info.Size(), info.ModTime()})
		total += info.Size()
	}
	sort.Slice(files, func(i, j int) bool { return files[i].mod.Before(files[j].mod) })
	limit := cfg.LogMaxBytes * int64(max(cfg.LogKeep, 1))
	count := len(files)
	for i := 0; (total > limit || count >= maxTranscripts) && i < len(files); i++ {
		if os.Remove(files[i].path) == nil {
			total -= files[i].size
			count--
		}
	}
}

// auditRecord is one JSON line of the audit log with its raw text.
type auditRecord struct {
	raw    string
	fields map[string]any
}

func (r auditRecord) str(key string) string {
	switch v := r.fields[key].(type) {
	case string:
		return v
	case float64:
		return fmt.Sprintf("%.0f", v)
	case nil:
		return ""
	default:
		return fmt.Sprint(v)
	}
}

// mentions reports whether any value of the record (argv elements included)
// contains s.
func (r auditRecord) mentions(s string) bool {
	for _, v := range r.fields {
		switch v := v.(type) {
		case string:
			if strings.Contains(v, s) {
				return true
			}
		case []any:
			for _, e := range v {
				if e, ok := e.(string); ok && strings.Contains(e, s) {
					return true
				}
			}
		}
	}
	return false
}

// readAudit calls fn for every record of the audit log, the oldest rotated
// file first.
func readAudit(cfg *Config, fn func(auditRecord)) error {
	if cfg.LogFile == "" {
		return errors.New("the config has no log_file")
	}
	var paths []string
	for i := cfg.LogKeep; i >= 1; i-- {
		paths = append(paths, fmt.Sprintf("%s.%d", cfg.LogFile, i))
	}
	paths = append(paths, cfg.LogFile)
	for _, path := range paths {
		file, err := os.Open(path)
		if errors.Is(err, os.ErrNotExist) {
			continue
		}
		if err != nil {
			return err
		}
		scanner := bufio.NewScanner(file)
		scanner.Buffer(make([]byte, 1<<20), 1<<20)
		for scanner.Scan() {
			var fields map[string]any
			if json.Unmarshal(scanner.Bytes(), &fields) == nil {
				fn(auditRecord{raw: scanner.Text(), fields: fields})
			}
		}
		err = scanner.Err()
		file.Close()
		if err != nil {
			return fmt.Errorf("read %s: %w", path, err)
		}
	}
	return nil
}

// requestSummary is what explain reports about one request.
type requestSummary struct {
	id, who, start, end, command, phase, outcome, cause string
	ticket, candidate, base, snapshot, verifyLog        string
	exit                                                string
	invocations                                         []string
	records                                             int
}

func summarize(id string, records []auditRecord) requestSummary {
	s := requestSummary{id: id, records: len(records)}
	var lastError, rejected, refusedWhy string
	published, finished := false, false
	for _, r := range records {
		msg := r.str("msg")
		if s.start == "" {
			s.start = r.str("time")
		}
		s.end = r.str("time")
		if inv := r.str("invocation"); inv != "" && r.str("op") != "daemon" && !slices.Contains(s.invocations, inv+"/"+r.str("op")) {
			s.invocations = append(s.invocations, inv+"/"+r.str("op"))
		}
		if uid := r.str("peer_uid"); uid != "" && s.who == "" {
			s.who = "uid " + uid + " pid " + r.str("peer_pid")
		}
		if argv, ok := r.fields["argv"].([]any); ok && s.command == "" {
			var words []string
			for _, a := range argv {
				words = append(words, fmt.Sprint(a))
			}
			s.command = strings.Join(words, " ")
		}
		for key, dst := range map[string]*string{"ticket": &s.ticket, "candidate": &s.candidate, "base": &s.base, "verify_log": &s.verifyLog} {
			if v := r.str(key); v != "" {
				*dst = v
			}
		}
		switch {
		case msg == "running landing adapter":
			s.phase = "admitted"
		case msg == "attempt":
			s.phase = "build (attempt " + r.str("n") + ")"
		case strings.HasPrefix(msg, "build cancelled"), strings.HasPrefix(msg, "base is no longer"), strings.HasPrefix(msg, "publication refused"):
			s.phase = "rebuild"
		case msg == "rejected":
			s.phase = "verify"
			rejected = "verify failed (" + r.str("error") + ")"
			if last := r.str("verify_last_line"); last != "" {
				rejected += ": " + last
			}
		case msg == "snapshot committed":
			s.phase = "publish"
			s.snapshot = r.str("snapshot")
		case msg == "published":
			s.phase = "published"
			if r.str("train") != "" {
				published = true
			}
			if v := r.str("snapshot"); v != "" {
				s.snapshot = v
			}
		case strings.HasPrefix(msg, "client request refused"):
			s.phase = "admission"
			refusedWhy = r.str("error")
			if refusedWhy == "" {
				refusedWhy = msg
			}
		case msg == "client request finished":
			finished = true
			s.exit = r.str("exit")
		}
		// The cause is the last error that says more than a relayed
		// exit status (every process of the request repeats that one).
		if r.str("level") == "ERROR" && r.str("op") != "daemon" && !bareExit.MatchString(msg) {
			lastError = msg
		}
	}
	switch {
	case refusedWhy != "":
		s.outcome, s.cause = "refused", refusedWhy
	case !finished:
		s.outcome = "unfinished (no terminal record: running, or its daemon stopped)"
		s.cause = lastError
	case published:
		s.outcome = "published"
	case rejected != "":
		s.outcome, s.cause = "rejected", rejected
	case s.exit == "0":
		s.outcome = "succeeded"
	case s.exit == fmt.Sprint(exitTempfail):
		s.outcome, s.cause = "refused for now", lastError
	default:
		s.outcome, s.cause = "failed", lastError
	}
	if s.exit != "" {
		s.outcome += " (exit " + s.exit + ")"
	}
	return s
}

// explain prints what happened to one request (by its id) or to every
// request that carried a commit.
func explain(cfg *Config, args []string) error {
	if len(args) != 1 || !(requestIDPattern.MatchString(args[0]) || oidPattern.MatchString(args[0])) {
		return usageError{errors.New("explain takes one request id (12 hex digits) or one full commit id")}
	}
	key := args[0]
	byID := map[string][]auditRecord{}
	var order, carried []string
	err := readAudit(cfg, func(r auditRecord) {
		id := r.str("request")
		if id == "" {
			return
		}
		if _, seen := byID[id]; !seen {
			order = append(order, id)
		}
		byID[id] = append(byID[id], r)
		if len(key) > 12 && r.mentions(key) && !slices.Contains(carried, id) {
			carried = append(carried, id)
		}
	})
	if err != nil {
		return fmt.Errorf("explain: %w", err)
	}
	out := clientStdout
	if len(key) == 12 {
		records := byID[key]
		if len(records) == 0 {
			return fmt.Errorf("explain: no audit record of request %s in %s (rotated files included)", key, cfg.LogFile)
		}
		s := summarize(key, records)
		line := func(k, v string) {
			if v != "" {
				fmt.Fprintf(out, "%-11s %s\n", k, v)
			}
		}
		line("request", s.id)
		line("who", s.who)
		line("when", s.start+" .. "+s.end)
		line("command", s.command)
		line("phase", s.phase)
		line("outcome", s.outcome)
		line("cause", s.cause)
		line("ticket", s.ticket)
		line("candidate", s.candidate)
		line("base", s.base)
		line("snapshot", s.snapshot)
		line("verify_log", s.verifyLog)
		line("processes", strings.Join(s.invocations, " "))
		line("log", fmt.Sprintf("build-snapshotter logs %s (%d audit records)", s.id, s.records))
		return nil
	}
	if len(carried) == 0 {
		return fmt.Errorf("explain: no request in %s (rotated files included) carried commit %s", cfg.LogFile, key)
	}
	const screen = 20
	if len(carried) > screen {
		fmt.Fprintf(out, "commit %s: %d requests, the last %d shown\n", key, len(carried), screen)
		carried = carried[len(carried)-screen:]
	} else {
		fmt.Fprintf(out, "commit %s: %d requests\n", key, len(carried))
	}
	for _, id := range carried {
		s := summarize(id, byID[id])
		fmt.Fprintf(out, "%s %s %s | %s | %s", id, s.start, s.who, s.command, s.outcome)
		if s.cause != "" {
			fmt.Fprintf(out, " | cause: %s", s.cause)
		}
		if s.ticket != "" {
			fmt.Fprintf(out, " | ticket %s", s.ticket)
		}
		if s.snapshot != "" {
			fmt.Fprintf(out, " | snapshot %s", s.snapshot)
		}
		fmt.Fprintln(out)
	}
	return nil
}

// logsOfRequest prints every audit record of one request, then its
// transcript (what its client was shown), uncapped.
func logsOfRequest(cfg *Config, id string) error {
	found := 0
	err := readAudit(cfg, func(r auditRecord) {
		if r.str("request") == id {
			found++
			fmt.Fprintln(clientStdout, r.raw)
		}
	})
	if err != nil {
		return fmt.Errorf("logs: %w", err)
	}
	path := filepath.Join(requestsDir(cfg), id+".log")
	file, terr := os.Open(path)
	if terr == nil {
		defer file.Close()
		fmt.Fprintf(clientStdout, "# transcript %s\n", path)
		_, terr = io.Copy(clientStdout, file)
	}
	if found == 0 && terr != nil {
		return fmt.Errorf("logs: no audit record of request %s in %s and no transcript (%v)", id, cfg.LogFile, terr)
	}
	return nil
}

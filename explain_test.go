package main

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func records(t *testing.T, lines ...string) []auditRecord {
	var out []auditRecord
	for _, l := range lines {
		var f map[string]any
		if err := json.Unmarshal([]byte(l), &f); err != nil {
			t.Fatal(err)
		}
		out = append(out, auditRecord{raw: l, fields: f})
	}
	return out
}

// A rejected landing: the cause is the verify's verdict and last line, not
// the relayed exit statuses every process of the request repeats.
func TestSummarizeRejected(t *testing.T) {
	s := summarize("abcdefabcdef", records(t,
		`{"time":"t1","msg":"client request started","op":"daemon","request":"abcdefabcdef","peer_uid":1000,"peer_pid":7,"argv":["land","-project","p"]}`,
		`{"time":"t2","msg":"attempt","op":"train","invocation":"i1","train":"p","ticket":3,"n":1,"base":"b"}`,
		`{"time":"t3","level":"WARN","msg":"rejected","op":"train","invocation":"i1","train":"p","ticket":3,"base":"b","candidate":"c","error":"exit status 1","verify_last_line":"cover: no"}`,
		`{"time":"t4","level":"ERROR","msg":"exit status 1","op":"land","invocation":"i2"}`,
		`{"time":"t5","msg":"client request finished","op":"daemon","request":"abcdefabcdef","exit":1}`))
	if s.outcome != "rejected (exit 1)" || s.cause != "verify failed (exit status 1): cover: no" || s.ticket != "p:3" ||
		s.candidate != "c" || s.who != "uid 1000 pid 7" || s.phase != "verify" {
		t.Fatalf("%+v", s)
	}
}

// A client that left: the cause says so (review E-5).
func TestSummarizeClientGone(t *testing.T) {
	s := summarize("abcdefabcdef", records(t,
		`{"time":"t1","msg":"client request started","op":"daemon","argv":["land","-project","p"]}`,
		`{"time":"t2","msg":"client hung up; terminating its command","event":"client_gone","op":"daemon"}`,
		`{"time":"t3","msg":"client request finished","op":"daemon","exit":1}`))
	if s.outcome != "cancelled: client gone (exit 1)" || !strings.Contains(s.cause, "client went away") {
		t.Fatalf("%+v", s)
	}
	s = summarize("abcdefabcdef", records(t,
		`{"time":"t1","msg":"build cancelled (base invalidated by the landing in front)","op":"train"}`,
		`{"time":"t2","msg":"client hung up; terminating its command","event":"client_gone","op":"daemon"}`))
	if s.outcome != "cancelled: client gone during rebuild" {
		t.Fatalf("%+v", s)
	}
}

// Command lines are redacted unless -full-argv; long arguments truncated (review E-2).
func TestCommandRedaction(t *testing.T) {
	argv := []string{"exec", "-project", "p", "--", "curl", "-H", "token=SECRET"}
	if got := command(argv, false); strings.Contains(got, "SECRET") || !strings.HasPrefix(got, "exec -project p (4 more arguments") {
		t.Fatal(got)
	}
	long := strings.Repeat("x", 300)
	if got := command([]string{"exec", long}, true); !strings.Contains(got, "...(100 more bytes)") || len(got) > 260 {
		t.Fatal(got)
	}
	r := records(t, `{"msg":"m","argv":["exec","--","SECRET"],"args":["--exec","SECRET"]}`)[0]
	if got := redactRecord(r, false); strings.Contains(got, "SECRET") {
		t.Fatal(got)
	}
}

// Long request arguments become <arg#N> anywhere in a shown line; -full-argv
// records cut each argument as explain does (re-review E-2).
func TestArgRedactor(t *testing.T) {
	r := argRedactor([]string{"land", "-project", "p", "VTOKEN=SECRETV", "short"})
	if got := r.Replace(`msg="x" args="[--land VTOKEN=SECRETV short]"`); strings.Contains(got, "SECRETV") || !strings.Contains(got, "<arg#3>") || !strings.Contains(got, "short") {
		t.Fatal(got)
	}
	long := strings.Repeat("y", 300)
	rec := records(t, `{"msg":"m","argv":["exec","`+long+`"]}`)[0]
	if got := redactRecord(rec, true); !strings.Contains(got, "...(100 more bytes)") || strings.Contains(got, long) {
		t.Fatal(got)
	}
}

func TestSummarizeUnfinished(t *testing.T) {
	s := summarize("abcdefabcdef", records(t, `{"time":"t1","msg":"client request started","op":"daemon"}`))
	if !strings.HasPrefix(s.outcome, "unfinished") {
		t.Fatalf("%+v", s)
	}
}

// Transcripts stay within the byte bound and the file-count bound.
func TestPruneTranscripts(t *testing.T) {
	dir := t.TempDir()
	cfg := &Config{LogFile: filepath.Join(dir, "audit.jsonl"), LogMaxBytes: 100, LogKeep: 2}
	if err := os.MkdirAll(requestsDir(cfg), 0750); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 5; i++ {
		os.WriteFile(filepath.Join(requestsDir(cfg), fmt.Sprintf("%012d.log", i)), make([]byte, 60), 0640)
	}
	pruneTranscripts(cfg)
	left, _ := os.ReadDir(requestsDir(cfg))
	if len(left) != 3 {
		t.Fatalf("byte bound 200: %d files of 60 bytes left, want 3", len(left))
	}
	cfg.LogMaxBytes = 1 << 30
	for i := 0; i < maxTranscripts+3; i++ {
		os.WriteFile(filepath.Join(requestsDir(cfg), fmt.Sprintf("x%011d.log", i)), nil, 0640)
	}
	pruneTranscripts(cfg)
	left, _ = os.ReadDir(requestsDir(cfg))
	if len(left) != maxTranscripts-1 {
		t.Fatalf("count bound: %d files left, want %d", len(left), maxTranscripts-1)
	}
}

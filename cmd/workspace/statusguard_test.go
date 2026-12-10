package main

import (
	"context"
	"encoding/json"
	"errors"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strings"
	"syscall"
	"testing"
	"time"
)

// TestMain also serves as the fs-read helper (fsRead execs this test binary):
// FSREAD_TEST_HANG=GROUP,... blocks those groups forever (a hung read),
// FSREAD_TEST_DELAY=DURATION delays every group (a slow but healthy read).
// fsReadTestHelper runs the test binary as an fs-read or read-only command
// helper when it was started as one (it never returns then); unit_test.go's
// TestMain calls it first.
func fsReadTestHelper() {
	if len(os.Args) > 1 && os.Args[1] == "audit-append" && os.Getenv(fsReadHelperEnv) == "1" {
		// The audit-append helper (auditbound.go): a hung audit filesystem.
		for _, g := range strings.Split(os.Getenv("FSREAD_TEST_HANG"), ",") {
			if g == "audit-append" {
				hangLikeD()
			}
		}
		os.Exit(auditAppendMain())
	}
	if len(os.Args) > 1 && os.Args[1] != "fs-read" && os.Args[1] != "audit-append" && os.Getenv(fsReadHelperEnv) == "1" {
		// A read-only command's helper (runCommandHelper).
		for _, g := range strings.Split(os.Getenv("FSREAD_TEST_HANG"), ",") {
			if g == "cmd-"+os.Args[1] {
				hangLikeD()
			}
		}
		err := dispatch(context.Background(), os.Args[1:])
		flushClient()
		if err != nil {
			os.Stderr.WriteString(err.Error() + "\n")
			os.Exit(exitCode(err))
		}
		os.Exit(0)
	}
	if len(os.Args) > 1 && os.Args[1] == "fs-read" && os.Getenv(fsReadHelperEnv) == "1" {
		var req fsReadRequest
		data, _ := os.ReadFile("/dev/stdin")
		_ = json.Unmarshal(data, &req)
		for _, g := range strings.Split(os.Getenv("FSREAD_TEST_HANG"), ",") {
			if g == req.Group {
				hangLikeD()
			}
		}
		if d, err := time.ParseDuration(os.Getenv("FSREAD_TEST_DELAY")); err == nil {
			time.Sleep(d)
		}
		if req.Group == "records" { // no plugin in these tests: no records
			os.Stdout.WriteString(`{"value":{"total":0,"kinds":{},"managed":0}}` + "\n")
			os.Exit(0)
		}
		os.Stdin = mustPipe(data)
		os.Exit(fsReadMain())
	}
}

// hangLikeD stands for a helper stuck in uninterruptible I/O: a process of
// another session (out of reach of the kill of the helper's session) keeps
// the helper's in-flight and abandonment marks (fds 3 and 4) for 3 s, as a
// stuck thread keeps them until its I/O returns; then it blocks forever.
func hangLikeD() {
	cmd := exec.Command("sleep", "3")
	cmd.ExtraFiles = []*os.File{os.NewFile(3, "mark"), os.NewFile(4, "abandon")}
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	_ = cmd.Start()
	select {}
}

func mustPipe(data []byte) *os.File {
	r, w, err := os.Pipe()
	if err != nil {
		panic(err)
	}
	w.Write(data)
	w.Close()
	return r
}

func statusFixture(t *testing.T) *Config {
	dir := t.TempDir()
	cfg := &Config{Root: filepath.Join(dir, "root"), State: filepath.Join(dir, "state"), View: filepath.Join(dir, "view"),
		LockTimeoutSeconds: 3, RequestTimeoutSeconds: 1, ReadonlyPluginTimeoutSeconds: 1, path: filepath.Join(dir, "config.json")}
	for _, d := range []string{cfg.Root, cfg.State, cfg.View} {
		if err := os.MkdirAll(d, 0700); err != nil {
			t.Fatal(err)
		}
	}
	return cfg
}

// runStatus runs status (JSON) and returns its facts and how long it took;
// it fails the test when status does not return within 5 s.
func runStatus(t *testing.T, cfg *Config) (map[string]any, time.Duration) {
	t.Helper()
	saved := clientStdout
	clientStdout = &lockedBuffer{}
	defer func() { clientStdout = saved }()
	done := make(chan error, 1)
	start := time.Now()
	go func() { done <- status(context.Background(), cfg, true) }()
	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("status: %v", err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("status did not answer within 5 s (bound 1 s)")
	}
	took := time.Since(start)
	clientStdout.mu.Lock()
	defer clientStdout.mu.Unlock()
	var facts map[string]any
	if err := json.Unmarshal(clientStdout.buf.Bytes(), &facts); err != nil {
		t.Fatalf("status output: %v: %s", err, clientStdout.buf.String())
	}
	return facts, took
}

// A hung read of the generation head (a FIFO without a writer: open never
// returns) does not hang status: it answers within the bound, head is null
// and errors.head names the fs-read group and the time waited.
func TestStatusHungHeadRead(t *testing.T) {
	cfg := statusFixture(t)
	head := filepath.Join(cfg.State, "head")
	if err := syscall.Mkfifo(head, 0600); err != nil {
		t.Fatal(err)
	}
	facts, took := runStatus(t, cfg)
	if took > 2*time.Second {
		t.Fatalf("status took %s with a bound of 1 s", took)
	}
	errs, _ := facts["errors"].(map[string]any)
	why, _ := errs["head"].(string)
	if facts["head"] != nil || !strings.HasPrefix(why, "filesystem unresponsive: fs-read state ("+cfg.State+") has not returned for 1") {
		t.Fatalf("head=%v errors.head=%q; want null and the fs-read refusal", facts["head"], why)
	}
	if facts["release"] == nil || facts["state_format_version"] == nil {
		t.Fatalf("release or state_format_version missing during the hang: %v", facts)
	}
	if facts["paused"] != nil {
		t.Fatalf("paused=%v during the hang; want null", facts["paused"])
	}
}

// A hung project load (its record a FIFO without a writer) does not hang the
// runtime gate: it refuses within the bound with the fsguard's message.
func TestRuntimeGateHungProjectLoad(t *testing.T) {
	dir := t.TempDir()
	cfg := &Config{State: filepath.Join(dir, "state"), Projects: filepath.Join(dir, "projects"), LockTimeoutSeconds: 3, RequestTimeoutSeconds: 1}
	for _, d := range []string{cfg.State, cfg.Projects} {
		if err := os.MkdirAll(d, 0700); err != nil {
			t.Fatal(err)
		}
	}
	record := filepath.Join(cfg.Projects, "hungload.json")
	if err := syscall.Mkfifo(record, 0600); err != nil {
		t.Fatal(err)
	}
	defer func() {
		if f, err := os.OpenFile(record, os.O_WRONLY|syscall.O_NONBLOCK, 0); err == nil {
			f.Close()
		}
	}()
	verdict := make(chan string, 1)
	go func() { verdict <- runtimeGate(context.Background(), context.Background(), cfg, "hungload") }()
	select {
	case v := <-verdict:
		if !strings.Contains(v, "filesystem unresponsive: load project hungload") {
			t.Fatalf("gate verdict %q lacks the fsguard message", v)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("the runtime gate did not answer within 5 s with the project load hung (bound 1 s)")
	}
}

// Every group of status's reads runs in an fs-read helper: with one group's
// helper hung, or all of them, status answers within about one bound, each
// field of a hung group is null with its reason in errors, and the fields of
// the other groups are present.
func TestStatusHungReadGroups(t *testing.T) {
	groups := map[string][]string{
		"state":     {"daemon_pid", "head", "paused", "admissions_counter", "last_sweep", "discarded_bytes", "space", "audit_records_dropped"},
		"dirs":      {"backend_dirs", "leases_held", "lease_files", "publication_queue_depth", "train_queue_depth"},
		"projects":  {"stale_registrations", "owner_passes", "reserves", "repos_without_fsync"},
		"breakdown": {"space_breakdown"},
		"quota":     {"quota"},
		"space":     {"fs_avail_bytes", "quota_checked", "admission_space"},
		"records":   {"records", "records_transient"},
	}
	all := []string{}
	for g := range groups {
		all = append(all, g)
	}
	cases := map[string][]string{"all": all}
	for g := range groups {
		cases[g] = []string{g}
	}
	for name, hung := range cases {
		t.Run(name, func(t *testing.T) {
			cfg := statusFixture(t)
			t.Setenv("FSREAD_TEST_HANG", strings.Join(hung, ","))
			facts, took := runStatus(t, cfg)
			limit := 1500 * time.Millisecond // the bound, 1 s, and slack
			if slices.Contains(hung, "records") {
				limit += time.Second // its bound adds the plugin deadline, 1 s
			}
			if took > limit {
				t.Fatalf("status took %s with %d groups hung at a 1 s bound", took, len(hung))
			}
			errs, _ := facts["errors"].(map[string]any)
			for _, g := range hung {
				for _, field := range groups[g] {
					why, _ := errs[field].(string)
					if v, present := facts[field]; !present || v != nil || !strings.Contains(why, "fs-read "+g+" (") {
						t.Errorf("field %s = %v (present %t), errors=%q; want null with the fs-read %s refusal", field, v, present, why, g)
					}
				}
			}
			if len(hung) == 1 {
				for g, fields := range groups {
					if g != hung[0] && facts[fields[0]] == nil && errs[fields[0]] != nil {
						t.Errorf("field %s of the answering group %s is unavailable: %v", fields[0], g, errs[fields[0]])
					}
				}
			}
		})
	}
}

// H4: reads that are slow but answer within their bound are never reported:
// every group takes 400 ms at a 1 s bound, and nothing is unavailable.
func TestStatusSlowReadsNoFalseAlarm(t *testing.T) {
	cfg := statusFixture(t)
	t.Setenv("FSREAD_TEST_DELAY", "400ms")
	facts, _ := runStatus(t, cfg)
	if errs, _ := facts["errors"].(map[string]any); len(errs) != 0 {
		t.Fatalf("slow but timely reads reported unavailable: %v", errs)
	}
}

// At most one helper per group is in flight. Healthy helpers of one group
// run one after another (the second waits, within its bound, and answers);
// once a helper is abandoned past its bound and still stuck, the next
// command's read of that group is refused at once, without a new helper.
func TestFSReadOneInFlight(t *testing.T) {
	cfg := statusFixture(t)
	t.Setenv("FSREAD_TEST_DELAY", "300ms")
	results := make(chan error, 2)
	for i := 0; i < 2; i++ {
		go func() {
			var q string
			results <- fsRead(cfg, cfg.path, "quota", time.Second, &q)
		}()
	}
	for i := 0; i < 2; i++ {
		if err := <-results; err != nil {
			t.Fatalf("concurrent healthy read %d: %v", i, err)
		}
	}
	t.Setenv("FSREAD_TEST_DELAY", "")
	t.Setenv("FSREAD_TEST_HANG", "quota")
	var q string
	if err := fsRead(cfg, cfg.path, "quota", 300*time.Millisecond, &q); !errors.Is(err, errFSUnresponsive) {
		t.Fatalf("hung read: %v", err)
	}
	start := time.Now()
	err := fsRead(cfg, cfg.path, "quota", time.Second, &q)
	if !errors.Is(err, errFSUnresponsive) || !strings.Contains(err.Error(), "abandoned past its bound") || time.Since(start) > 100*time.Millisecond {
		t.Fatalf("read after an abandoned helper: %v after %s", err, time.Since(start))
	}
}

// H2: the state format read of a command that must answer is bounded: a FIFO
// at format_version is refused (75) within the bound.
func TestStateFormatHungBounded(t *testing.T) {
	cfg := statusFixture(t)
	if err := syscall.Mkfifo(formatVersionPath(cfg), 0600); err != nil {
		t.Fatal(err)
	}
	done := make(chan error, 1)
	go func() { _, err := checkStateFormatBounded(cfg); done <- err }()
	select {
	case err := <-done:
		var refused refusal
		if !errors.As(err, &refused) || !errors.Is(err, errFSUnresponsive) && !strings.Contains(err.Error(), "filesystem unresponsive") {
			t.Fatalf("format read: %v; want a refusal naming the hang", err)
		}
	case <-time.After(5 * time.Second):
		t.Fatal("the format read did not return within 5 s (bound 1 s)")
	}
}

// The other read-only commands run whole in a helper: head answers through
// it, and with its helper hung it is refused (75) within the bound naming
// the command, and the next one is refused at once (one in flight).
func TestReadOnlyCommandHelper(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "config.json")
	if err := initPipeline([]string{"-config", path, "-root", filepath.Join(dir, "root"), "-socket", filepath.Join(dir, "run", "plugin.sock"),
		"-state", filepath.Join(dir, "state"), "-view", filepath.Join(dir, "view"), "-control", filepath.Join(dir, "run", "control.sock"),
		"-request-timeout", "1", "-user-quota", "off"}); err != nil {
		t.Fatal(err)
	}
	cfg, err := loadConfig(path)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(cfg.State, "head"), []byte("seed\n"), 0600); err != nil {
		t.Fatal(err)
	}
	saved := clientStdout
	clientStdout = &lockedBuffer{}
	defer func() { clientStdout = saved }()
	if err := runCommandHelper(cfg, "head", []string{"-config", cfg.path}); err != nil {
		t.Fatalf("head through its helper: %v", err)
	}
	if out := clientStdout.buf.String(); out != "seed\n" {
		t.Fatalf("head printed %q", out)
	}
	t.Setenv("FSREAD_TEST_HANG", "cmd-head")
	start := time.Now()
	err = runCommandHelper(cfg, "head", []string{"-config", cfg.path})
	var refused refusal
	if !errors.As(err, &refused) || !strings.Contains(err.Error(), "filesystem unresponsive: head (") || time.Since(start) > 2*time.Second {
		t.Fatalf("hung head: %v after %s", err, time.Since(start))
	}
	start = time.Now()
	if err := runCommandHelper(cfg, "head", nil); err == nil || !strings.Contains(err.Error(), "abandoned past its bound") || time.Since(start) > 100*time.Millisecond {
		t.Fatalf("head after an abandoned helper: %v after %s", err, time.Since(start))
	}
}

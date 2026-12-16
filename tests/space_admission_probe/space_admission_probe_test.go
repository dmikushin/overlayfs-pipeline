package engine

// SPACELOOP2 probe: records Go's own admissionKind and spaceLedger.admit
// behaviour on low-quota fixtures with a fake measure and fake reclaim steps.
//
// The file is copied into a scratch copy of internal/engine by
// tests/record_space_admission.py (never into the repository's internal/),
// exactly as tests/w9g_probe does. It drives the ledger through its own hooks:
// a filesystem view whose Quota fields describe a low user quota, a mutable
// free value changed by the fake steps, and the real admit/episode/reclaim
// code. The JSON it writes is the golden the C++ SpaceAdmission test compares
// against.

import (
	"context"
	"encoding/json"
	"errors"
	"log/slog"
	"os"
	"strconv"
	"sync"
	"testing"
	"time"
)

type sp2FS struct {
	Dev        uint64   `json:"dev"`
	Paths      []string `json:"paths"`
	Size       uint64   `json:"size"`
	Free       uint64   `json:"free"`
	Inodes     uint64   `json:"inodes"`
	FreeInodes uint64   `json:"free_inodes"`
	Quota      bool     `json:"quota"`
	QuotaLimit uint64   `json:"quota_limit"`
	QuotaUsed  uint64   `json:"quota_used"`
	Error      string   `json:"error"`
}

type sp2Sample struct {
	FS           []sp2FS `json:"filesystems"`
	MemHeadroom  uint64  `json:"mem_headroom"`
	MemSource    string  `json:"mem_source"`
	MemSize      uint64  `json:"mem_size"`
	PsiMem       float64 `json:"psi_mem"`
	FuseMounts   int     `json:"fuse_mounts"`
	FuseMountMax int     `json:"fuse_mount_max"`
}

type sp2Step struct {
	Name      string `json:"name"`
	FreeDelta int64  `json:"free_delta"`
	Error     string `json:"error,omitempty"`
}

type sp2Fixture struct {
	Sample         sp2Sample `json:"sample"`
	DefaultReserve uint64    `json:"default_reserve"`
	FolderCap      *uint64   `json:"folder_cap"`
	Warm           uint64    `json:"warm"`
	Ceiling        *uint64   `json:"ceiling"`
	CeilingReason  string    `json:"ceiling_reason"`
	Consumers      string    `json:"consumers"`
	Steps          []sp2Step `json:"steps"`
}

type sp2Action struct {
	Op      string `json:"op"`
	Kind    string `json:"kind"`
	Project string `json:"project"`
	Key     string `json:"key"`
	Job     int    `json:"job"`
	OK      bool   `json:"ok"`
}

type sp2Result struct {
	Op       string   `json:"op"`
	Admitted bool     `json:"admitted"`
	Error    string   `json:"error"`
	Reserve  uint64   `json:"reserve"`
	Basis    string   `json:"basis"`
	StepsRun []string `json:"steps_run"`
	Live     int      `json:"live"`
	Queue    int      `json:"queue"`
}

type sp2Scenario struct {
	Name    string      `json:"name"`
	Fixture sp2Fixture  `json:"fixture"`
	Actions []sp2Action `json:"actions"`
	Results []sp2Result `json:"results"`
}

type sp2KindRow struct {
	Argv []string `json:"argv"`
	Kind string   `json:"kind"`
}

type sp2LogAttr struct {
	Key   string `json:"key"`
	Value string `json:"value"`
}

type sp2LogRecord struct {
	Level   string       `json:"level"`
	Message string       `json:"message"`
	Attrs   []sp2LogAttr `json:"attrs"`
}

type sp2EpisodeResult struct {
	StepsRun          []string       `json:"steps_run"`
	Logs              []sp2LogRecord `json:"logs"`
	Episodes          uint64         `json:"episodes"`
	EpisodeStarts     uint64         `json:"episode_starts"`
	ExhaustedSeq      uint64         `json:"exhausted_seq"`
	Running           bool           `json:"running"`
	Healthy           bool           `json:"healthy"`
	SampleFree        uint64         `json:"sample_free"`
	SampleMemHeadroom uint64         `json:"sample_mem_headroom"`
	SamplePsiMem      string         `json:"sample_psi_mem"`
}

type sp2EpisodeRow struct {
	Name    string           `json:"name"`
	Fixture sp2Fixture       `json:"fixture"`
	Cancel  bool             `json:"cancel"`
	Result  sp2EpisodeResult `json:"result"`
}

type sp2GarbageConfig struct {
	Socket                       string   `json:"socket"`
	Root                         string   `json:"root"`
	State                        string   `json:"state"`
	Projects                     string   `json:"projects"`
	Protect                      []string `json:"protect"`
	ReadonlyPluginTimeoutSeconds int      `json:"readonly_plugin_timeout_seconds"`
	SweepTimeoutSeconds          int      `json:"sweep_timeout_seconds"`
	LockTimeoutSeconds           int      `json:"lock_timeout_seconds"`
}

type sp2GarbageRow struct {
	Name   string            `json:"name"`
	Config sp2GarbageConfig  `json:"config"`
	Steps  []string          `json:"steps"`
	Error  string            `json:"error"`
}

type sp2CaptureHandler struct {
	mu      sync.Mutex
	records []sp2LogRecord
}

func (h *sp2CaptureHandler) Enabled(context.Context, slog.Level) bool { return true }

func (h *sp2CaptureHandler) Handle(_ context.Context, r slog.Record) error {
	record := sp2LogRecord{Level: r.Level.String(), Message: r.Message, Attrs: []sp2LogAttr{}}
	r.Attrs(func(a slog.Attr) bool {
		record.Attrs = append(record.Attrs, sp2LogAttr{Key: a.Key, Value: sp2SlogValue(a.Value)})
		return true
	})
	h.mu.Lock()
	h.records = append(h.records, record)
	h.mu.Unlock()
	return nil
}

func (h *sp2CaptureHandler) WithAttrs([]slog.Attr) slog.Handler { return h }
func (h *sp2CaptureHandler) WithGroup(string) slog.Handler      { return h }

func (h *sp2CaptureHandler) snapshot() []sp2LogRecord {
	h.mu.Lock()
	defer h.mu.Unlock()
	out := make([]sp2LogRecord, len(h.records))
	copy(out, h.records)
	return out
}

func sp2SlogValue(value slog.Value) string {
	switch value.Kind() {
	case slog.KindString:
		return value.String()
	case slog.KindInt64:
		return strconv.FormatInt(value.Int64(), 10)
	case slog.KindUint64:
		return strconv.FormatUint(value.Uint64(), 10)
	case slog.KindBool:
		return strconv.FormatBool(value.Bool())
	case slog.KindFloat64:
		return strconv.FormatFloat(value.Float64(), 'g', -1, 64)
	default:
		return value.String()
	}
}

type sp2BackoffResult struct {
	Admitted              int            `json:"admitted"`
	Refused               int            `json:"refused"`
	Refusal               string         `json:"refusal"`
	StepsRun              []string       `json:"steps_run"`
	Logs                  []sp2LogRecord `json:"logs"`
	Episodes              uint64         `json:"episodes"`
	EpisodeStarts         uint64         `json:"episode_starts"`
	ExhaustedSeq          uint64         `json:"exhausted_seq"`
	Throttled             bool           `json:"throttled"`
	AdmittedAt            int            `json:"admitted_at"`
	Live                  int            `json:"live"`
	Queue                 int            `json:"queue"`
	Healthy               bool           `json:"healthy"`
	SampleFree            uint64         `json:"sample_free"`
	EpisodesAfterIdleTick int            `json:"episodes_after_idle_tick"`
}

type sp2BackoffRow struct {
	Name    string           `json:"name"`
	Mode    string           `json:"mode"`
	Fixture sp2Fixture       `json:"fixture"`
	Result  sp2BackoffResult `json:"result"`
}

type sp2Golden struct {
	Kind      []sp2KindRow    `json:"kind"`
	Scenarios []sp2Scenario   `json:"scenarios"`
	Episodes  []sp2EpisodeRow `json:"episodes"`
	Garbage   []sp2GarbageRow `json:"garbage"`
	Triggers  []sp2EpisodeRow `json:"triggers"`
	Releases  []sp2Scenario   `json:"releases"`
	Backoff   []sp2BackoffRow `json:"backoff"`
}

type sp2State struct {
	mu       sync.Mutex
	free     uint64
	order    []string
	measures int
}

func (s *sp2State) add(delta int64) {
	s.mu.Lock()
	s.free = uint64(int64(s.free) + delta)
	s.mu.Unlock()
}

func (s *sp2State) record(name string, delta int64) {
	s.mu.Lock()
	s.free = uint64(int64(s.free) + delta)
	s.order = append(s.order, name)
	s.mu.Unlock()
}

func (s *sp2State) steps(since int) []string {
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make([]string, 0, len(s.order)-since)
	out = append(out, s.order[since:]...)
	return out
}

func (s *sp2State) orderLen() int {
	s.mu.Lock()
	defer s.mu.Unlock()
	return len(s.order)
}

func (s *sp2State) measureCount() int {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.measures
}

func (s *sp2State) setFree(free uint64) {
	s.mu.Lock()
	s.free = free
	s.mu.Unlock()
}

func sp2SampleOf(f sp2Fixture, free uint64) spaceSample {
	sample := spaceSample{
		MemHeadroom:  f.Sample.MemHeadroom,
		MemSource:    f.Sample.MemSource,
		MemSize:      f.Sample.MemSize,
		PSIMem:       f.Sample.PsiMem,
		FuseMounts:   f.Sample.FuseMounts,
		FuseMountMax: f.Sample.FuseMountMax,
	}
	for _, view := range f.Sample.FS {
		sample.FS = append(sample.FS, fsView{
			Dev: view.Dev, Paths: append([]string{}, view.Paths...), Size: view.Size, Free: free,
			Inodes: view.Inodes, FreeInodes: view.FreeInodes, Quota: view.Quota,
			QuotaLimit: view.QuotaLimit, QuotaUsed: view.QuotaUsed, Err: view.Error,
		})
	}
	return sample
}

func sp2BuildLedger(fixture sp2Fixture, state *sp2State) *spaceLedger {
	l := newSpaceLedger()
	l.measure = func() spaceSample {
		state.mu.Lock()
		state.measures++
		free := state.free
		state.mu.Unlock()
		return sp2SampleOf(fixture, free)
	}
	l.devOf = func(string, string) uint64 { return 1 }
	l.defaultReserve = fixture.DefaultReserve
	l.warm = func(string, string) uint64 { return fixture.Warm }
	if fixture.FolderCap != nil {
		cap := *fixture.FolderCap
		l.folderCap = func(string) uint64 { return cap }
	}
	if fixture.Ceiling != nil {
		ceiling, reason := *fixture.Ceiling, fixture.CeilingReason
		l.ceiling = func(string, string) (uint64, string) { return ceiling, reason }
	}
	if fixture.Consumers != "" {
		consumers := fixture.Consumers
		l.consumers = func(fsView, bool) string { return consumers }
	}
	for _, spec := range fixture.Steps {
		step := spec
		l.steps = append(l.steps, reclaimStep{step.Name, func(context.Context) error {
			state.record(step.Name, step.FreeDelta)
			if step.Error != "" {
				return errors.New(step.Error)
			}
			return nil
		}})
	}
	return l
}

func sp2Run(t *testing.T, scenario sp2Scenario) sp2Scenario {
	t.Helper()
	fixture := scenario.Fixture
	state := &sp2State{}
	if len(fixture.Sample.FS) != 0 {
		state.free = fixture.Sample.FS[0].Free
	}
	l := sp2BuildLedger(fixture, state)
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	done := make(chan struct{})
	go func() {
		defer close(done)
		for {
			select {
			case <-ctx.Done():
				return
			case <-l.trigger:
				l.episode(ctx)
			}
		}
	}()
	defer func() {
		cancel()
		<-done
	}()
	var admitted []*spaceJob
	results := make([]sp2Result, 0, len(scenario.Actions))
	for _, action := range scenario.Actions {
		before := state.orderLen()
		result := sp2Result{Op: action.Op, StepsRun: []string{}}
		switch action.Op {
		case "admit":
			job, err := l.admit(ctx, action.Kind, action.Project, action.Key)
			if err != nil {
				result.Error = err.Error()
			} else {
				result.Admitted = true
				result.Reserve = job.reserve
				result.Basis = job.basis
				admitted = append(admitted, job)
			}
		case "folder_created":
			l.folderCreated(admitted[action.Job], action.OK)
		case "drop_folder":
			l.dropFolder(action.Key)
		default:
			t.Fatalf("unknown action %q", action.Op)
		}
		result.StepsRun = state.steps(before)
		l.mu.Lock()
		result.Live = len(l.live)
		result.Queue = len(l.queue)
		l.mu.Unlock()
		results = append(results, result)
	}
	scenario.Results = results
	return scenario
}

func sp2EpisodeResultOf(l *spaceLedger, state *sp2State, capture *sp2CaptureHandler) sp2EpisodeResult {
	l.mu.Lock()
	sample := l.sample
	result := sp2EpisodeResult{
		StepsRun:          state.steps(0),
		Logs:              capture.snapshot(),
		Episodes:          l.episodes,
		EpisodeStarts:     l.episodeStarts,
		ExhaustedSeq:      l.exhaustedSeq,
		Running:           l.running,
		Healthy:           l.healthy(sample),
		SampleFree:        firstFree(sample),
		SampleMemHeadroom: sample.MemHeadroom,
		SamplePsiMem:      strconv.FormatFloat(sample.PSIMem, 'g', -1, 64),
	}
	l.mu.Unlock()
	if result.StepsRun == nil {
		result.StepsRun = []string{}
	}
	if result.Logs == nil {
		result.Logs = []sp2LogRecord{}
	}
	return result
}

func sp2RunEpisode(row sp2EpisodeRow) sp2EpisodeRow {
	capture := &sp2CaptureHandler{}
	saved := logger
	logger = slog.New(capture)
	defer func() { logger = saved }()
	state := &sp2State{}
	if len(row.Fixture.Sample.FS) != 0 {
		state.free = row.Fixture.Sample.FS[0].Free
	}
	l := sp2BuildLedger(row.Fixture, state)
	ctx := context.Background()
	if row.Cancel {
		var cancel context.CancelFunc
		ctx, cancel = context.WithCancel(ctx)
		cancel()
	}
	l.episode(ctx)
	row.Result = sp2EpisodeResultOf(l, state, capture)
	return row
}

func sp2RunTrigger(t *testing.T, row sp2EpisodeRow, expectEpisode bool) sp2EpisodeRow {
	t.Helper()
	capture := &sp2CaptureHandler{}
	saved := logger
	logger = slog.New(capture)
	defer func() { logger = saved }()
	state := &sp2State{}
	if len(row.Fixture.Sample.FS) != 0 {
		state.free = row.Fixture.Sample.FS[0].Free
	}
	l := sp2BuildLedger(row.Fixture, state)
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() {
		defer close(done)
		l.loop(ctx)
	}()
	l.kick()
	deadline := time.Now().Add(3 * time.Second)
	if expectEpisode {
		for {
			finished := false
			for _, record := range capture.snapshot() {
				if record.Message == "reclaim finished" {
					finished = true
				}
			}
			if finished {
				break
			}
			if time.Now().After(deadline) {
				cancel()
				<-done
				t.Fatalf("%s: kick did not run the episode within 3 s", row.Name)
			}
			time.Sleep(time.Millisecond)
		}
	} else {
		for {
			l.mu.Lock()
			sample := l.sample
			l.mu.Unlock()
			if len(sample.FS) != 0 && sample.FS[0].Free == row.Fixture.Sample.FS[0].Free {
				break
			}
			if time.Now().After(deadline) {
				cancel()
				<-done
				t.Fatalf("%s: kick did not run a sample within 3 s", row.Name)
			}
			time.Sleep(time.Millisecond)
		}
		time.Sleep(50 * time.Millisecond)
	}
	row.Result = sp2EpisodeResultOf(l, state, capture)
	cancel()
	<-done
	return row
}

func sp2WaitReclaimFinished(t *testing.T, capture *sp2CaptureHandler, want int, timeout time.Duration, name string) {
	t.Helper()
	deadline := time.Now().Add(timeout)
	for {
		finished := 0
		for _, record := range capture.snapshot() {
			if record.Message == "reclaim finished" {
				finished++
			}
		}
		if finished >= want {
			return
		}
		if time.Now().After(deadline) {
			t.Fatalf("%s: saw %d reclaim finished records, want %d", name, finished, want)
		}
		time.Sleep(time.Millisecond)
	}
}

func sp2BackoffResultOf(l *spaceLedger, state *sp2State, capture *sp2CaptureHandler, admitted, refused int,
	refusal string, episodesAfterIdle int) sp2BackoffResult {
	l.mu.Lock()
	sample := l.sample
	result := sp2BackoffResult{
		Admitted:              admitted,
		Refused:               refused,
		Refusal:               refusal,
		StepsRun:              state.steps(0),
		Logs:                  capture.snapshot(),
		Episodes:              l.episodes,
		EpisodeStarts:         l.episodeStarts,
		ExhaustedSeq:          l.exhaustedSeq,
		Throttled:             l.throttled,
		AdmittedAt:            len(l.admittedAt),
		Live:                  len(l.live),
		Queue:                 len(l.queue),
		Healthy:               l.healthy(sample),
		SampleFree:            firstFree(sample),
		EpisodesAfterIdleTick: episodesAfterIdle,
	}
	l.mu.Unlock()
	if result.StepsRun == nil {
		result.StepsRun = []string{}
	}
	if result.Logs == nil {
		result.Logs = []sp2LogRecord{}
	}
	return result
}

func sp2RunBackoff(t *testing.T, row sp2BackoffRow) sp2BackoffRow {
	t.Helper()
	capture := &sp2CaptureHandler{}
	saved := logger
	logger = slog.New(capture)
	defer func() { logger = saved }()
	state := &sp2State{}
	if len(row.Fixture.Sample.FS) != 0 {
		state.free = row.Fixture.Sample.FS[0].Free
	}
	l := sp2BuildLedger(row.Fixture, state)
	switch row.Mode {
	case "refuse":
		ctx, cancel := context.WithCancel(context.Background())
		done := make(chan struct{})
		go func() {
			defer close(done)
			for {
				select {
				case <-ctx.Done():
					return
				case <-l.trigger:
					l.episode(ctx)
				}
			}
		}()
		_, err := l.admit(ctx, "job", "p", "")
		sp2WaitReclaimFinished(t, capture, 1, 3*time.Second, row.Name)
		cancel()
		<-done
		admitted, refused, refusal := 0, 0, ""
		if err == nil {
			admitted++
		} else {
			refused++
			refusal = err.Error()
		}
		row.Result = sp2BackoffResultOf(l, state, capture, admitted, refused, refusal, 0)
	case "throttle":
		ctx, cancel := context.WithCancel(context.Background())
		errs := make([]error, 5)
		var wg sync.WaitGroup
		for i := range errs {
			wg.Add(1)
			go func(i int) {
				defer wg.Done()
				_, errs[i] = l.admit(ctx, "job", "p", "")
			}(i)
		}
		deadline := time.Now().Add(3 * time.Second)
		for {
			l.mu.Lock()
			queued := len(l.queue)
			l.mu.Unlock()
			if queued >= 5 {
				break
			}
			if time.Now().After(deadline) {
				cancel()
				wg.Wait()
				t.Fatalf("%s: only %d jobs queued within 3 s", row.Name, queued)
			}
			time.Sleep(time.Millisecond)
		}
		done := make(chan struct{})
		go func() {
			defer close(done)
			for {
				select {
				case <-ctx.Done():
					return
				case <-l.trigger:
					l.episode(ctx)
				}
			}
		}()
		deadline = time.Now().Add(3 * time.Second)
		for {
			l.mu.Lock()
			live := len(l.live)
			l.mu.Unlock()
			if live >= 4 {
				break
			}
			if time.Now().After(deadline) {
				cancel()
				<-done
				t.Fatalf("%s: only %d jobs admitted within 3 s", row.Name, live)
			}
			time.Sleep(time.Millisecond)
		}
		cancel()
		state.setFree(row.Fixture.Sample.FS[0].Free)
		wg.Wait()
		sp2WaitReclaimFinished(t, capture, 1, 2*time.Second, row.Name)
		cancel()
		<-done
		admitted, refused, refusal := 0, 0, ""
		for _, err := range errs {
			if err == nil {
				admitted++
			} else {
				refused++
				if refusal == "" {
					refusal = err.Error()
				}
			}
		}
		row.Result = sp2BackoffResultOf(l, state, capture, admitted, refused, refusal, 0)
	case "idle":
		ctx, cancel := context.WithCancel(context.Background())
		done := make(chan struct{})
		go func() {
			defer close(done)
			l.loop(ctx)
		}()
		l.kick()
		sp2WaitReclaimFinished(t, capture, 1, 3*time.Second, row.Name)
		baseline := state.measureCount()
		deadline := time.Now().Add(12 * time.Second)
		for {
			if state.measureCount() > baseline {
				break
			}
			if time.Now().After(deadline) {
				cancel()
				<-done
				t.Fatalf("%s: no sampler tick was observed within 12 s", row.Name)
			}
			time.Sleep(time.Millisecond)
		}
		time.Sleep(50 * time.Millisecond)
		l.mu.Lock()
		episodesAfterIdle := int(l.episodes)
		l.mu.Unlock()
		l.kick()
		sp2WaitReclaimFinished(t, capture, 2, 3*time.Second, row.Name)
		cancel()
		<-done
		row.Result = sp2BackoffResultOf(l, state, capture, 0, 0, "", episodesAfterIdle)
	default:
		t.Fatalf("%s: unknown backoff mode %q", row.Name, row.Mode)
	}
	return row
}

func TestSpaceAdmissionProbe(t *testing.T) {
	out := os.Getenv("SPACE_ADMISSION_OUT")
	if out == "" {
		t.Fatalf("SPACE_ADMISSION_OUT names where the goldens are written")
	}
	const mib = uint64(1 << 20)
	capBytes := func(n uint64) *uint64 { v := n; return &v }
	lowQuota := func(free, limit, used uint64, fuseMounts, fuseMountMax int) sp2Fixture {
		return sp2Fixture{
			Sample: sp2Sample{
				FS: []sp2FS{{
					Dev: 1, Paths: []string{"/fake/store"}, Size: 1000 * mib, Free: free,
					Inodes: 100000, FreeInodes: 90000, Quota: true, QuotaLimit: limit, QuotaUsed: used,
				}},
				MemHeadroom: 600 * mib, MemSource: "MemAvailable", MemSize: 1000 * mib,
				FuseMounts: fuseMounts, FuseMountMax: fuseMountMax,
			},
			DefaultReserve: 64 * mib,
			Ceiling:        capBytes(250 * mib),
			CeilingReason:  "25% of MemTotal",
			Consumers:      "/fake/filler 900 bytes",
		}
	}
	golden := sp2Golden{}
	kinds := []struct {
		argv []string
		want string
	}{
		{[]string{"folder", "-op", "create", "-project", "alpha", "-id", "f1"}, "folder"},
		{[]string{"folder", "-json", "-op", "create", "-project", "alpha", "-id", "f1"}, "folder"},
		{[]string{"folder", "-op", "create", "-json"}, "folder"},
		{[]string{"folder", "--op", "create"}, "folder"},
		{[]string{"folder", "-project", "alpha", "-op", "create"}, "folder"},
		{[]string{"folder", "-op", "create", "--"}, "folder"},
		{[]string{"folder", "-json", "-json", "-op", "create"}, "folder"},
		{[]string{"folder", "-op", "release", "-project", "alpha", "-id", "f1"}, ""},
		{[]string{"folder", "-op", "ls", "-project", "alpha"}, ""},
		{[]string{"folder", "-op", "tick"}, ""},
		{[]string{"folder", "--", "-op", "create"}, ""},
		{[]string{"folder", "-op", "create=1"}, ""},
		{[]string{"folder"}, ""},
		{[]string{"folder", "-op"}, ""},
		{[]string{"up", "-kind", "git"}, ""},
		{[]string{"status", "-json"}, ""},
	}
	for _, kind := range kinds {
		got := admissionKind(kind.argv)
		if got != kind.want {
			t.Fatalf("admissionKind(%v) = %q, want %q", kind.argv, got, kind.want)
		}
		golden.Kind = append(golden.Kind, sp2KindRow{Argv: kind.argv, Kind: got})
	}

	// A low-quota folder create that does not fit: the garbage step frees
	// nothing, the episode runs every step and is exhausted, and admit refuses
	// at once with the quota numbers and the largest consumers.
	refusedCap := lowQuota(14*mib, 64*mib, 50*mib, 0, 0)
	refusedCap.FolderCap = capBytes(96 * mib)
	refusedCap.Steps = []sp2Step{{Name: "garbage"}}
	refusedCapScenario := sp2Run(t, sp2Scenario{
		Name:    "low-quota-folder-cap-refused",
		Fixture: refusedCap,
		Actions: []sp2Action{{Op: "admit", Kind: "folder", Project: "alpha", Key: "f1"}},
	})

	// Without a folder cap the reservation falls back to the warm tree and is
	// capped by the ceiling; the refusal names that basis.
	cappedWarm := lowQuota(6*mib, 64*mib, 58*mib, 0, 0)
	cappedWarm.Warm = 300 * mib
	cappedWarm.Steps = []sp2Step{{Name: "garbage"}}
	cappedWarmScenario := sp2Run(t, sp2Scenario{
		Name:    "low-quota-warm-tree-capped-refused",
		Fixture: cappedWarm,
		Actions: []sp2Action{{Op: "admit", Kind: "folder", Project: "alpha", Key: "f2"}},
	})

	// The configured default is a floor under a warm tree; the default basis
	// is what the refusal names.
	defaultFloor := lowQuota(7*mib, 64*mib, 57*mib, 0, 0)
	defaultFloor.DefaultReserve = 128 * mib
	defaultFloor.Warm = 15 * mib
	defaultFloor.Steps = []sp2Step{{Name: "garbage"}}
	defaultFloorScenario := sp2Run(t, sp2Scenario{
		Name:    "low-quota-default-refused",
		Fixture: defaultFloor,
		Actions: []sp2Action{{Op: "admit", Kind: "folder", Project: "alpha", Key: "f3"}},
	})

	// A low-quota folder create that fits: the folder cap is booked at its cap.
	fits := lowQuota(30*mib, 64*mib, 34*mib, 0, 0)
	fits.FolderCap = capBytes(8 * mib)
	fits.Steps = []sp2Step{{Name: "garbage"}}
	fitsScenario := sp2Run(t, sp2Scenario{
		Name:    "low-quota-folder-create-admitted",
		Fixture: fits,
		Actions: []sp2Action{{Op: "admit", Kind: "folder", Project: "alpha", Key: "f4"}},
	})

	// A failed create releases its booking at once; the next create fits again.
	failedCreate := lowQuota(30*mib, 64*mib, 34*mib, 0, 0)
	failedCreate.FolderCap = capBytes(12 * mib)
	failedCreate.Steps = []sp2Step{{Name: "garbage"}}
	failedCreateScenario := sp2Run(t, sp2Scenario{
		Name:    "low-quota-failed-create-releases",
		Fixture: failedCreate,
		Actions: []sp2Action{
			{Op: "admit", Kind: "folder", Project: "alpha", Key: "f5"},
			{Op: "folder_created", Job: 0, OK: false},
			{Op: "admit", Kind: "folder", Project: "alpha", Key: "f6"},
		},
	})

	// The job waits while the garbage step frees enough for HIGH and is then
	// admitted after the episode.
	reclaim := lowQuota(6*mib, 64*mib, 58*mib, 0, 0)
	reclaim.FolderCap = capBytes(8 * mib)
	reclaim.Steps = []sp2Step{{Name: "garbage", FreeDelta: int64(20 * mib)}}
	reclaimScenario := sp2Run(t, sp2Scenario{
		Name:    "low-quota-admit-after-reclaim",
		Fixture: reclaim,
		Actions: []sp2Action{{Op: "admit", Kind: "folder", Project: "alpha", Key: "f7"}},
	})

	// The FUSE mount limit refuses at once without running reclaim.
	fuse := lowQuota(600*mib, 0, 0, 10, 11)
	fuse.Sample.FS[0].Quota = false
	fuse.FolderCap = capBytes(1 * mib)
	fuse.Ceiling = nil
	fuse.CeilingReason = ""
	fuse.Steps = []sp2Step{{Name: "garbage"}}
	fuseScenario := sp2Run(t, sp2Scenario{
		Name:    "fuse-mount-limit-refused-at-once",
		Fixture: fuse,
		Actions: []sp2Action{
			{Op: "admit", Kind: "folder", Project: "alpha", Key: "f8"},
			{Op: "admit", Kind: "folder", Project: "alpha", Key: "f9"},
		},
	})

	// Memory short refuses exactly as bytes short do, after the episode ran.
	memory := lowQuota(900*mib, 0, 0, 0, 0)
	memory.Sample.FS[0].Quota = false
	memory.Sample.MemHeadroom = 40 * mib
	memory.Sample.MemSource = "cgroup"
	memory.FolderCap = capBytes(1 * mib)
	memory.Ceiling = nil
	memory.CeilingReason = ""
	memory.Steps = []sp2Step{{Name: "garbage"}}
	memoryScenario := sp2Run(t, sp2Scenario{
		Name:    "memory-short-refused",
		Fixture: memory,
		Actions: []sp2Action{{Op: "admit", Kind: "folder", Project: "alpha", Key: "f10"}},
	})

	golden.Scenarios = []sp2Scenario{refusedCapScenario, cappedWarmScenario, defaultFloorScenario,
		fitsScenario, failedCreateScenario, reclaimScenario, fuseScenario, memoryScenario}

	// Folder release drops the created booking; while the first folder is
	// booked a second create does not fit, and after the drop a new one does.
	releaseBooked := lowQuota(30*mib, 64*mib, 34*mib, 0, 0)
	releaseBooked.FolderCap = capBytes(12 * mib)
	releaseBooked.Steps = []sp2Step{{Name: "garbage"}}
	releaseBookedScenario := sp2Run(t, sp2Scenario{
		Name:    "created-folder-booked-until-drop",
		Fixture: releaseBooked,
		Actions: []sp2Action{
			{Op: "admit", Kind: "folder", Project: "alpha", Key: "f1"},
			{Op: "folder_created", Job: 0, OK: true},
			{Op: "admit", Kind: "folder", Project: "alpha", Key: "f2"},
			{Op: "drop_folder", Key: "f1"},
			{Op: "admit", Kind: "folder", Project: "alpha", Key: "f3"},
		},
	})

	// dropFolder removes only created folder jobs with the matching key: an
	// admitted (uncreated) job stays, another key leaves it alone.
	releaseKeep := lowQuota(30*mib, 64*mib, 34*mib, 0, 0)
	releaseKeep.FolderCap = capBytes(8 * mib)
	releaseKeep.Steps = []sp2Step{{Name: "garbage"}}
	releaseKeepScenario := sp2Run(t, sp2Scenario{
		Name:    "drop-folder-keeps-uncreated-and-other-keys",
		Fixture: releaseKeep,
		Actions: []sp2Action{
			{Op: "admit", Kind: "folder", Project: "alpha", Key: "a"},
			{Op: "drop_folder", Key: "a"},
			{Op: "folder_created", Job: 0, OK: true},
			{Op: "drop_folder", Key: "other"},
			{Op: "drop_folder", Key: "a"},
		},
	})
	golden.Releases = []sp2Scenario{releaseBookedScenario, releaseKeepScenario}

	episodeFixture := func(free, freeInodes uint64, steps ...sp2Step) sp2Fixture {
		return sp2Fixture{
			Sample: sp2Sample{
				FS: []sp2FS{{
					Dev: 1, Paths: []string{"/fake/store"}, Size: 1000 * mib, Free: free,
					Inodes: 100000, FreeInodes: freeInodes,
				}},
				MemHeadroom: 600 * mib, MemSource: "MemAvailable", MemSize: 1000 * mib, PsiMem: 1.25,
			},
			DefaultReserve: 64 * mib,
			Steps:          steps,
		}
	}
	golden.Episodes = []sp2EpisodeRow{
		sp2RunEpisode(sp2EpisodeRow{
			Name: "stops-at-high-after-first-step",
			Fixture: episodeFixture(40*mib, 90000,
				sp2Step{Name: "garbage", FreeDelta: int64(400 * mib)},
				sp2Step{Name: "folders", FreeDelta: int64(500 * mib)}),
		}),
		sp2RunEpisode(sp2EpisodeRow{
			Name: "runs-both-steps-to-high",
			Fixture: episodeFixture(40*mib, 90000,
				sp2Step{Name: "garbage", FreeDelta: int64(100 * mib)},
				sp2Step{Name: "folders", FreeDelta: int64(300 * mib)}),
		}),
		sp2RunEpisode(sp2EpisodeRow{
			Name: "exhausted-after-both-steps",
			Fixture: episodeFixture(40*mib, 90000,
				sp2Step{Name: "garbage"},
				sp2Step{Name: "folders"}),
		}),
		sp2RunEpisode(sp2EpisodeRow{
			Name: "step-error-is-logged",
			Fixture: episodeFixture(40*mib, 90000,
				sp2Step{Name: "garbage", Error: "garbage boom"}),
		}),
		sp2RunEpisode(sp2EpisodeRow{
			Name: "cancelled-before-first-step",
			Fixture: episodeFixture(40*mib, 90000,
				sp2Step{Name: "garbage", FreeDelta: int64(400 * mib)}),
			Cancel: true,
		}),
		sp2RunEpisode(sp2EpisodeRow{
			Name: "healthy-at-start-runs-no-step",
			Fixture: episodeFixture(300*mib, 90000,
				sp2Step{Name: "garbage", FreeDelta: int64(400 * mib)}),
		}),
		sp2RunEpisode(sp2EpisodeRow{
			Name:    "no-steps-exhausted",
			Fixture: episodeFixture(40*mib, 90000),
		}),
	}

	garbageConfigs := []sp2GarbageRow{
		{Name: "missing-plugin-socket", Config: sp2GarbageConfig{
			Socket: "/sp2-fixture/s/plugin.sock", Root: "/sp2-fixture/store", State: "/sp2-fixture/state",
			Projects: "/sp2-fixture/projects", Protect: []string{}, SweepTimeoutSeconds: 5, LockTimeoutSeconds: 1,
		}},
		{Name: "plugin-socket-not-a-socket", Config: sp2GarbageConfig{
			Socket: "/dev/null", Root: "/sp2-fixture/store", State: "/sp2-fixture/state",
			Projects: "/sp2-fixture/projects", Protect: []string{}, SweepTimeoutSeconds: 5, LockTimeoutSeconds: 1,
		}},
	}
	for i := range garbageConfigs {
		row := garbageConfigs[i]
		cfg := &Config{
			Root: row.Config.Root, Socket: row.Config.Socket, State: row.Config.State, Projects: row.Config.Projects,
			Protect: row.Config.Protect, ReadonlyPluginTimeoutSeconds: row.Config.ReadonlyPluginTimeoutSeconds,
			SweepTimeoutSeconds: row.Config.SweepTimeoutSeconds, LockTimeoutSeconds: row.Config.LockTimeoutSeconds,
		}
		steps := spaceSteps(cfg, "sp2-probe", nil)
		row.Steps = make([]string, 0, len(steps))
		for _, step := range steps {
			row.Steps = append(row.Steps, step.name)
		}
		if len(steps) != 0 {
			row.Error = errString(steps[0].run(context.Background()))
		}
		golden.Garbage = append(golden.Garbage, row)
	}
	triggerFixture := func(free uint64, steps ...sp2Step) sp2Fixture {
		return sp2Fixture{
			Sample: sp2Sample{
				FS: []sp2FS{{
					Dev: 1, Paths: []string{"/fake/store"}, Size: 1000 * mib, Free: free,
					Inodes: 100000, FreeInodes: 90000,
				}},
			},
			DefaultReserve: 64 * mib,
			Steps:          steps,
		}
	}
	golden.Triggers = []sp2EpisodeRow{
		sp2RunTrigger(t, sp2EpisodeRow{
			Name: "kick-runs-short-episode",
			Fixture: triggerFixture(40*mib,
				sp2Step{Name: "garbage", FreeDelta: int64(400 * mib)},
				sp2Step{Name: "folders", FreeDelta: int64(500 * mib)}),
		}, true),
		sp2RunTrigger(t, sp2EpisodeRow{
			Name: "kick-healthy-runs-no-episode",
			Fixture: triggerFixture(300*mib,
				sp2Step{Name: "garbage", FreeDelta: int64(400 * mib)}),
		}, false),
	}
	refuseBackoff := lowQuota(14*mib, 64*mib, 50*mib, 0, 0)
	refuseBackoff.DefaultReserve = 1
	refuseBackoff.Warm = 10 * mib
	refuseBackoff.Steps = []sp2Step{{Name: "garbage"}}
	throttleBackoff := lowQuota(10*mib, 64*mib, 54*mib, 0, 0)
	throttleBackoff.DefaultReserve = 1
	throttleBackoff.Warm = 10 * mib
	throttleBackoff.Steps = []sp2Step{{Name: "garbage", FreeDelta: int64(100 * mib)}}
	golden.Backoff = []sp2BackoffRow{
		sp2RunBackoff(t, sp2BackoffRow{
			Name:    "exhausted-refusal-state",
			Mode:    "refuse",
			Fixture: refuseBackoff,
		}),
		sp2RunBackoff(t, sp2BackoffRow{
			Name:    "throttled-after-reclaim-four-of-five",
			Mode:    "throttle",
			Fixture: throttleBackoff,
		}),
		sp2RunBackoff(t, sp2BackoffRow{
			Name:    "idle-suppresses-retry-until-kick",
			Mode:    "idle",
			Fixture: triggerFixture(40*mib, sp2Step{Name: "garbage"}),
		}),
	}
	data, err := json.MarshalIndent(golden, "", " ")
	if err != nil {
		t.Fatalf("marshal golden: %v", err)
	}
	if err := os.WriteFile(out, append(data, '\n'), 0o644); err != nil {
		t.Fatalf("write %s: %v", out, err)
	}
}

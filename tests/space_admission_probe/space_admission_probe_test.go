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
	"os"
	"sync"
	"testing"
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

type sp2Golden struct {
	Kind      []sp2KindRow  `json:"kind"`
	Scenarios []sp2Scenario `json:"scenarios"`
}

type sp2State struct {
	mu    sync.Mutex
	free  uint64
	order []string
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

func sp2Run(t *testing.T, scenario sp2Scenario) sp2Scenario {
	t.Helper()
	fixture := scenario.Fixture
	state := &sp2State{}
	if len(fixture.Sample.FS) != 0 {
		state.free = fixture.Sample.FS[0].Free
	}
	l := newSpaceLedger()
	l.measure = func() spaceSample {
		state.mu.Lock()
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
			return nil
		}})
	}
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
	data, err := json.MarshalIndent(golden, "", " ")
	if err != nil {
		t.Fatalf("marshal golden: %v", err)
	}
	if err := os.WriteFile(out, append(data, '\n'), 0o644); err != nil {
		t.Fatalf("write %s: %v", out, err)
	}
}

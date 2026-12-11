package engine

import (
	"context"
	"math"
	"strings"
	"sync"
	"testing"
	"time"
)

// fakeFS is one filesystem of 1000 MiB: LOW=100 MiB, HIGH=200 MiB, E=50 MiB.
type fakeFS struct {
	mu         sync.Mutex
	free       uint64
	freeInodes uint64
}

const mib = 1 << 20

func (f *fakeFS) sample() spaceSample {
	f.mu.Lock()
	defer f.mu.Unlock()
	return spaceSample{FS: []fsView{{Dev: 1, Paths: []string{"/fake"}, Size: 1000 * mib, Free: f.free, Inodes: 100000, FreeInodes: f.freeInodes}}, MemSize: 1000 * mib}
}

func (f *fakeFS) add(n int64) {
	f.mu.Lock()
	f.free = uint64(int64(f.free) + n)
	f.mu.Unlock()
}

func fakeLedger(f *fakeFS, warm uint64, order *[]string, frees map[string]int64) *spaceLedger {
	l := newSpaceLedger()
	l.measure = f.sample
	l.devOf = func(string, string) uint64 { return 1 }
	l.defaultReserve = 1
	l.warm = func(string, string) uint64 { return warm }
	l.consumers = func(fsView, bool) string { return "/fake/filler 900 bytes" }
	for _, name := range []string{"garbage", "folders"} {
		l.steps = append(l.steps, reclaimStep{name, func(context.Context) error {
			*order = append(*order, name)
			f.add(frees[name])
			return nil
		}})
	}
	return l
}

// reclaimOnTrigger stands in for the sampler loop: an episode per kick.
func reclaimOnTrigger(ctx context.Context, l *spaceLedger) {
	for {
		select {
		case <-ctx.Done():
			return
		case <-l.trigger:
			l.episode(ctx)
		}
	}
}

// B4: reclaim runs its steps in order and stops as soon as HIGH holds: here
// the first step suffices, so the second never runs.
func TestSpaceReclaimOrder(t *testing.T) {
	f := &fakeFS{free: 40 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{"garbage": 400 * mib, "folders": 500 * mib})
	l.episode(context.Background())
	if strings.Join(order, ",") != "garbage" {
		t.Fatalf("reclaim order %v, want garbage alone (stop at HIGH)", order)
	}
	if !l.healthy(f.sample()) {
		t.Fatalf("HIGH not reached: free %d", f.sample().FS[0].Free)
	}
}

// B3: free - the bookings - E > LOW. With 400 MiB free, a 90 MiB reservation
// and test jobs refused at their cap, the first job is admitted
// (400-90-50=260 > 100), the second too (400-180-50=170 > 100), the third is
// refused (400-270-50=80 < 100) once reclaim has run every step, with the
// measured numbers and the consumers.
func TestSpaceReservationRefuses(t *testing.T) {
	f := &fakeFS{free: 400 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 90*mib, &order, map[string]int64{})
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go reclaimOnTrigger(ctx, l)
	j1, err := l.admit(ctx, "job", "p", "")
	if err != nil {
		t.Fatal(err)
	}
	j2, err := l.admit(ctx, "job", "p", "")
	if err != nil {
		t.Fatal(err)
	}
	_, err = l.admit(ctx, "job", "p", "")
	if err == nil {
		t.Fatal("third job admitted although free - bookings - E <= LOW")
	}
	for _, want := range []string{"reserves 94371840 bytes (warm tree)", "free 419430400", "over 3 jobs", "LOW=104857600", "largest consumers: /fake/filler"} {
		if !strings.Contains(err.Error(), want) {
			t.Fatalf("refusal lacks %q: %v", want, err)
		}
	}
	if !strings.Contains(strings.Join(order, ","), "folders") {
		t.Fatalf("refused before reclaim ran every step: %v", order)
	}
	l.folderCreated(j1, false)
	l.folderCreated(j2, false)
	l.defaultReserve = 15 * mib // a floor below the warm tree
	j, err := l.admit(ctx, "job", "p", "")
	if err != nil {
		t.Fatalf("after release the job is refused: %v", err)
	}
	if j.reserve != 90*mib || j.basis != "warm tree" {
		t.Fatalf("reservation %d (%s), want the warm tree's 90 MiB over the 15 MiB floor", j.reserve, j.basis)
	}
}

// B8: a job that does not fit waits while reclaim can still free space, and is
// admitted after it.
func TestSpaceAdmitAfterReclaim(t *testing.T) {
	f := &fakeFS{free: 100 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 10*mib, &order, map[string]int64{"garbage": 300 * mib})
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go reclaimOnTrigger(ctx, l)
	if _, err := l.admit(ctx, "folder", "p", ""); err != nil {
		t.Fatalf("refused although garbage was reclaimable: %v", err)
	}
	if strings.Join(order, ",") != "garbage" {
		t.Fatalf("order %v", order)
	}
}

// B7: inode exhaustion is named as such.
func TestSpaceInodesNamed(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 100}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go reclaimOnTrigger(ctx, l)
	_, err := l.admit(ctx, "folder", "p", "a")
	if err == nil || !strings.Contains(err.Error(), "inode exhaustion") || !strings.Contains(err.Error(), "100 of 100000 inodes free") {
		t.Fatalf("want an inode refusal, got %v", err)
	}
}

func TestThresholds(t *testing.T) {
	if th := thresholdsFor(1000*mib, lowBytesCap); th.Low != 100*mib || th.High != 200*mib || th.Critical != 50*mib {
		t.Fatal(th)
	}
	if th := thresholdsFor(512<<30, lowBytesCap); th.Low != 16<<30 {
		t.Fatal(th)
	}
	if th := thresholdsFor(99_000_000, lowInodesCap); th.Low != 1_000_000 {
		t.Fatal(th)
	}
}

// A folder create is refused at once, naming both numbers, when one more
// FUSE mount would pass mount_max.
func TestSpaceFuseMountLimit(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.measure = func() spaceSample { s := f.sample(); s.FuseMounts, s.FuseMountMax = 10, 11; return s }
	ctx := context.Background()
	j, err := l.admit(ctx, "folder", "p", "a")
	if err != nil {
		t.Fatalf("10 mounts of 11 refused: %v", err)
	}
	_, err = l.admit(ctx, "folder", "p", "a")
	if err == nil || !strings.Contains(err.Error(), "10 FUSE mounts are mounted and 2 folder creates") || !strings.Contains(err.Error(), "mount_max=11") {
		t.Fatalf("want a FUSE limit refusal, got %v", err)
	}
	if len(order) != 0 {
		t.Fatalf("reclaim ran for a mount limit: %v", order)
	}
	l.folderCreated(j, false)
	if _, err := l.admit(ctx, "job", "p", ""); err != nil {
		t.Fatalf("a job is not limited by FUSE mounts: %v", err)
	}
}

// After an episode that reached HIGH with jobs waiting, at most k per P.
func TestSpaceResumeRate(t *testing.T) {
	l := newSpaceLedger()
	now := time.Now()
	if !l.rateOK(now) {
		t.Fatal("unthrottled ledger limited")
	}
	l.throttled = true
	for range resumePerPeriod {
		l.admittedAt = append(l.admittedAt, now)
	}
	if l.rateOK(now) {
		t.Fatalf("%d admissions within P allowed another", resumePerPeriod)
	}
	if !l.rateOK(now.Add(reclaimPeriod)) {
		t.Fatal("still limited after P")
	}
}

// A folder without a cap reserves the configured default (never 0: with 0,
// any number of jobs fits); with one, the cap itself.
func TestSpaceDefaultReservation(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.defaultReserve = 64 * mib
	if r, basis := l.reservation("folder", "p"); r != 64*mib || basis != "default" {
		t.Fatalf("reservation %d (%s), want the default 64 MiB", r, basis)
	}
	l.folderCap = func(string) uint64 { return 100 * mib }
	if r, basis := l.reservation("folder", "p"); r != 100*mib || basis != "folder cap" {
		t.Fatalf("reservation %d (%s), want the folder cap 100 MiB", r, basis)
	}
}

// B3 as amended: memory short blocks admission exactly as bytes short.
func TestSpaceMemoryAdmission(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.defaultReserve = 64 * mib                       // before admission: the folder's booking
	l.warm = func(string, string) uint64 { return 0 } // no snapshot: the default decides
	headroom := uint64(300 * mib)
	l.measure = func() spaceSample {
		s := f.sample()
		s.MemHeadroom, s.MemSource = headroom, "cgroup"
		return s
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go reclaimOnTrigger(ctx, l)
	// A booking counts while the job waits, so the limit shows at once:
	// 300 - 64 - 50 = 186 > 100 admits one live job; having it plus the one
	// waiting: 300 - 2 x 64 - 50 = 122 > 100; a third: 300 - 192 - 50 = 58
	// <= 100, refused.
	if _, err := l.admit(ctx, "job", "p", ""); err != nil {
		t.Fatalf("first job refused: %v", err)
	}
	if _, err := l.admit(ctx, "job", "p", ""); err != nil {
		t.Fatalf("second job refused: %v", err)
	}
	_, err := l.admit(ctx, "job", "p", "")
	if err == nil || !strings.Contains(err.Error(), "admission refused (memory)") || !strings.Contains(err.Error(), "headroom 314572800 bytes (cgroup)") {
		t.Fatalf("want a memory refusal, got %v", err)
	}
	headroom = 900 * mib
	l.measure = func() spaceSample {
		s := f.sample()
		s.MemHeadroom, s.MemSource, s.PSIMem = headroom, "cgroup", 35
		return s
	}
	_, err = l.admit(ctx, "job", "p", "")
	if err == nil || !strings.Contains(err.Error(), "PSI memory some avg10=35.00") {
		t.Fatalf("want a PSI refusal, got %v", err)
	}
}

// A folder stays booked after its create, at its cap, until released; a
// failed create releases at once.
func TestSpaceFolderLifetime(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.defaultReserve = 64 * mib
	ctx := context.Background()
	a, _ := l.admit(ctx, "folder", "p", "a")
	l.folderCreated(a, true)
	b, _ := l.admit(ctx, "folder", "p", "b")
	l.folderCreated(b, true)
	c, _ := l.admit(ctx, "folder", "p", "c")
	l.folderCreated(c, false)
	l.observe(f.sample())
	if booked, n := l.sums(1, nil); n != 2 || booked != 2*64*mib {
		t.Fatalf("booked %d over %d jobs, want a and b at 64 MiB each", booked, n)
	}
	l.dropFolder("a")
	l.observe(f.sample())
	if _, n := l.sums(1, nil); n != 1 {
		t.Fatalf("%d bookings left after a release", n)
	}
}

// SP-2: sums saturate instead of wrapping.
func TestSpaceSumSaturates(t *testing.T) {
	l := newSpaceLedger()
	l.live[99] = &spaceJob{id: 99, kind: "folder", dev: 1, reserve: 1 << 63}
	l.live[100] = &spaceJob{id: 100, kind: "folder", dev: 1, reserve: 1 << 63}
	if booked, _ := l.sums(1, nil); booked != math.MaxUint64 {
		t.Fatalf("sum of huge bookings wrapped to %d", booked)
	}
}

// A warm tree below the default never lowers the reservation under it.
func TestSpaceDefaultIsFloor(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.defaultReserve = 64 * mib
	l.warm = func(string, string) uint64 { return 15 * mib }
	if r, basis := l.reservation("job", "p"); r != 64*mib || basis != "default" {
		t.Fatalf("a warm tree of 15 MiB gave the reservation %d (%s), want the 64 MiB floor", r, basis)
	}
	l.warm = func(string, string) uint64 { return 100 * mib }
	if r, basis := l.reservation("job", "p"); r != 100*mib || basis != "warm tree" {
		t.Fatalf("a warm tree of 100 MiB gave the reservation %d (%s), want 100 MiB from the warm tree", r, basis)
	}
}

// Memory thresholds derive from MemTotal, not from the store's filesystem:
// a host of 8 GiB with 7 GiB available and a 500 GiB store admits a job
// (the store's LOW of 16 GiB refused every one).
func TestSpaceMemoryThresholdsFromMemory(t *testing.T) {
	f := &fakeFS{free: 400 << 30, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.defaultReserve = 64 * mib
	l.measure = func() spaceSample {
		s := f.sample()
		s.FS[0].Size = 500 << 30
		s.MemHeadroom, s.MemSource, s.MemSize = 7<<30, "MemAvailable", 8<<30
		return s
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go reclaimOnTrigger(ctx, l)
	if _, err := l.admit(ctx, "job", "p", ""); err != nil {
		t.Fatalf("job refused on an 8 GiB host with 7 GiB available: %v", err)
	}
	if th := l.measure().memory(); th.Low != 8<<30/10 || th.Critical != th.Low/2 {
		t.Fatalf("memory thresholds %+v, want LOW = 10 %% of 8 GiB", th)
	}
}

// A reservation never exceeds its ceiling (here a stand-in of
// 25 % of MemTotal): a measured or warm-tree number otherwise ratchets up.
func TestSpaceReservationCeiling(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.defaultReserve = 64 * mib
	l.ceiling = func(kind, project string) (uint64, string) { return 100 * mib, "25% of MemTotal" }
	l.warm = func(string, string) uint64 { return 300 * mib }
	if r, basis := l.reservation("job", "p"); r != 100*mib || basis != "warm tree, capped at 25% of MemTotal" {
		t.Fatalf("reservation %d (%s), want the 100 MiB ceiling", r, basis)
	}
	if r, _ := l.reservation("job", "p"); r != 100*mib {
		t.Fatalf("warm-tree reservation %d, want the 100 MiB ceiling", r)
	}
	if c, why := reservationCeiling(&Config{}, "worktree", "p", 64<<30); c != 16<<30 || why != "25% of MemTotal" {
		t.Fatalf("host ceiling %d (%s), want 25%% of 64 GiB", c, why)
	}
}

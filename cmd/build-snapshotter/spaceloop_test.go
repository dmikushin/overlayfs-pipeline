package main

import (
	"context"
	"fmt"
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
	for _, name := range []string{"garbage", "caches", "dedup", "worktrees"} {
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

// B4: reclaim runs garbage, caches, dedup, worktrees in this order and stops
// as soon as HIGH holds: here caches suffice, so worktrees never run.
func TestSpaceReclaimOrder(t *testing.T) {
	f := &fakeFS{free: 40 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{"garbage": 100 * mib, "caches": 200 * mib, "dedup": 0, "worktrees": 500 * mib})
	l.episode(context.Background())
	if strings.Join(order, ",") != "garbage,caches" {
		t.Fatalf("reclaim order %v, want garbage,caches (stop at HIGH, worktrees last)", order)
	}
	if !l.healthy(f.sample()) {
		t.Fatalf("HIGH not reached: free %d", f.sample().FS[0].Free)
	}
}

// B3: free - 2 x reservations - E > LOW. With 400 MiB free and a 60 MiB
// reservation, the first job is admitted (400-120-50=230 > 100), the second
// too (400-240-50=110 > 100), the third is refused (400-360-50 < 100) once
// reclaim has run every step, with the measured numbers and the consumers.
func TestSpaceReservationRefuses(t *testing.T) {
	f := &fakeFS{free: 400 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 60*mib, &order, map[string]int64{})
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go reclaimOnTrigger(ctx, l)
	j1, err := l.admit(ctx, "exec", "p", "")
	if err != nil {
		t.Fatal(err)
	}
	j2, err := l.admit(ctx, "exec", "p", "")
	if err != nil {
		t.Fatal(err)
	}
	_, err = l.admit(ctx, "exec", "p", "")
	if err == nil {
		t.Fatal("third job admitted although free - 2 x reservations - E <= LOW")
	}
	for _, want := range []string{"reserves 62914560 bytes (warm tree)", "free 419430400", "over 3 jobs", "LOW=104857600", "largest consumers: /fake/filler"} {
		if !strings.Contains(err.Error(), want) {
			t.Fatalf("refusal lacks %q: %v", want, err)
		}
	}
	if !strings.Contains(strings.Join(order, ","), "worktrees") {
		t.Fatalf("refused before reclaim ran every step: %v", order)
	}
	l.defaultReserve = 15 * mib // a floor below what was measured
	l.finish(j1, 10*mib)
	l.finish(j2, 20*mib)
	j, err := l.admit(ctx, "exec", "p", "")
	if err != nil {
		t.Fatalf("after release the job is refused: %v", err)
	}
	if j.reserve != 20*mib || j.basis != "measured" {
		t.Fatalf("reservation %d (%s), want the largest measured peak 20 MiB", j.reserve, j.basis)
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
	if _, err := l.admit(ctx, "land", "p", ""); err != nil {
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
	_, err := l.admit(ctx, "worktree", "p", "1/a")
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

// A worktree create is refused at once, naming both numbers, when one more
// FUSE mount would pass mount_max.
func TestSpaceFuseMountLimit(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.measure = func() spaceSample { s := f.sample(); s.FuseMounts, s.FuseMountMax = 10, 11; return s }
	ctx := context.Background()
	j, err := l.admit(ctx, "worktree", "p", "1/a")
	if err != nil {
		t.Fatalf("10 mounts of 11 refused: %v", err)
	}
	_, err = l.admit(ctx, "worktree", "p", "1/a")
	if err == nil || !strings.Contains(err.Error(), "10 FUSE mounts are mounted and 2 worktree creates") || !strings.Contains(err.Error(), "mount_max=11") {
		t.Fatalf("want a FUSE limit refusal, got %v", err)
	}
	if len(order) != 0 {
		t.Fatalf("reclaim ran for a mount limit: %v", order)
	}
	l.worktreeCreated(j, false)
	if _, err := l.admit(ctx, "exec", "p", ""); err != nil {
		t.Fatalf("an exec is not limited by FUSE mounts: %v", err)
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

// A kind never measured, whose warm tree is unknown (0), reserves the
// configured default: never 0 (with 0, any number of jobs fits).
func TestSpaceDefaultReservation(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.defaultReserve = 64 * mib
	if r, basis := l.reservation("exec", "p"); r != 64*mib || basis != "default" {
		t.Fatalf("reservation %d (%s), want the default 64 MiB", r, basis)
	}
	l.warm = func(string, string) uint64 { return 100 * mib }
	if r, basis := l.reservation("exec", "p"); r != 100*mib || basis != "warm tree" {
		t.Fatalf("reservation %d (%s), want the warm tree 100 MiB", r, basis)
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go reclaimOnTrigger(ctx, l)
	l.warm = func(string, string) uint64 { return 0 }
	admitted := 0
	for range 150 {
		if _, err := l.admit(ctx, "exec", "p", ""); err != nil {
			break
		}
		admitted++
	}
	// 900 - 50 (E) - 100 (LOW) = 750 MiB for 2 x 64 MiB each: 5 jobs.
	if admitted != 5 {
		t.Fatalf("%d of 150 jobs admitted with a 64 MiB default reservation, want 5", admitted)
	}
}

// B3 as amended: memory short blocks admission exactly as bytes short.
func TestSpaceMemoryAdmission(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.defaultReserve = 64 * mib
	headroom := uint64(300 * mib)
	l.measure = func() spaceSample {
		s := f.sample()
		s.MemHeadroom, s.MemSource = headroom, "cgroup"
		return s
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go reclaimOnTrigger(ctx, l)
	// 300 - 128 - 50 = 122 > 100: admitted; a second: 300 - 256 - 50 < 100.
	if _, err := l.admit(ctx, "exec", "p", ""); err != nil {
		t.Fatalf("first job refused: %v", err)
	}
	_, err := l.admit(ctx, "exec", "p", "")
	if err == nil || !strings.Contains(err.Error(), "admission refused (memory)") || !strings.Contains(err.Error(), "headroom 314572800 bytes (cgroup)") {
		t.Fatalf("want a memory refusal, got %v", err)
	}
	headroom = 900 * mib
	l.measure = func() spaceSample {
		s := f.sample()
		s.MemHeadroom, s.MemSource, s.PSIMem = headroom, "cgroup", 35
		return s
	}
	_, err = l.admit(ctx, "exec", "p", "")
	if err == nil || !strings.Contains(err.Error(), "PSI memory some avg10=35.00") {
		t.Fatalf("want a PSI refusal, got %v", err)
	}
}

// A worktree stays booked after its create, until unregistered or gone from
// the registry; a failed create releases at once.
func TestSpaceWorktreeLifetime(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.defaultReserve = 64 * mib
	reg := map[string]bool{"1/a": true, "1/b": true}
	l.registered = func(string) map[string]bool { return reg }
	ctx := context.Background()
	a, _ := l.admit(ctx, "worktree", "p", "1/a")
	l.worktreeCreated(a, true)
	b, _ := l.admit(ctx, "worktree", "p", "1/b")
	l.worktreeCreated(b, true)
	c, _ := l.admit(ctx, "worktree", "p", "1/c")
	l.worktreeCreated(c, false)
	l.observe(f.sample())
	if booked, n := l.sums(1, nil); n != 2 || booked != 2*2*64*mib {
		t.Fatalf("booked %d over %d jobs, want a and b at 2 x 64 MiB", booked, n)
	}
	if err := l.noteUpper("p", "1/a", 200*mib); err != nil {
		t.Fatal(err)
	}
	// a: reservation 200 MiB, 200 already written: 2 x 200 - 200; b: 2 x 64.
	if booked, _ := l.sums(1, nil); booked != (200+2*64)*mib {
		t.Fatalf("booked %d after a reported 200 MiB of upper, want %d", booked, (200+2*64)*mib)
	}
	l.dropWorktree("p", "1/a")
	delete(reg, "1/b")
	l.observe(f.sample())
	if _, n := l.sums(1, nil); n != 0 {
		t.Fatalf("%d bookings left after unregister and registry loss", n)
	}
	if r, basis := l.reservation("worktree", "p"); r != 200*mib || basis != "measured" {
		t.Fatalf("next worktree reserves %d (%s), want the reported 200 MiB", r, basis)
	}
}

// S-3: while reclaim cuts a project's caches its new jobs wait; a project
// with a live job keeps its caches.
func TestSpaceCacheTrimExclusion(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	ctx := context.Background()
	if !l.beginTrim("p") {
		t.Fatal("trim refused for an idle project")
	}
	got := make(chan error, 1)
	go func() { _, err := l.admit(ctx, "exec", "p", ""); got <- err }()
	select {
	case err := <-got:
		t.Fatalf("exec admitted (%v) while its caches are being cut", err)
	case <-time.After(400 * time.Millisecond):
	}
	l.endTrim("p")
	if err := <-got; err != nil {
		t.Fatal(err)
	}
	if l.beginTrim("p") {
		t.Fatal("trim allowed while the project has a live exec")
	}
}

// SP-2: a worktree's upper bytes are already out of free space; only the
// rest of its allowance is booked. 150 worktrees of 256 MiB each on a
// 512 GiB filesystem with 200 GiB used leave an exec admissible.
func TestSpaceWorktreeBookingNoDoubleCount(t *testing.T) {
	const gib = 1 << 30
	free := uint64(312 * gib)
	l := newSpaceLedger()
	l.measure = func() spaceSample {
		return spaceSample{FS: []fsView{{Dev: 1, Paths: []string{"/shm"}, Size: 512 * gib, Free: free, Inodes: 1 << 27, FreeInodes: 1 << 26}}}
	}
	l.devOf = func(string, string) uint64 { return 1 }
	l.warm = func(string, string) uint64 { return 0 }
	l.defaultReserve, l.defaultWorktree = gib, 256*mib
	l.fsSize = func(string, string) uint64 { return 512 * gib }
	for i := range 150 {
		l.bookWorktree("p", fmt.Sprintf("1/w%d", i))
	}
	if booked, n := l.sums(1, nil); n != 150 || booked != 150*2*256*mib {
		t.Fatalf("150 worktrees book %d over %d, want 75 GiB", booked, n)
	}
	// Each has written 1 GiB (in the 200 GiB used): 2 x 1 GiB - 1 GiB left.
	for i := range 150 {
		if err := l.noteUpper("p", fmt.Sprintf("1/w%d", i), gib); err != nil {
			t.Fatal(err)
		}
	}
	if booked, _ := l.sums(1, nil); booked != 150*gib {
		t.Fatalf("booked %d, want 150 GiB (Q x 1 GiB less the 1 GiB written)", booked)
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	if _, err := l.admit(ctx, "exec", "p", ""); err != nil {
		t.Fatalf("exec refused with 312 GiB free: %v", err)
	}
}

// SP-2: a reported size beyond the filesystem is refused and not recorded;
// sums saturate instead of wrapping.
func TestSpaceUpperReportBounded(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.defaultWorktree = 64 * mib
	l.fsSize = func(string, string) uint64 { return 1000 * mib }
	l.bookWorktree("p", "1/a")
	l.bookWorktree("p", "1/b")
	err := l.noteUpper("p", "1/a", 1<<63)
	if err == nil || !strings.Contains(err.Error(), "more than its filesystem holds") {
		t.Fatalf("2^63 accepted: %v", err)
	}
	if err := l.noteTrash("p", "1/a", 1<<63); err == nil {
		t.Fatal("trash of 2^63 accepted")
	}
	if r, basis := l.reservation("worktree", "p"); r != 64*mib || basis != "default" {
		t.Fatalf("next reservation %d (%s) after a refused report", r, basis)
	}
	if booked, _ := l.sums(1, nil); booked != 2*2*64*mib {
		t.Fatalf("booked %d after a refused report", booked)
	}
	// Even unclamped values never wrap the sum to less.
	l.live[99] = &spaceJob{id: 99, kind: "exec", dev: 1, reserve: 1 << 63}
	l.live[100] = &spaceJob{id: 100, kind: "exec", dev: 1, reserve: 1 << 63}
	if booked, _ := l.sums(1, nil); booked != math.MaxUint64 {
		t.Fatalf("sum of huge bookings wrapped to %d", booked)
	}
}

// SP-1: the write volume is shmem + anon, not page cache; only oom_kill
// fails a job.
func TestJobCgroupAccounting(t *testing.T) {
	stat := "anon 2097152\nfile 734003200\nkernel 1000\nshmem 1048576\nfile_mapped 0\n"
	if got := writtenBytes(stat); got != 3*mib {
		t.Fatalf("written %d, want shmem + anon = 3 MiB", got)
	}
	if ooms, kills := oomCounts("low 0\nhigh 0\nmax 881\noom 74\noom_kill 0\noom_group_kill 0\n"); ooms != 74 || kills != 0 {
		t.Fatalf("read oom=%d oom_kill=%d", ooms, kills)
	}
	if exceeded(0, 74, 0) {
		t.Fatal("a job that exited 0 with oom events and no kill counted as exceeded")
	}
	if !exceeded(1, 3, 0) || !exceeded(137, 0, 2) || exceeded(1, 0, 0) {
		t.Fatal("exceeded: a failed charge or a kill must name the reservation; a plain failure must not")
	}
}

// A measurement below the default never lowers the reservation under it.
func TestSpaceDefaultIsFloor(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.defaultReserve = 64 * mib
	j, _ := l.admit(context.Background(), "exec", "p", "")
	l.finish(j, 15*mib)
	if r, basis := l.reservation("exec", "p"); r != 64*mib || basis != "default" {
		t.Fatalf("after measuring 15 MiB the reservation is %d (%s), want the 64 MiB floor", r, basis)
	}
}

// Memory thresholds derive from the memory the daemon may use, not from the
// store's filesystem: a daemon under MemoryMax=8G with 7 GiB headroom on a
// 500 GiB store admits a job (the store's LOW of 16 GiB refused every one).
func TestSpaceMemoryThresholdsFromMemory(t *testing.T) {
	f := &fakeFS{free: 400 << 30, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.defaultReserve = 64 * mib
	l.measure = func() spaceSample {
		s := f.sample()
		s.FS[0].Size = 500 << 30
		s.MemHeadroom, s.MemSource, s.MemSize = 7<<30, "cgroup", 8<<30
		return s
	}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	go reclaimOnTrigger(ctx, l)
	if _, err := l.admit(ctx, "exec", "p", ""); err != nil {
		t.Fatalf("job refused under an 8 GiB cgroup with 7 GiB headroom: %v", err)
	}
	if th := l.measure().memory(); th.Low != 8<<30/10 || th.Critical != th.Low/2 {
		t.Fatalf("memory thresholds %+v, want LOW = 10 %% of 8 GiB", th)
	}
}

// A reservation never exceeds its ceiling (landing.max_reservation_bytes,
// 25 % of MemTotal): a measured or warm-tree number otherwise ratchets up.
func TestSpaceReservationCeiling(t *testing.T) {
	f := &fakeFS{free: 900 * mib, freeInodes: 90000}
	var order []string
	l := fakeLedger(f, 0, &order, map[string]int64{})
	l.defaultReserve = 64 * mib
	l.history["exec/p"] = []uint64{500 * mib}
	l.ceiling = func(kind, project string) (uint64, string) { return 100 * mib, "landing.max_reservation_bytes" }
	if r, basis := l.reservation("exec", "p"); r != 100*mib || basis != "measured, capped at landing.max_reservation_bytes" {
		t.Fatalf("reservation %d (%s), want the 100 MiB ceiling", r, basis)
	}
	l.warm = func(string, string) uint64 { return 300 * mib }
	delete(l.history, "exec/p")
	if r, _ := l.reservation("exec", "p"); r != 100*mib {
		t.Fatalf("warm-tree reservation %d, want the 100 MiB ceiling", r)
	}
	if c, why := reservationCeiling(&Config{}, "worktree", "p", 64<<30); c != 16<<30 || why != "25% of MemTotal" {
		t.Fatalf("host ceiling %d (%s), want 25%% of 64 GiB", c, why)
	}
}

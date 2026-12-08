package main

import (
	"context"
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
	return spaceSample{FS: []fsView{{Dev: 1, Paths: []string{"/fake"}, Size: 1000 * mib, Free: f.free, Inodes: 100000, FreeInodes: f.freeInodes}}}
}

func (f *fakeFS) add(n int64) {
	f.mu.Lock()
	f.free = uint64(int64(f.free) + n)
	f.mu.Unlock()
}

func fakeLedger(f *fakeFS, warm uint64, order *[]string, frees map[string]int64) *spaceLedger {
	l := newSpaceLedger()
	l.measure = f.sample
	l.devOf = func(string) uint64 { return 1 }
	l.warm = func(string, string) uint64 { return warm }
	l.consumers = func(fsView, bool) string { return "/fake/filler 900 bytes" }
	for _, name := range []string{"garbage", "caches", "dedup", "worktrees"} {
		l.steps = append(l.steps, reclaimStep{name, func(context.Context, map[string]bool) error {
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
	j1, err := l.admit(ctx, "exec", "p")
	if err != nil {
		t.Fatal(err)
	}
	j2, err := l.admit(ctx, "exec", "p")
	if err != nil {
		t.Fatal(err)
	}
	_, err = l.admit(ctx, "exec", "p")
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
	l.release(j1)
	l.release(j2)
	if _, err := l.admit(ctx, "exec", "p"); err != nil {
		t.Fatalf("after release (measured 0 bytes written) the job is refused: %v", err)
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
	if _, err := l.admit(ctx, "land", "p"); err != nil {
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
	_, err := l.admit(ctx, "worktree", "p")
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
	j, err := l.admit(ctx, "worktree", "p")
	if err != nil {
		t.Fatalf("10 mounts of 11 refused: %v", err)
	}
	_, err = l.admit(ctx, "worktree", "p")
	if err == nil || !strings.Contains(err.Error(), "10 FUSE mounts are mounted and 2 worktree creates") || !strings.Contains(err.Error(), "mount_max=11") {
		t.Fatalf("want a FUSE limit refusal, got %v", err)
	}
	if len(order) != 0 {
		t.Fatalf("reclaim ran for a mount limit: %v", order)
	}
	l.release(j)
	if _, err := l.admit(ctx, "exec", "p"); err != nil {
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

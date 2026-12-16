package engine

// Go-recorded admission cases for the folder create ledger (spaceloop_test.go
// scenarios): admit/refusal texts, reclaim step order, folderCreated/dropFolder
// bookings. Mapped into internal/engine by record_space_admission.py through
// go test -overlay; the repository tree is never edited.

import (
	"context"
	"fmt"
	"os"
	"strings"
	"testing"
)

func jobLine(label string, j *spaceJob) string {
	if j == nil {
		return label + "=none\n"
	}
	return fmt.Sprintf("%s=id:%d kind:%s project:%s key:%s reserve:%d basis:%s dev:%d created:%t booked:%d\n",
		label, j.id, j.kind, j.project, j.key, j.reserve, j.basis, j.dev, j.created, j.booked())
}

func errLine(label string, err error) string {
	if err == nil {
		return label + "=ok\n"
	}
	return label + "=" + err.Error() + "\n"
}

func sumsLine(label string, l *spaceLedger) string {
	booked, n := l.sums(1, nil)
	return fmt.Sprintf("%s=%d bytes/%d jobs\n", label, booked, n)
}

func TestSpaceAdmissionProbe(t *testing.T) {
	out := os.Getenv("SPACE_ADMISSION_OUT")
	if out == "" {
		t.Fatalf("SPACE_ADMISSION_OUT names the golden file to write")
	}
	var text strings.Builder

	// case=fuse_mount_limit (TestSpaceFuseMountLimit)
	{
		f := &fakeFS{free: 900 * mib, freeInodes: 90000}
		var order []string
		l := fakeLedger(f, 0, &order, map[string]int64{})
		l.measure = func() spaceSample {
			s := f.sample()
			s.FuseMounts, s.FuseMountMax = 10, 11
			return s
		}
		ctx := context.Background()
		j1, e1 := l.admit(ctx, "folder", "p", "a")
		j2, e2 := l.admit(ctx, "folder", "p", "a")
		l.folderCreated(j1, false)
		j3, e3 := l.admit(ctx, "job", "p", "")
		text.WriteString("case=fuse_mount_limit\n")
		text.WriteString(jobLine("admitted1", j1))
		text.WriteString(errLine("admitted1_err", e1))
		text.WriteString(jobLine("refused2", j2))
		text.WriteString(errLine("refused2_err", e2))
		text.WriteString("order=" + strings.Join(order, ",") + "\n")
		text.WriteString(jobLine("after_release", j3))
		text.WriteString(errLine("after_release_err", e3))
	}

	// case=reservation_refuses (TestSpaceReservationRefuses)
	{
		f := &fakeFS{free: 400 * mib, freeInodes: 90000}
		var order []string
		l := fakeLedger(f, 90*mib, &order, map[string]int64{})
		ctx, cancel := context.WithCancel(context.Background())
		go reclaimOnTrigger(ctx, l)
		j1, e1 := l.admit(ctx, "job", "p", "")
		j2, e2 := l.admit(ctx, "job", "p", "")
		j3, e3 := l.admit(ctx, "job", "p", "")
		text.WriteString("case=reservation_refuses\n")
		text.WriteString(jobLine("job1", j1))
		text.WriteString(errLine("job1_err", e1))
		text.WriteString(jobLine("job2", j2))
		text.WriteString(errLine("job2_err", e2))
		text.WriteString(jobLine("job3", j3))
		text.WriteString(errLine("job3_err", e3))
		text.WriteString("order=" + strings.Join(order, ",") + "\n")
		l.folderCreated(j1, false)
		l.folderCreated(j2, false)
		l.defaultReserve = 15 * mib
		j4, e4 := l.admit(ctx, "job", "p", "")
		text.WriteString(jobLine("after_release", j4))
		text.WriteString(errLine("after_release_err", e4))
		text.WriteString("order2=" + strings.Join(order, ",") + "\n")
		cancel()
	}

	// case=memory_admission (TestSpaceMemoryAdmission)
	{
		f := &fakeFS{free: 900 * mib, freeInodes: 90000}
		var order []string
		l := fakeLedger(f, 0, &order, map[string]int64{})
		l.defaultReserve = 64 * mib
		l.warm = func(string, string) uint64 { return 0 }
		headroom := uint64(300 * mib)
		psi := 0.0
		l.measure = func() spaceSample {
			s := f.sample()
			s.MemHeadroom, s.MemSource, s.PSIMem = headroom, "cgroup", psi
			return s
		}
		ctx, cancel := context.WithCancel(context.Background())
		go reclaimOnTrigger(ctx, l)
		j1, e1 := l.admit(ctx, "job", "p", "")
		j2, e2 := l.admit(ctx, "job", "p", "")
		j3, e3 := l.admit(ctx, "job", "p", "")
		text.WriteString("case=memory_admission\n")
		text.WriteString(jobLine("job1", j1))
		text.WriteString(errLine("job1_err", e1))
		text.WriteString(jobLine("job2", j2))
		text.WriteString(errLine("job2_err", e2))
		text.WriteString(jobLine("job3", j3))
		text.WriteString(errLine("job3_err", e3))
		headroom = 900 * mib
		psi = 35
		j4, e4 := l.admit(ctx, "job", "p", "")
		text.WriteString(jobLine("psi_job", j4))
		text.WriteString(errLine("psi_job_err", e4))
		text.WriteString("order=" + strings.Join(order, ",") + "\n")
		cancel()
	}

	// case=folder_lifetime (TestSpaceFolderLifetime)
	{
		f := &fakeFS{free: 900 * mib, freeInodes: 90000}
		var order []string
		l := fakeLedger(f, 0, &order, map[string]int64{})
		l.defaultReserve = 64 * mib
		ctx := context.Background()
		a, ea := l.admit(ctx, "folder", "p", "a")
		l.folderCreated(a, true)
		b, eb := l.admit(ctx, "folder", "p", "b")
		l.folderCreated(b, true)
		c, ec := l.admit(ctx, "folder", "p", "c")
		l.folderCreated(c, false)
		l.observe(f.sample())
		text.WriteString("case=folder_lifetime\n")
		text.WriteString(jobLine("a", a))
		text.WriteString(errLine("a_err", ea))
		text.WriteString(jobLine("b", b))
		text.WriteString(errLine("b_err", eb))
		text.WriteString(jobLine("c", c))
		text.WriteString(errLine("c_err", ec))
		text.WriteString(sumsLine("sums1", l))
		l.dropFolder("a")
		l.observe(f.sample())
		text.WriteString(sumsLine("sums2", l))
	}

	// case=user_quota (fits's user quota sentence, folder cap booking)
	{
		f := &fakeFS{free: 900 * mib, freeInodes: 90000}
		var order []string
		l := fakeLedger(f, 0, &order, map[string]int64{})
		l.folderCap = func(string) uint64 { return 100 * mib }
		l.measure = func() spaceSample {
			s := f.sample()
			s.FS[0].Size = 1000 * mib
			s.FS[0].Free = 50 * mib
			s.FS[0].Quota, s.FS[0].QuotaLimit, s.FS[0].QuotaUsed = true, 200*mib, 150*mib
			return s
		}
		ctx, cancel := context.WithCancel(context.Background())
		go reclaimOnTrigger(ctx, l)
		j, err := l.admit(ctx, "folder", "p", "a")
		text.WriteString("case=user_quota\n")
		text.WriteString(jobLine("job", j))
		text.WriteString(errLine("job_err", err))
		text.WriteString("order=" + strings.Join(order, ",") + "\n")
		cancel()
	}

	// case=admission_kind (spaceloop.go admissionKind and flagPairs)
	{
		argvs := [][]string{
			{"folder", "-op", "create", "-project", "p", "-id", "x"},
			{"folder", "-op", "create", "-json", "-project", "p", "-id", "x"},
			{"folder", "-project", "p", "-id", "x", "-op", "create"},
			{"folder", "-op", "release", "-id", "x"},
			{"folder", "-op", "create", "--", "-project", "p", "-id", "x"},
			{"status"},
		}
		text.WriteString("case=admission_kind\n")
		for i, argv := range argvs {
			flags := flagPairs(argv)
			text.WriteString(fmt.Sprintf("argv%d=kind:%s op:%s project:%s id:%s\n",
				i+1, admissionKind(argv), flags["op"], flags["project"], flags["id"]))
		}
	}

	if err := os.WriteFile(out, []byte(text.String()), 0o644); err != nil {
		t.Fatalf("write %s: %v", out, err)
	}
}

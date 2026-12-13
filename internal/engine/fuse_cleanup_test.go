package engine

// Every test that mounts fuse-overlayfs goes through testOwnFuse. A single
// fusermount3 -u returns EBUSY while any child still has the mount as its cwd
// (measured: exit 1, "Device or resource busy", mount and daemon still
// present). The old defer discarded that error, so the daemon — started in
// its own session — outlived the test. Cleanup is LIFO: register this after
// t.TempDir so the unmount runs before TempDir's RemoveAll, which cannot
// remove a mounted directory.

import (
	"bytes"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"syscall"
	"time"
)

type fuseHeld struct {
	mnt string
	pid int
}

var fuseHeldState struct {
	mu    sync.Mutex
	roots []string
	held  []fuseHeld
}

func init() {
	startFolderFuse = testTrackedFuse
}

// testOwnFuse is the one mount owner mounting tests use. Call it with the
// directory t.TempDir just returned, before anything mounts under it.
func testOwnFuse(t testingT, root string) {
	t.Helper()
	root = filepath.Clean(root)
	fuseHeldState.mu.Lock()
	fuseHeldState.roots = append(fuseHeldState.roots, root)
	fuseHeldState.mu.Unlock()
	t.Cleanup(func() {
		if err := releaseFuseUnder(root); err != nil {
			t.Errorf("testOwnFuse %s: %s", root, err)
		}
	})
}

// testingT is the part of *testing.T the helper uses, so the cleanup
// registration stays next to the mount it owns.
type testingT interface {
	Helper()
	Cleanup(func())
	Errorf(string, ...any)
	Fatalf(string, ...any)
}

// testFuseMount starts one fuse-overlayfs and registers the same cleanup as
// testOwnFuse on the mount's parent. The parent must already be a TempDir
// (or a directory under one that testOwnFuse was given): Cleanup registered
// here runs before that TempDir's RemoveAll only if this call is after it.
func testFuseMount(t testingT, bin, opts, mnt string) {
	t.Helper()
	testOwnFuse(t, filepath.Dir(mnt))
	if err := testTrackedFuse(bin, opts, mnt); err != nil {
		t.Fatalf("testFuseMount %s: %v", mnt, err)
	}
}

// testTrackedFuse is the test replacement for startFolderFuseDaemon. -f keeps
// the process we Start as the daemon, so the PID we wait for is that process
// and not the short-lived parent a daemonizing start reparents away.
func testTrackedFuse(bin, opts, target string) error {
	cmd := exec.Command(bin, "-f", "-o", opts, target)
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	cmd.Env = scrubEnv(os.Environ())
	var out syncBuf
	cmd.Stdout = &out
	cmd.Stderr = &out
	if err := cmd.Start(); err != nil {
		return err
	}
	pid := cmd.Process.Pid
	fuseHeldState.mu.Lock()
	fuseHeldState.held = append(fuseHeldState.held, fuseHeld{mnt: target, pid: pid})
	fuseHeldState.mu.Unlock()
	go func() { _ = cmd.Wait() }()
	deadline := time.Now().Add(2 * time.Second)
	for {
		if mountPresent(target) {
			return nil
		}
		if !pidAlive(pid) {
			return fmt.Errorf("fuse-overlayfs pid %d exited before %s mounted: %s", pid, target, strings.TrimSpace(out.String()))
		}
		if time.Now().After(deadline) {
			_ = syscall.Kill(pid, syscall.SIGTERM)
			return fmt.Errorf("fuse-overlayfs pid %d did not mount %s within 2s: %s", pid, target, strings.TrimSpace(out.String()))
		}
		time.Sleep(10 * time.Millisecond)
	}
}

type syncBuf struct {
	mu sync.Mutex
	b  bytes.Buffer
}

func (s *syncBuf) Write(p []byte) (int, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.b.Write(p)
}

func (s *syncBuf) String() string {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.b.String()
}

// releaseFuseUnder unmounts every mount under root and waits for the daemon
// PIDs this process started there. fusermount3 -u is retried only while it
// reports the mount busy; a missing mtab entry means it is already gone.
func releaseFuseUnder(root string) error {
	root = filepath.Clean(root)
	held := takeHeld(root)
	seen := map[string]bool{}
	var mnts []string
	for _, m := range append(mountsUnder(root), heldMnts(held)...) {
		m = filepath.Clean(m)
		if seen[m] {
			continue
		}
		seen[m] = true
		mnts = append(mnts, m)
	}
	sort.Slice(mnts, func(i, j int) bool { return len(mnts[i]) > len(mnts[j]) })
	var errs []string
	for _, m := range mnts {
		if err := unmountRetry(m); err != nil {
			errs = append(errs, err.Error())
		}
	}
	for _, h := range held {
		if err := waitDaemon(h.pid, h.mnt); err != nil {
			errs = append(errs, err.Error())
		}
	}
	if len(errs) > 0 {
		return fmt.Errorf("%s", strings.Join(errs, "; "))
	}
	return nil
}

func heldMnts(held []fuseHeld) []string {
	out := make([]string, len(held))
	for i, h := range held {
		out[i] = h.mnt
	}
	return out
}

func takeHeld(root string) []fuseHeld {
	fuseHeldState.mu.Lock()
	defer fuseHeldState.mu.Unlock()
	var keep, taken []fuseHeld
	for _, h := range fuseHeldState.held {
		if h.mnt == root || strings.HasPrefix(h.mnt, root+string(os.PathSeparator)) {
			taken = append(taken, h)
			continue
		}
		keep = append(keep, h)
	}
	fuseHeldState.held = keep
	return taken
}

func unmountRetry(mnt string) error {
	var last error
	for i := 0; i < 40; i++ {
		out, err := exec.Command("fusermount3", "-u", mnt).CombinedOutput()
		if err == nil {
			return nil
		}
		msg := strings.TrimSpace(string(out))
		last = fmt.Errorf("fusermount3 -u %s: %w: %s", mnt, err, msg)
		if strings.Contains(msg, "not found in /etc/mtab") || strings.Contains(msg, "not mounted") || strings.Contains(msg, "No such file or directory") {
			return nil
		}
		if !strings.Contains(msg, "busy") {
			return last
		}
		time.Sleep(50 * time.Millisecond)
	}
	return last
}

func waitDaemon(pid int, mnt string) error {
	deadline := time.Now().Add(2 * time.Second)
	for {
		if !pidAlive(pid) {
			return nil
		}
		if time.Now().After(deadline) {
			return fmt.Errorf("fuse daemon pid %d for %s still alive after unmount", pid, mnt)
		}
		time.Sleep(10 * time.Millisecond)
	}
}

func pidAlive(pid int) bool {
	err := syscall.Kill(pid, 0)
	return err == nil || err != syscall.ESRCH
}

func mountPresent(target string) bool {
	target = filepath.Clean(target)
	for _, m := range mountsUnder(target) {
		if m == target {
			return true
		}
	}
	return false
}

func mountsUnder(root string) []string {
	data, err := os.ReadFile("/proc/self/mountinfo")
	if err != nil {
		return nil
	}
	root = filepath.Clean(root)
	var out []string
	for _, line := range strings.Split(string(data), "\n") {
		mnt, ok := mountinfoTarget(line)
		if !ok {
			continue
		}
		if mnt == root || strings.HasPrefix(mnt, root+string(os.PathSeparator)) {
			out = append(out, mnt)
		}
	}
	return out
}

// mountinfoTarget is field 5 of a /proc/self/mountinfo line (proc_pid_mountinfo(5)),
// with the kernel's octal escapes undone. The optional fields end at " - ".
func mountinfoTarget(line string) (string, bool) {
	fields := strings.Fields(line)
	if len(fields) < 5 {
		return "", false
	}
	return unescapeMountinfo(fields[4]), true
}

// testFuseLeftovers is what TestMain checks after every test's Cleanup has
// run. A mount still listed under a directory a test registered is a leak:
// the helper did not unmount it, or a test mounted without the helper.
func testFuseLeftovers() []string {
	fuseHeldState.mu.Lock()
	roots := append([]string(nil), fuseHeldState.roots...)
	held := append([]fuseHeld(nil), fuseHeldState.held...)
	fuseHeldState.mu.Unlock()
	seen := map[string]bool{}
	var left []string
	add := func(m string) {
		m = filepath.Clean(m)
		if m == "" || seen[m] || !mountPresent(m) {
			return
		}
		seen[m] = true
		left = append(left, m)
	}
	for _, root := range roots {
		for _, m := range mountsUnder(root) {
			add(m)
		}
	}
	for _, h := range held {
		add(h.mnt)
		if pidAlive(h.pid) && !seen["pid:"+h.mnt] {
			left = append(left, fmt.Sprintf("daemon pid %d still alive for %s", h.pid, h.mnt))
		}
	}
	sort.Strings(left)
	return left
}

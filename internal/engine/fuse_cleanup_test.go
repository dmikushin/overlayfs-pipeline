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
	"runtime"
	"sort"
	"strings"
	"sync"
	"syscall"
	"testing"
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

// fuseHoldUntilKilled mounts through testTrackedFuse and waits until SIGKILL.
// ENGINE_FUSE_BIN, ENGINE_FUSE_LOWER, ENGINE_FUSE_MNT and ENGINE_FUSE_READY
// name the pinned fork, the lower dir, the mountpoint and the file that
// receives "pid=<daemon>\nmnt=<mount>\n" once the mount is up. TestMain calls
// it; a driver outside this process kills it.
func fuseHoldUntilKilled() {
	bin := os.Getenv("ENGINE_FUSE_BIN")
	lower := os.Getenv("ENGINE_FUSE_LOWER")
	mnt := os.Getenv("ENGINE_FUSE_MNT")
	ready := os.Getenv("ENGINE_FUSE_READY")
	if bin == "" || lower == "" || mnt == "" || ready == "" {
		fmt.Fprintf(os.Stderr, "fuseHoldUntilKilled: ENGINE_FUSE_BIN/LOWER/MNT/READY must all be set\n")
		os.Exit(2)
	}
	if err := testTrackedFuse(bin, "lowerdir="+lower, mnt); err != nil {
		fmt.Fprintf(os.Stderr, "fuseHoldUntilKilled: %v\n", err)
		os.Exit(1)
	}
	fuseHeldState.mu.Lock()
	var pid int
	for _, h := range fuseHeldState.held {
		if h.mnt == mnt {
			pid = h.pid
		}
	}
	fuseHeldState.mu.Unlock()
	if pid == 0 {
		fmt.Fprintf(os.Stderr, "fuseHoldUntilKilled: mount %s came up with no tracked pid\n", mnt)
		os.Exit(1)
	}
	if err := os.WriteFile(ready, []byte(fmt.Sprintf("pid=%d\nmnt=%s\n", pid, mnt)), 0o644); err != nil {
		fmt.Fprintf(os.Stderr, "fuseHoldUntilKilled: ready file: %v\n", err)
		os.Exit(1)
	}
	select {}
}

type fuseStartReq struct {
	cmd *exec.Cmd
	err chan error
}

var (
	fuseStarterOnce sync.Once
	fuseStarterCh   chan fuseStartReq
)

// startFuseOnLockedThread forks from one OS thread that lives until this
// process exits. See testTrackedFuse for the measurement that required it.
func startFuseOnLockedThread(cmd *exec.Cmd) error {
	fuseStarterOnce.Do(func() {
		fuseStarterCh = make(chan fuseStartReq)
		go func() {
			runtime.LockOSThread()
			for req := range fuseStarterCh {
				req.err <- req.cmd.Start()
			}
		}()
	})
	errCh := make(chan error, 1)
	fuseStarterCh <- fuseStartReq{cmd: cmd, err: errCh}
	return <-errCh
}

// testTrackedFuse is the test replacement for startFolderFuseDaemon. -f keeps
// the process we Start as the daemon, so the PID we wait for is that process
// and not the short-lived parent a daemonizing start reparents away.
func testTrackedFuse(bin, opts, target string) error {
	cmd := exec.Command(bin, "-f", "-o", opts, target)
	// -f keeps this process as the daemon (a daemonizing start would reparent
	// the grandchild to init, and PR_SET_PDEATHSIG would not follow it).
	// Pdeathsig is delivered when the OS thread that forked exits. On
	// 7.2.2 a non-main thread exiting did not deliver it while the process
	// lived (measured: thread_gone=true, child_alive=true), and SIGKILL of
	// the process did. The starter thread is locked and never returns so a
	// kernel that does signal on thread exit cannot kill a daemon mid-test,
	// and so the thread that forked is one that dies with this process.
	//
	// A private mount namespace was measured and not adopted. unshare --mount
	// alone is EPERM (no host CAP_SYS_ADMIN). unshare --user --map-current-user
	// --mount drops supplementary groups, and fuse-overlayfs then fails
	// fusermount3 with EPERM; giving the child ambient CAP_SYS_ADMIN makes
	// mount(2) succeed and hides the mount from the host, but the package is
	// not green there: fusermount3 -u returns EINVAL (TestRechainSafepathShapes)
	// and setfacl returns EINVAL (TestOverlayPrepareReportsAndMakesTheStoreDirs).
	// Log: ~/scratch/overlayfs-pipeline/swarm/r12/ns-eval.log. A daemon death
	// therefore still leaves a stale host mount until fusermount3 -u.
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true, Pdeathsig: syscall.SIGKILL}
	cmd.Env = scrubEnv(os.Environ())
	var out syncBuf
	cmd.Stdout = &out
	cmd.Stderr = &out
	if err := startFuseOnLockedThread(cmd); err != nil {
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

// TestFuseDaemonDiesOnSIGKILL is the SIGKILL leak: go test's timeout kills
// the test process, t.Cleanup does not run, and a daemon in its own session
// used to keep the mount. The child is this test binary, holding one mount
// started by testTrackedFuse.
func TestFuseDaemonDiesOnSIGKILL(t *testing.T) {
	fov := testFuseOverlayfs(t)
	base := t.TempDir()
	lower := filepath.Join(base, "lower")
	mnt := filepath.Join(base, "mnt")
	ready := filepath.Join(base, "ready")
	for _, d := range []string{lower, mnt} {
		if err := os.MkdirAll(d, 0o700); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.WriteFile(filepath.Join(lower, "f"), []byte("x\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	self, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	cmd := exec.Command(self, "-test.run=^$")
	cmd.Env = append(os.Environ(),
		"ENGINE_FUSE_HOLD=direct",
		"BS_TEST_MEMORY_CAPPED=1",
		"ENGINE_FUSE_BIN="+fov,
		"ENGINE_FUSE_LOWER="+lower,
		"ENGINE_FUSE_MNT="+mnt,
		"ENGINE_FUSE_READY="+ready,
	)
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		if cmd.Process != nil && pidAlive(cmd.Process.Pid) {
			_ = syscall.Kill(cmd.Process.Pid, syscall.SIGKILL)
		}
		if mountPresent(mnt) {
			out, uerr := exec.Command("fusermount3", "-u", mnt).CombinedOutput()
			if uerr != nil && mountPresent(mnt) {
				t.Errorf("cleanup fusermount3 -u %s: %v: %s", mnt, uerr, strings.TrimSpace(string(out)))
			}
		}
	})
	deadline := time.Now().Add(2 * time.Second)
	var daemon int
	for {
		data, rerr := os.ReadFile(ready)
		if rerr == nil {
			for _, line := range strings.Split(string(data), "\n") {
				if n, scanErr := fmt.Sscanf(line, "pid=%d", &daemon); n == 1 && scanErr == nil {
					break
				}
			}
			if daemon != 0 {
				break
			}
		}
		if !pidAlive(cmd.Process.Pid) {
			t.Fatalf("hold process exited before ready: %s", strings.TrimSpace(stderr.String()))
		}
		if time.Now().After(deadline) {
			t.Fatalf("hold process did not mount within 2s: %s", strings.TrimSpace(stderr.String()))
		}
		time.Sleep(10 * time.Millisecond)
	}
	if !pidAlive(daemon) {
		t.Fatalf("daemon %d was not alive before SIGKILL", daemon)
	}
	if !mountPresent(mnt) {
		t.Fatalf("mount %s was not present before SIGKILL", mnt)
	}
	if err := syscall.Kill(cmd.Process.Pid, syscall.SIGKILL); err != nil {
		t.Fatal(err)
	}
	deadline = time.Now().Add(2 * time.Second)
	for pidAlive(daemon) {
		if time.Now().After(deadline) {
			t.Fatalf("fuse daemon %d still alive after SIGKILL of test process %d", daemon, cmd.Process.Pid)
		}
		time.Sleep(10 * time.Millisecond)
	}
	if mountPresent(mnt) {
		t.Logf("mount %s still present after daemon death (stale until unmount; mount namespace did not hide it)", mnt)
	}
}

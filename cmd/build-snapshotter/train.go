package main

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sort"
	"strings"
	"sync"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// A landing train is a speculative merge queue in the manner of Mergify's
// merge queue with speculative checks. Landings on one train take tickets in
// arrival order. The first speculation_depth of them verify at the same time,
// each on top of the candidate of the landing in front of it, so landing k
// verifies tip+1+...+k. Publication stays strictly in ticket order and each
// one is a fast-forward of the ref from the candidate in front.
//
// When a landing in front is rejected or rebuilt, its candidate stops being
// the base of the landings behind it: they cancel their verification and
// rebuild on the new candidate in front, without the rejected change. A
// verdict reached on a speculative base is therefore tentative. Failure (or
// "nothing to land") becomes final only once every landing in front has
// published and the ref tip is still this landing's base; until then the
// landing is transparent: its ticket advertises its base as its candidate, so
// the landings behind rebuild without it at once.
//
// The train knows nothing about Git. It runs the command given after `--`
// once per phase, with the phase in $BUILD_SNAPSHOTTER_PHASE and its operands
// in $BUILD_SNAPSHOTTER_BASE and $BUILD_SNAPSHOTTER_CANDIDATE:
//
//	tip      print the current tip of the published ref
//	prepare  print "CANDIDATE SNAPSHOT": the change applied to BASE and the
//	         snapshot verify commits for it; print nothing when BASE already
//	         contains the change; fail when it does not apply. A failure
//	         is final with its status and never a verdict (no rejection kept).
//	verify   build CANDIDATE and commit SNAPSHOT. Exit 0 verifies it; exit 79
//	         (exitRejected) is the verdict of the project's own check and
//	         rejects it; any other status is a failure of the
//	         infrastructure around that check (no snapshot, plugin, lock,
//	         admission), which judges nothing: no rejection is kept, the
//	         landing gives its ticket up with exit 75 and the cause.
//	         Exit 80 (exitNoHook): BASE has no verify hook to judge the
//	         change with (the hook run is always BASE's, never the
//	         candidate's); final, never a verdict, no rejection kept.
//	         Cancelled with SIGTERM when BASE is invalidated.
//	publish  compare-and-swap the ref from BASE to CANDIDATE; exit 75 when
//	         the ref is no longer BASE (the landing is rebuilt; only this
//	         status rebuilds); exit 78 when the update failed with the ref
//	         unmoved (retried); any other status is final, unchanged
//	discard  reclaim the SNAPSHOT of an unpublished CANDIDATE
//
// The train holds a shared lease on SNAPSHOT from prepare until it exits, so
// maintenance keeps a verified candidate that is waiting for its turn.
const (
	phaseEnv     = "BUILD_SNAPSHOTTER_PHASE"
	baseEnv      = "BUILD_SNAPSHOTTER_BASE"
	candidateEnv = "BUILD_SNAPSHOTTER_CANDIDATE"
	trainPoll    = 50 * time.Millisecond
	trainPrefix  = "train-"
	// exitRejected is the verify phase's only verdict status: the project's
	// verify check ran and rejected the candidate.
	exitRejected = 79
	// exitNoHook: the published line at the base has no verify hook; the
	// candidate's own hook is never run in its place.
	exitNoHook = 80
	trainSuffix  = ".queue"
)

func trainQueue(cfg *Config, name string) ticketQueue {
	return ticketQueue{filepath.Join(cfg.lockDir(), trainPrefix+name+trainSuffix), trainPrefix + name + trainSuffix + ".lock", "train " + name}
}

// trainNames lists the trains that have a queue directory, for status.
func trainNames(cfg *Config) ([]string, error) {
	entries, err := os.ReadDir(cfg.lockDir())
	if err != nil {
		return nil, err
	}
	var names []string
	for _, entry := range entries {
		rest, ok := strings.CutPrefix(entry.Name(), trainPrefix)
		if name, ok2 := strings.CutSuffix(rest, trainSuffix); ok && ok2 && entry.IsDir() {
			names = append(names, name)
		}
	}
	return names, nil
}

// position is a landing's view of the queue in front of it.
type position struct {
	ahead int    // live landings in front
	pred  string // candidate advertised by the landing directly in front; "" while it has none
	first uint64 // ticket at the front of the queue, when ahead > 0
}

func (p position) head() bool { return p.ahead == 0 }

type lander struct {
	ctx     context.Context
	cfg     *Config
	q       ticketQueue
	t       *heldTicket
	command []string
	log     *slog.Logger
	name    string // the train's (project's) name
	// verifyOutput keeps the last bytes of the latest verification's output.
	verifyOutput *tailBuffer
}

// trainClosed is the refusal of a closed train (exit 75).
func trainClosed(name string) error {
	return refusal{fmt.Errorf("train %s is closed: the project is down", name)}
}

func (l *lander) observe() (position, error) {
	// A closed train (down) admits no new landing (land), but never cancels
	// one already in it: down drains the train, each landing ends on its own
	// merits.
	var p position
	err := l.q.withLock(l.cfg, func() error {
		live, err := l.q.scan()
		for _, other := range live {
			if other.seq >= l.t.seq {
				break
			}
			if p.ahead == 0 {
				p.first = other.seq
			}
			p.ahead++
			p.pred = ""
			if fields := strings.Fields(other.data); len(fields) == 2 {
				p.pred = fields[1]
			}
		}
		return err
	})
	return p, err
}

// advertise publishes this landing's base and candidate to the landing
// behind; an empty record means it has none yet.
func (l *lander) advertise(base, candidate string) error {
	record := ""
	if candidate != "" {
		record = base + " " + candidate + "\n"
	}
	return l.q.write(l.cfg, l.t, record)
}

func (l *lander) phaseCmd(phase, base, candidate string, stdout io.Writer) *exec.Cmd {
	return l.phaseCmdStderr(phase, base, candidate, stdout, os.Stderr)
}

// phaseCmdStderr is phaseCmd with the phase's stderr to the given writer: the
// train captures it for the prepare phase, so a refusal built from the
// adapter's own words reaches the client deterministically instead of racing
// the inherited stderr (I2).
func (l *lander) phaseCmdStderr(phase, base, candidate string, stdout, stderr io.Writer) *exec.Cmd {
	cmd := exec.Command(l.command[0], l.command[1:]...)
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true} // see TestSpawnsLeadSessions
	cmd.Env = append(os.Environ(), phaseEnv+"="+phase, baseEnv+"="+base, candidateEnv+"="+candidate)
	cmd.Stdout, cmd.Stderr = stdout, stderr
	return cmd
}

// output runs a short phase and returns its trimmed standard output.
func (l *lander) output(phase, base, candidate string) (string, error) {
	var out bytes.Buffer
	cmd := l.phaseCmd(phase, base, candidate, &out)
	if err := cmd.Run(); err != nil {
		return "", fmt.Errorf("train phase %s (base %s candidate %s): %w", phase, base, candidate, err)
	}
	return strings.TrimSpace(out.String()), nil
}

// outputWithStderr runs a short phase and returns its trimmed standard output
// and its standard error: a phase that fails names its own cause in both, and
// the refusal that reaches the client must carry the adapter's words, not only
// the exit status (I2: every refusal names the component, the operation and
// the confirmed cause).
func (l *lander) outputWithStderr(phase, base, candidate string) (string, string, error) {
	var out, errbuf bytes.Buffer
	cmd := l.phaseCmdStderr(phase, base, candidate, &out, &errbuf)
	if err := cmd.Run(); err != nil {
		return "", strings.TrimSpace(errbuf.String()), fmt.Errorf("train phase %s (base %s candidate %s): %w", phase, base, candidate, err)
	}
	return strings.TrimSpace(out.String()), strings.TrimSpace(errbuf.String()), nil
}

// waitUntil polls the queue until ready says so. publication_wait_seconds
// bounds the wait; the refusal exits 75 and names the front of the queue.
func (l *lander) waitUntil(what string, ready func(position) (bool, error)) (position, error) {
	deadline := time.Now().Add(l.cfg.publicationWait())
	for {
		p, err := l.observe()
		if err != nil {
			return p, err
		}
		if done, err := ready(p); err != nil || done {
			return p, err
		}
		if err := l.ctx.Err(); err != nil {
			return p, err
		}
		if time.Now().After(deadline) {
			return p, refusal{fmt.Errorf("%s queue saturated: waited %s (publication_wait_seconds) for %s with %d landings ahead; the front ticket is held by pids %s", l.q.what, l.cfg.publicationWait(), what, p.ahead, l.q.holders(p.first))}
		}
		// Landings far behind the speculation window poll slowly: with a
		// hundred landings queued, every scan takes the queue lock.
		time.Sleep(trainPoll * time.Duration(max(1, p.ahead-l.cfg.SpeculationDepth+1)))
	}
}

// settle waits until base is decided: invalid as soon as the landing in front
// advertises another candidate, valid once nothing is in front and the ref
// tip is base.
func (l *lander) settle(base string) (bool, error) {
	valid := false
	_, err := l.waitUntil("the landings in front to publish", func(p position) (bool, error) {
		if !p.head() {
			return p.pred != base, nil
		}
		tip, err := l.output("tip", "", "")
		valid = err == nil && tip == base
		return true, err
	})
	return valid, err
}

// verify runs the verify phase and cancels it (SIGTERM, then SIGKILL after
// cleanup_timeout_seconds) as soon as the landing in front stops advertising
// base. invalidated reports that cancellation.
func (l *lander) verify(base, candidate string) (invalidated bool, err error) {
	testPause("train-before-verify")
	cmd := l.phaseCmd("verify", base, candidate, os.Stdout)
	// Its output also goes into a bounded buffer: a rejected candidate's
	// output is kept server-side (keepRejection), as the client may have
	// shown it to nobody.
	l.verifyOutput = newTailBuffer(l.cfg.verifyLogMaxBytes())
	cmd.Stdout = io.MultiWriter(cmd.Stdout, l.verifyOutput)
	cmd.Stderr = io.MultiWriter(cmd.Stderr, l.verifyOutput)
	// The verification dies with the train process, so a killed train does
	// not leave a build running for a ticket nobody holds.
	cmd.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGTERM, Setsid: true}
	started, done := make(chan error, 1), make(chan error, 1)
	go func() {
		// Pdeathsig fires when the creating OS thread exits; keep it until
		// the child is reaped.
		runtime.LockOSThread()
		defer runtime.UnlockOSThread()
		if err := cmd.Start(); err != nil {
			started <- err
			return
		}
		started <- nil
		done <- cmd.Wait()
	}()
	if err := <-started; err != nil {
		return false, fmt.Errorf("train phase verify: %w", err)
	}
	stop := func() {
		_ = cmd.Process.Signal(syscall.SIGTERM)
		select {
		case <-done:
		case <-time.After(l.cfg.cleanupTimeout()):
			l.log.Warn("verification ignored SIGTERM; killing it", "pid", cmd.Process.Pid, "candidate", candidate)
			_ = cmd.Process.Kill()
			<-done
		}
	}
	ticker := time.NewTicker(trainPoll)
	defer ticker.Stop()
	tipChecked := false
	for {
		select {
		case err := <-done:
			return false, err
		case <-l.ctx.Done():
			stop()
			return false, l.ctx.Err()
		case <-ticker.C:
			p, err := l.observe()
			if err != nil {
				stop()
				return false, err
			}
			if !p.head() && p.pred != base {
				l.log.Info("build cancelled (base invalidated by the landing in front)", "base", base, "candidate", candidate, "front", p.pred)
				stop()
				return true, nil
			}
			// Once nothing is in front, the tip decides: the last landing in
			// front either published base or left without publishing it.
			if p.head() && !tipChecked {
				tipChecked = true
				tip, err := l.output("tip", "", "")
				if err != nil {
					stop()
					return false, err
				}
				if tip != base {
					l.log.Info("build cancelled (base invalidated: it is not the tip after the landings in front left)", "base", base, "candidate", candidate, "tip", tip)
					stop()
					return true, nil
				}
			}
		}
	}
}

// land runs one change through the train. The final status is the status of
// the decisive phase: prepare or verify on a valid base, or publish.
func land(ctx context.Context, cfg *Config, name string, command []string) error {
	closed := filepath.Join(cfg.lockDir(), trainPrefix+name+".closed")
	if _, err := os.Stat(closed); err == nil {
		return trainClosed(name)
	}
	// A landing admitted here may enqueue after down found the train empty
	// and marked the project down: its publication is then refused (exit 75).
	testPause("train-before-enqueue")
	q := trainQueue(cfg, name)
	t, err := q.enqueue(cfg)
	if err != nil {
		return err
	}
	defer t.release()
	l := &lander{ctx: ctx, cfg: cfg, q: q, t: t, command: command, log: logger.With("train", name, "ticket", t.seq), name: name}

	// The candidate snapshot of the current attempt, its pin, and whether it
	// was published; an unpublished one is discarded on every exit path.
	var snapshot, candidate string
	var pin *os.File
	published := false
	drop := func() {
		if pin != nil {
			pin.Close()
			pin = nil
		}
		if snapshot != "" && !published {
			if _, err := l.output("discard", "", candidate); err != nil {
				l.log.Warn("could not discard unpublished candidate; the next sweep reclaims it once unpinned", "snapshot", snapshot, "error", err)
			}
		}
		snapshot, candidate = "", ""
	}
	defer drop()

	moved := 0
	for attempt := 1; ; attempt++ {
		// Every rebuild (the line moved out of band, or a landing in front was
		// rejected) is bounded: a landing that cannot settle gives its ticket
		// up instead of holding it forever.
		if attempt > cfg.MaxAttempts {
			return refusal{fmt.Errorf("%s: gave up after %d attempts (max_attempts=%d); land again", l.q.what, attempt-1, cfg.MaxAttempts)}
		}
		p, err := l.waitUntil("a speculation slot", func(p position) (bool, error) {
			return p.ahead < cfg.SpeculationDepth && (p.head() || p.pred != ""), nil
		})
		if err != nil {
			return err
		}
		base := p.pred
		if p.head() {
			if base, err = l.output("tip", "", ""); err != nil {
				return err
			}
			if base == "" {
				return errors.New("train: the tip phase printed nothing")
			}
		}
		l.log.Info("attempt", "n", attempt, "base", base, "ahead", p.ahead)
		// A failed prepare (the change does not apply to base, or the
		// adapter failed) is never a verdict of the project's check. Its
		// stderr is captured too: the adapter's refusal (its conflicting
		// paths, its own cause) is what the client must read, not the exit
		// status alone (I2).
		out, prepareErr, unprepared := l.outputWithStderr("prepare", base, "")
		var verdict error
		candidate = base // transparent until a candidate verifies
		if unprepared == nil && out != "" {
			fields := strings.Fields(out)
			if len(fields) != 2 {
				return fmt.Errorf("train: prepare printed %q; expected \"CANDIDATE SNAPSHOT\"", out)
			}
			candidate, snapshot = fields[0], fields[1]
			if err := checkName("snapshot name", snapshot); err != nil {
				return err
			}
			if pin, err = acquireLease(cfg, snapshot, unix.LOCK_SH); err != nil {
				return err
			}
		}
		if err := l.advertise(base, candidate); err != nil {
			return err
		}
		var broken error // the verify phase failed without a verdict
		var nohook error // the base has no verify hook to judge with
		if snapshot != "" {
			invalidated, err := l.verify(base, candidate)
			if err != nil && l.ctx.Err() != nil {
				return err
			}
			if invalidated {
				// Withdraw the candidate before discarding it, so nobody behind
				// picks its snapshot as a build base in between.
				if err := l.advertise("", ""); err != nil {
					return err
				}
				drop()
				continue
			}
			var exit *exec.ExitError
			if errors.As(err, &exit) && exit.ExitCode() == exitRejected {
				verdict = fmt.Errorf("candidate %s rejected by the project's verify check (see its verdict line)", candidate)
			} else if errors.As(err, &exit) && exit.ExitCode() == exitNoHook {
				nohook = fmt.Errorf("candidate %s refused: the published line at its base %s has no verify hook %s to judge it with (see the adapter's message above); not a verdict", candidate, base, os.Getenv("OVERLAY_LAND_VERIFY"))
			} else if err != nil {
				broken = err
			}
			if verdict != nil || broken != nil || nohook != nil {
				// Tentatively rejected or not verifiable now: the landings
				// behind rebuild without it.
				if err := l.advertise(base, base); err != nil {
					return err
				}
			}
		}
		valid, err := l.settle(base)
		if err != nil {
			return err
		}
		if !valid {
			l.log.Info("base is no longer the tip or the candidate in front; rebuilding", "base", base)
			if err := l.advertise("", ""); err != nil {
				return err
			}
			drop()
			continue
		}
		if unprepared != nil {
			// The refusal carries the adapter's own words (its conflict
			// text and paths) after the confirmed cause, so the client reads
			// what the change did not apply to, not a bare exit status. The
			// adapter's words go to the log record too, not only to the
			// returned error: the request's process may end before the client
			// reads its stderr (the transcript's delivery races the end), and
			// the refusal must be in the audit log whatever happened (I2).
			msg := fmt.Errorf("%w; the change was not verified (not a verdict of the project's verify check)", unprepared)
			if prepareErr != "" {
				msg = fmt.Errorf("%w; adapter overlay-land.sh phase prepare refused: %s", msg, prepareErr)
			}
			l.log.Warn("prepare failed; not a verdict", "base", base, "error", unprepared, "adapter", prepareErr)
			return msg
		}
		if nohook != nil {
			executed, proposed := verifyHooks(base, candidate)
			l.log.Warn("refused: no verify hook at the base", "base", base, "candidate", candidate, "verify_hook", executed, "verify_hook_proposed", proposed)
			return nohook
		}
		if broken != nil {
			// Not a verdict on the change: no rejection is kept, the ticket
			// is given up (the landings behind already rebuild without it).
			l.log.Warn("verify phase failed in the infrastructure, not in the project's check; no verdict", "base", base, "candidate", candidate, "error", broken)
			return refusal{fmt.Errorf("train phase verify (base %s candidate %s) failed without a verdict of the project's verify check: %w; not a verdict on the change (see the cause above); land again", base, candidate, broken)}
		}
		if verdict != nil {
			kept, kerr := l.keepRejection(base, candidate, verdict)
			if kerr != nil {
				l.log.Error("keeping the rejected candidate's output failed", "error", kerr)
			}
			// verify_last_line: the verify's own last word, so explain names
			// the cause without the kept file.
			executed, proposed := verifyHooks(base, candidate)
			l.log.Warn("rejected", "base", base, "candidate", candidate, "error", verdict, "verify_log", kept, "verify_last_line", l.verifyLastLine(), "verify_hook", executed, "verify_hook_proposed", proposed)
			if kept != "" {
				return fmt.Errorf("%w; verify output kept in %s", verdict, kept)
			}
			return verdict
		}
		if snapshot == "" {
			// The adapter said whether the containing commit is the published
			// tip or only a train candidate; recite its words (I2).
			if prepareErr != "" {
				l.log.Info("nothing to land", "tip", base, "adapter", prepareErr)
			} else {
				l.log.Info("nothing to land: the tip already contains the change", "tip", base)
			}
			return nil
		}
		testPause("train-before-publish")
		testStep("train-publish")
		err = l.publish(base, candidate)
		if err != nil {
			var exit *exec.ExitError
			if errors.As(err, &exit) && exit.ExitCode() == exitTempfail {
				// The ref moved out of band between settle and the CAS; the
				// rebuild waits longer each time it happens.
				moved++
				backoff := min(100*time.Millisecond<<min(moved, 6), 5*time.Second)
				l.log.Info("publication refused: the ref moved; rebuilding", "base", base, "backoff", backoff)
				if err := l.pause(backoff); err != nil {
					return err
				}
				if err := l.advertise("", ""); err != nil {
					return err
				}
				drop()
				continue
			}
			return fmt.Errorf("train phase publish (base %s candidate %s): %w", base, candidate, err)
		}
		published = true
		executed, proposed := verifyHooks(base, candidate)
		l.log.Info("published", "base", base, "candidate", candidate, "attempts", attempt, "verify_hook", executed, "verify_hook_proposed", proposed)
		return nil
	}
}

// verifyHooks names the verify hook of a project landing by git blob id, read
// from the canonical repository (OVERLAY_LAND_REPO): executed is the hook
// (OVERLAY_LAND_VERIFY, a path in the tree) as it is in BASE, the one the
// verify phase runs; proposed is the candidate's when it differs from it
// (a changed, added or removed hook), empty otherwise. Both empty for a train
// outside a project; a lookup failure is recorded as such, never as a hash.
func verifyHooks(base, candidate string) (executed, proposed string) {
	repo, hook := os.Getenv("OVERLAY_LAND_REPO"), os.Getenv("OVERLAY_LAND_VERIFY")
	if repo == "" || hook == "" || base == "" || candidate == "" {
		return "", ""
	}
	blob := func(commit string) string {
		oid, err := gitText(repo, "rev-parse", "--verify", "-q", commit+":"+hook)
		if err != nil || oid == "" {
			return "none: " + hook + " not found in " + commit
		}
		return oid
	}
	executed, proposed = blob(base), blob(candidate)
	if proposed == executed {
		proposed = ""
	}
	return executed, proposed
}

// publishRetries bounds the retries of an update that failed with the line
// unmoved (adapter exit 78): the same verified candidate is offered again.
const publishRetries = 3

// publish runs the publish phase, retrying a failed update whose line did not
// move (a transient refusal: lock contention, a disk that frees up) with the
// same candidate. A persistent failure then is final, with its cause.
func (l *lander) publish(base, candidate string) error {
	for try := 1; ; try++ {
		err := l.phaseCmd("publish", base, candidate, os.Stdout).Run()
		var exit *exec.ExitError
		if err == nil || !errors.As(err, &exit) || exit.ExitCode() != 78 {
			return err
		}
		if try >= publishRetries {
			return fmt.Errorf("train phase publish (base %s candidate %s): the update failed %d times with the line unmoved; giving up", base, candidate, try)
		}
		l.log.Warn("publication update failed with the line unmoved; retrying the same candidate", "try", try, "candidate", candidate)
		if err := l.pause(time.Duration(try) * 200 * time.Millisecond); err != nil {
			return err
		}
	}
}

// pause waits d, but returns at once when the landing is cancelled. A closed
// train does not end it: down drains the landings in the train.
func (l *lander) pause(d time.Duration) error {
	deadline := time.Now().Add(d)
	for time.Now().Before(deadline) {
		if l.ctx.Err() != nil {
			return l.ctx.Err()
		}
		time.Sleep(min(50*time.Millisecond, time.Until(deadline)))
	}
	return nil
}

// tailBuffer keeps the last max bytes written to it.
type tailBuffer struct {
	mu      sync.Mutex
	max     int64
	data    []byte
	dropped int64
}

func newTailBuffer(max int64) *tailBuffer { return &tailBuffer{max: max} }

func (b *tailBuffer) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	if int64(len(p)) >= b.max {
		// Only the last max bytes of this write can be kept.
		b.dropped += int64(len(b.data)) + int64(len(p)) - b.max
		b.data = append(b.data[:0], p[int64(len(p))-b.max:]...)
		return len(p), nil
	}
	b.data = append(b.data, p...)
	// Trimmed only once twice the cap is reached, so the copy is amortized
	// over at least max bytes written: O(1) per byte (a trim on every write
	// once full cost 15 s of CPU for 64 MiB in 4 KiB writes, inside the
	// verify's own stdout).
	if over := int64(len(b.data)) - b.max; over >= b.max {
		b.dropped += over
		b.data = append(b.data[:0], b.data[over:]...)
	}
	return len(p), nil
}

// tail is the kept output: the last max bytes and how many came before.
func (b *tailBuffer) tail() ([]byte, int64) {
	if over := int64(len(b.data)) - b.max; over > 0 {
		return b.data[over:], b.dropped + over
	}
	return b.data, b.dropped
}

// verifyLastLine returns the last non-empty line the project's verify
// printed (the engine's own log lines in the same output skipped).
func (l *lander) verifyLastLine() string {
	if l.verifyOutput == nil {
		return ""
	}
	l.verifyOutput.mu.Lock()
	kept, _ := l.verifyOutput.tail()
	lines := strings.Split(string(kept), "\n")
	l.verifyOutput.mu.Unlock()
	for i := len(lines) - 1; i >= 0; i-- {
		line := strings.TrimSpace(lines[i])
		// The engine's own lines (its log records, the adapter's overlay-land:
		// lines such as the verdict line) are not the verify's word.
		if line != "" && !strings.Contains(line, " component="+componentName+" ") && !strings.HasPrefix(line, "overlay-land:") {
			return line
		}
	}
	return ""
}

// keepRejection writes the rejected candidate's verification output (its
// last verify_log_max_bytes) with candidate, base and exit status into
// <projects>/<project>.rejected/, group-readable like the canonical
// repository (the project's clients), and keeps the newest verify_log_keep
// files. It returns the file's path.
func (l *lander) keepRejection(base, candidate string, verdict error) (string, error) {
	if l.verifyOutput == nil || l.cfg.Projects == "" {
		return "", nil
	}
	dir := filepath.Join(l.cfg.Projects, l.name+".rejected")
	if err := os.MkdirAll(dir, 0750); err != nil {
		return "", err
	}
	status := verdict.Error()
	var exit *exec.ExitError
	if errors.As(verdict, &exit) {
		status = fmt.Sprintf("exit status %d", exit.ExitCode())
	}
	short := candidate
	if len(short) > 12 {
		short = short[:12]
	}
	name := filepath.Join(dir, fmt.Sprintf("%s-%s-%d.log", time.Now().UTC().Format("20060102T150405.000000000Z"), short, os.Getpid()))
	l.verifyOutput.mu.Lock()
	kept, dropped := l.verifyOutput.tail()
	header := fmt.Sprintf("project: %s\nrequest: %s\nticket: %s:%d\ncandidate: %s\nbase: %s\nverify: %s\ntime: %s\ninvocation: %s\noutput: last %d bytes (%d earlier bytes dropped)\n\n",
		l.name, requestID, l.name, l.t.seq, candidate, base, status, time.Now().UTC().Format(time.RFC3339), invocationID, len(kept), dropped)
	body := append([]byte(header), kept...)
	l.verifyOutput.mu.Unlock()
	if err := os.WriteFile(name+".tmp", body, 0640); err != nil {
		return "", err
	}
	killPoint("rejection-tmp")
	if err := os.Rename(name+".tmp", name); err != nil {
		return "", err
	}
	logs, _ := filepath.Glob(filepath.Join(dir, "*.log"))
	sort.Strings(logs)
	for len(logs) > l.cfg.verifyLogKeep() {
		killPoint("rejection-evicting")
		_ = os.Remove(logs[0])
		logs = logs[1:]
	}
	return name, nil
}

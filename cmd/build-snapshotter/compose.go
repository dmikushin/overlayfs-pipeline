package main

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"time"

	"github.com/containerd/errdefs"
	"golang.org/x/sys/unix"
)

// up converges a project to the file a client sent (the docker compose up
// analogue): a new project gets its canonical repository with the client's
// source tip as the first published commit; an unchanged file changes
// nothing; a changed seed or build path seeds again in a new epoch (the old
// generation keeps serving until the new one is active); finally the
// project's train is open. A fresh epoch (new, changed, or after down) is
// activated only if the published line still is the tip it seeded; when a
// landing published meanwhile, the new tip is seeded too. The seeded
// snapshot stays leased until its epoch is recorded.
func up(ctx context.Context, cfg *Config, fileFD, objectsFD, modulesFD int, tip string) (err error) {
	if _, err := projectsDir(cfg); err != nil {
		return err
	}
	file := os.NewFile(uintptr(fileFD), "project-file")
	data, err := io.ReadAll(io.LimitReader(file, maxRequest+1))
	file.Close()
	if err != nil {
		return fmt.Errorf("up: read the project file: %w", err)
	}
	if len(data) > maxRequest {
		return usageError{fmt.Errorf("up: project file larger than %d bytes", maxRequest)}
	}
	spec, err := parseProjectFile(cfg, data)
	if err != nil {
		return err
	}
	// Its directories are claimed before anything is created; a new project
	// that does not come up gives its claim back.
	// Every up is journaled (R4): a killed up of a new project is rolled
	// back, of an existing one rolled forward, by the daemon's recovery pass.
	{
		journal, jerr := beginUpJournal(cfg, spec.Project)
		if jerr != nil {
			// Another up holds the journal: its up lock, when held, says
			// what it is doing and since when.
			if probe, perr := upLock(cfg, spec.Project, "bringing up"); perr != nil {
				return perr
			} else {
				probe.Close()
			}
			return jerr
		}
		defer endUpJournal(journal)
		killPoint("up-journaled")
	}
	// A purge of this name killed midway is finished first (R4).
	if lock, err := upLock(cfg, spec.Project, "finishing a purge"); err != nil {
		return err
	} else {
		testPause("up-purging")
		err = runPurge(cfg, spec.Project)
		lock.Close()
		if err != nil {
			return err
		}
	}
	if err := claim(cfg, spec); err != nil {
		return err
	}
	defer func() {
		if _, rerr := os.Stat(filepath.Join(cfg.Projects, spec.Project+".json")); err != nil && errors.Is(rerr, os.ErrNotExist) {
			_ = os.Remove(claimPath(cfg, spec.Project))
		}
	}()
	// A second up of a project being brought up ends at once (75), before
	// its upload is copied; the lock is not held while the client's streams
	// are read (a stalled stream must not hold the project).
	if probe, err := upLock(cfg, spec.Project, "bringing up"); err != nil {
		return err
	} else {
		probe.Close()
	}
	// The client's streams are read completely before any lock is taken.
	var objects, modules *os.File
	if objectsFD >= 0 {
		if objects, err = spool(cfg, objectsFD, "objects"); err != nil {
			return err
		}
		defer objects.Close()
	}
	if modulesFD >= 0 {
		if modules, err = spool(cfg, modulesFD, "modules"); err != nil {
			return err
		}
	}
	lock, err := upLock(cfg, spec.Project, "bringing up")
	if err != nil {
		return err
	}
	defer lock.Close()
	p := &project{name: spec.Project, repo: filepath.Join(cfg.Projects, spec.Project+".git"), cfg: cfg, file: spec}
	if spec.Landing != nil {
		if err := preparePath(spec.Landing.Path); err != nil {
			return err
		}
		for _, cache := range spec.Landing.Caches {
			if err := preparePath(cache.Path); err != nil {
				return err
			}
		}
	}
	old, oldErr := loadProject(cfg, spec.Project)
	if _, err := os.Stat(p.repo); errors.Is(err, os.ErrNotExist) {
		if objects == nil {
			return usageError{fmt.Errorf("up: project %s is new; give its first published commit with --source REPO", spec.Project)}
		}
		if err := createCanonical(p.repo, objects, tip); err != nil {
			return err
		}
		killPoint("up-canonical")
		logger.Info("project created", "project", p.name, "tip", tip)
	} else if objects != nil {
		fmt.Fprintf(os.Stderr, "up: project %s exists; --source ignored\n", p.name)
	}
	if spec.Landing != nil {
		published, err := gitText(p.repo, "rev-parse", "--verify", publishedRef)
		if err != nil {
			return fmt.Errorf("up: read the published line of %s: %w", p.name, err)
		}
		if err := p.importModules(modules, published); err != nil {
			return refusal{fmt.Errorf("up: %w (up --source from a checkout that has it)", err)}
		}
	} else if modules != nil {
		modules.Close()
	}
	// R8: the seed and verify hooks as they are on the published line. A
	// changed hook, by path or by content, is a new epoch (the generation was
	// seeded, and is verified, by the hooks it was made with) and an audit
	// event naming the caller.
	var hooks hookState
	if spec.Landing != nil {
		hooks = hooksAt(p.repo, publishedRef, spec.Landing)
	}
	epoch, fresh, hooksChanged := 1, true, false
	if oldErr == nil {
		epoch, fresh = old.state.Epoch, old.state.Down
		if spec.Landing != nil {
			was := old.state.Hooks
			if was == (hookState{}) && old.file.Landing != nil {
				// A record from before hooks were recorded: its hooks' paths
				// at the current tip (a content change is not knowable).
				was = hooksAt(p.repo, publishedRef, old.file.Landing)
			}
			hooksChanged = old.file.Landing == nil || was != hooks
			if hooksChanged || old.file.Landing == nil || old.file.Landing.Path != spec.Landing.Path {
				epoch, fresh = epoch+1, true
			}
		}
	}
	// A no-op up (same file, same hooks, same epoch, project up, generation
	// present) changes nothing and takes no maintenance or state lock.
	if oldErr == nil && old.state.File == string(data) && old.state.Hooks == hooks && !fresh && epoch == old.state.Epoch {
		generation := ""
		if spec.Landing != nil {
			sn, closeConn, err := dial(cfg)
			if err != nil {
				return err
			}
			records, err := walkRecords(ctx, sn)
			closeConn()
			if err != nil {
				return err
			}
			if generation, err = generationOf(ctx, old, records); err != nil {
				return err
			}
		}
		if spec.Landing == nil || generation != "" {
			published, _ := gitText(p.repo, "rev-parse", "--verify", publishedRef)
			fmt.Fprintf(clientStdout, "project %s is up to date (epoch %d, published %s)\n", p.name, epoch, published)
			logger.Info("project up", "project", p.name, "epoch", epoch, "seeded", false, "unchanged", true)
			return nil
		}
	}
	seeded := false
	for attempt := 1; ; attempt++ {
		current, err := gitText(p.repo, "rev-parse", "--verify", publishedRef)
		if err != nil {
			return fmt.Errorf("up: read the published line of %s: %w", p.name, err)
		}
		var lease *os.File
		if spec.Landing != nil {
			probe := *p
			probe.state.Epoch = epoch
			sn, closeConn, err := dial(cfg)
			if err != nil {
				return err
			}
			records, err := walkRecords(ctx, sn)
			closeConn()
			if err != nil {
				return err
			}
			generation, err := generationOf(ctx, &probe, records)
			if err != nil {
				return err
			}
			if fresh && generation != probe.prefix(epoch)+current || generation == "" {
				if err := probe.checkQuota(ctx); err != nil {
					return err
				}
				// Leased from before the seed until the epoch is recorded, so no
				// sweep can take it in between.
				if lease, err = acquireLease(cfg, probe.prefix(epoch)+current, unix.LOCK_SH); err != nil {
					return err
				}
				cmd, err := probe.adapterCmd(epoch, "--seed", current)
				if err != nil {
					lease.Close()
					return err
				}
				// The seed runs under the project's up lock: its output must not
				// wait for the client.
				cmd.Stdout, cmd.Stderr = buildOutput, buildOutput
				logger.Info("seeding project", "project", p.name, "epoch", epoch, "tip", current)
				if err := cmd.Run(); err != nil {
					lease.Close()
					return fmt.Errorf("up: seed of project %s (epoch %d) failed; the project keeps its previous state: %w", p.name, epoch, err)
				}
				seeded = true
			}
		}
		testPause("up-seeded")
		killPoint("up-seeded")
		// One lock order: maintenance (shared), then the project's state. A
		// sweep holds maintenance exclusive from reading the records to its
		// last removal, so it either runs while the seed is still leased or
		// reads the new epoch.
		// After seeding, wait as long as a publication may (a sweep is bounded
		// by sweep_timeout_seconds) instead of giving up with the seed done.
		maint, err := lockFile(cfg, filepath.Base(cfg.maintLock()), unix.LOCK_SH, cfg.publicationWait(), "maintenance")
		if err != nil {
			if lease != nil {
				lease.Close()
			}
			return err
		}
		state, err := stateLock(cfg, p.name, unix.LOCK_EX)
		if err != nil {
			maint.Close()
			if lease != nil {
				lease.Close()
			}
			return err
		}
		now, _ := gitText(p.repo, "rev-parse", "--verify", publishedRef)
		if fresh && spec.Landing != nil && now != current {
			state.Close()
			maint.Close()
			lease.Close()
			if attempt >= 3 {
				return refusal{fmt.Errorf("up: the published line of %s kept moving while its new epoch %d was seeded; run up again", p.name, epoch)}
			}
			logger.Info("published line moved while seeding; seeding its new tip", "project", p.name, "seeded", current, "now", now)
			continue
		}
		unchanged := oldErr == nil && old.state.File == string(data) && !fresh && epoch == old.state.Epoch && !seeded
		p.state = projectState{File: string(data), Epoch: epoch, Down: false, Hooks: hooks}
		err = p.saveState()
		if err == nil {
			killPoint("up-state-saved")
			// A down killed while releasing is superseded by this up.
			_ = os.Remove(releaseJournalPath(cfg, p.name))
			err = os.Remove(trainClosedPath(cfg, p.name))
			if errors.Is(err, os.ErrNotExist) {
				err = nil
			}
		}
		state.Close()
		maint.Close()
		if lease != nil {
			lease.Close()
		}
		if err != nil {
			return err
		}
		if hooksChanged {
			pid, uid, cmdline := caller()
			was := old.state.Hooks
			if old.file.Landing != nil {
				was.SeedPath, was.VerifyPath = old.file.Landing.Seed, old.file.Landing.Verify
			}
			logger.Warn("project hooks changed", "project", p.name, "epoch", epoch,
				"seed_path", hooks.SeedPath, "seed_hook", hooks.Seed, "verify_path", hooks.VerifyPath, "verify_hook", hooks.Verify,
				"old_seed_path", was.SeedPath, "old_seed_hook", was.Seed, "old_verify_path", was.VerifyPath, "old_verify_hook", was.Verify,
				"caller_pid", pid, "caller_uid", uid, "caller_cmdline", cmdline)
		}
		if unchanged {
			fmt.Fprintf(clientStdout, "project %s is up to date (epoch %d, published %s)\n", p.name, epoch, now)
		} else {
			fmt.Fprintf(clientStdout, "project %s is up (epoch %d, published %s, seeded %t)\n", p.name, epoch, now, seeded)
		}
		logger.Info("project up", "project", p.name, "epoch", epoch, "seeded", seeded, "unchanged", unchanged)
		return nil
	}
}

// hookState is what a project's hooks were at its last up: their paths and
// the git blob ids of their content on the published line.
type hookState struct {
	SeedPath   string `json:"seed_path,omitempty"`
	Seed       string `json:"seed,omitempty"`
	VerifyPath string `json:"verify_path,omitempty"`
	Verify     string `json:"verify,omitempty"`
}

// hooksAt reads the hooks of landing at rev; a hook missing there is
// recorded as missing, so its later appearance is a change too.
func hooksAt(repo, rev string, landing *landingSpec) hookState {
	blob := func(path string) string {
		oid, err := gitText(repo, "rev-parse", "--verify", "-q", rev+":"+path)
		if err != nil || oid == "" {
			return "missing"
		}
		return oid
	}
	return hookState{SeedPath: landing.Seed, Seed: blob(landing.Seed), VerifyPath: landing.Verify, Verify: blob(landing.Verify)}
}

// preparePath creates the build path (0700, the service's) without following
// any symbolic link: a link anywhere in it is refused, and the mode is set
// on the opened directory, never through a path.
func preparePath(path string) error {
	path = filepath.Clean(path)
	how := func(flags uint64) *unix.OpenHow {
		return &unix.OpenHow{Flags: flags | unix.O_DIRECTORY | unix.O_CLOEXEC, Resolve: unix.RESOLVE_NO_SYMLINKS}
	}
	fd, err := unix.Openat2(unix.AT_FDCWD, "/", how(unix.O_PATH))
	if err != nil {
		return fmt.Errorf("up: open /: %w", err)
	}
	components := strings.Split(strings.TrimPrefix(path, "/"), "/")
	for i, component := range components {
		flags := uint64(unix.O_PATH)
		if i == len(components)-1 {
			flags = unix.O_RDONLY
		}
		next, err := unix.Openat2(fd, component, how(flags))
		if errors.Is(err, unix.ENOENT) {
			if err = unix.Mkdirat(fd, component, 0700); err == nil || errors.Is(err, unix.EEXIST) {
				next, err = unix.Openat2(fd, component, how(flags))
			}
		}
		unix.Close(fd)
		if err != nil {
			if errors.Is(err, unix.ELOOP) || errors.Is(err, unix.ENOTDIR) {
				return usageError{fmt.Errorf("up: landing.path %s: %s is a symlink or not a directory; symlinks are refused in the build path", path, "/"+strings.Join(components[:i+1], "/"))}
			}
			return fmt.Errorf("up: landing.path %s: %w", path, err)
		}
		fd = next
	}
	defer unix.Close(fd)
	var st unix.Stat_t
	if err := unix.Fstat(fd, &st); err != nil {
		return err
	}
	if int(st.Uid) != os.Geteuid() {
		return usageError{fmt.Errorf("up: landing.path %s belongs to uid %d, not to the service", path, st.Uid)}
	}
	return unix.Fchmod(fd, 0700)
}

// testStep, under BUILD_SNAPSHOTTER_TEST_STEP=NAME:DIR (tests only), stops
// at the n-th pass of this process through NAME: it creates
// DIR/NAME.reached-n and waits for DIR/NAME.go-n.
func testStep(name string) {
	at, dir, ok := strings.Cut(testHook("STEP"), ":")
	if !ok || at != name {
		return
	}
	stepCount++
	_ = os.WriteFile(filepath.Join(dir, fmt.Sprintf("%s.reached-%d", name, stepCount)), nil, 0600)
	for {
		if _, err := os.Stat(filepath.Join(dir, fmt.Sprintf("%s.go-%d", name, stepCount))); err == nil {
			return
		}
		time.Sleep(20 * time.Millisecond)
	}
}

var stepCount int

// testPause, under BUILD_SNAPSHOTTER_TEST_PAUSE=NAME:DIR (tests only),
// creates DIR/NAME.reached and waits for DIR/NAME.release, so a test can
// interleave another operation at exactly this point.
// testMark records, without waiting, that this process reached NAME:
// DIR/NAME.<pid>.reached, while any test pause is configured
// (BUILD_SNAPSHOTTER_TEST_PAUSE=...:DIR); inert otherwise.
func testMark(name string) {
	_, dir, ok := strings.Cut(testHook("PAUSE"), ":")
	if !ok {
		return
	}
	_ = os.WriteFile(filepath.Join(dir, fmt.Sprintf("%s.%d.reached", name, os.Getpid())), nil, 0600)
}

// testPauseFirst is testPause for the first process only: the one that
// creates NAME.reached waits; any other passes at once (a barrier that holds
// one request inside a section while others run on).
func testPauseFirst(name string) {
	at, dir, ok := strings.Cut(testHook("PAUSE"), ":")
	if !ok || at != name {
		return
	}
	file, err := os.OpenFile(filepath.Join(dir, name+".reached"), os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
	if err != nil {
		return
	}
	file.Close()
	for {
		if _, err := os.Stat(filepath.Join(dir, name+".release")); err == nil {
			return
		}
		time.Sleep(50 * time.Millisecond)
	}
}

func testPause(name string) {
	at, dir, ok := strings.Cut(testHook("PAUSE"), ":")
	if !ok || at != name {
		return
	}
	_ = os.WriteFile(filepath.Join(dir, name+".reached"), nil, 0600)
	for {
		if _, err := os.Stat(filepath.Join(dir, name+".release")); err == nil {
			return
		}
		time.Sleep(50 * time.Millisecond)
	}
}

func (p *project) fileBytes() []byte { return []byte(p.state.File) }

func gitText(dir string, args ...string) (string, error) {
	out, err := sessionCommand("git", append([]string{"-C", dir}, args...)...).Output()
	return strings.TrimSpace(string(out)), err
}

// createCanonical makes the bare canonical repository of a new project with
// tip, received as a pack, as the first published commit.
func createCanonical(repo string, objects *os.File, tip string) error {
	if !oidPattern.MatchString(tip) {
		objects.Close()
		return usageError{fmt.Errorf("up: -tip %q is not a full commit id", tip)}
	}
	staging := repo + ".new"
	_ = os.RemoveAll(staging)
	for _, args := range [][]string{
		{"init", "-q", "--bare", staging},
		{"-C", staging, "config", "core.sharedRepository", "0640"},
		{"-C", staging, "config", "core.fsync", gitFsync},
		{"-C", staging, "symbolic-ref", "HEAD", publishedRef},
	} {
		if out, err := sessionCommand("git", args...).CombinedOutput(); err != nil {
			objects.Close()
			return fmt.Errorf("up: git %s: %w: %s", strings.Join(args, " "), err, out)
		}
	}
	if err := receiveObjects(staging, objects); err != nil {
		return err
	}
	if out, err := sessionCommand("git", "-C", staging, "update-ref", publishedRef, tip, "").CombinedOutput(); err != nil {
		return fmt.Errorf("up: publish the first commit %s: %w: %s", tip, err, out)
	}
	if err := fsyncRef(staging, publishedRef); err != nil {
		return fmt.Errorf("up: publish the first commit %s: %w", tip, err)
	}
	killPoint("canonical-staged")
	if err := os.Rename(staging, repo); err != nil {
		return err
	}
	return fsyncRef(filepath.Dir(repo), filepath.Base(repo)) // the rename, recorded in the projects directory
}

func trainClosedPath(cfg *Config, name string) string {
	return filepath.Join(cfg.lockDir(), trainPrefix+name+".closed")
}

// down closes the project's train to new landings (exit 75 "project is
// down") and drains it: the landings already in it finish on their own merits
// (published or refused), bounded by publication_wait_seconds. Only then is
// the project marked down, so running execs cancel themselves. It deletes
// nothing: the canonical repository, the stored file and every snapshot stay,
// and up brings the project back. A drain that does not finish in time is
// refused with 75; the train stays closed (run down again, or up). purge
// (operator only, never through the socket) deletes the project.
func down(ctx context.Context, cfg *Config, name string, purge bool) error {
	lock, err := upLock(cfg, name, "going down")
	if err != nil {
		return err
	}
	defer lock.Close()
	// The operator's down supersedes an up that was killed before it.
	dropKilledUp(cfg, name)
	p, err := loadProject(cfg, name)
	if err != nil {
		return err
	}
	if err := writeAtomic(trainClosedPath(cfg, name), []byte("project is down\n")); err != nil {
		return err
	}
	q := trainQueue(cfg, name)
	depth, err := q.depth(cfg)
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	drained := depth
	logger.Info("train closed; draining", "project", name, "in_train", depth)
	deadline := time.Now().Add(cfg.publicationWait())
	for depth > 0 {
		if time.Now().After(deadline) {
			// Not a refusal (75 is for requests that changed nothing): the
			// train is closed, the project is not down yet.
			return fmt.Errorf("down: project %s is not down yet: %d landings of project %s are still in the train after %s (publication_wait_seconds); the train stays closed to new landings (run down again to keep draining, or up to reopen it)", name, depth, name, cfg.publicationWait())
		}
		time.Sleep(trainPoll)
		if depth, err = q.depth(cfg); err != nil && !errors.Is(err, os.ErrNotExist) {
			return err
		}
	}
	state, err := stateLock(cfg, name, unix.LOCK_EX)
	if err != nil {
		return err
	}
	if p, err = loadProject(cfg, name); err == nil {
		p.state.Down = true
		err = p.saveState()
	}
	state.Close()
	if err != nil {
		return err
	}
	killPoint("down-state-saved")
	// From here the project is down: every later failure says so, with
	// exit 1, never 75 (retry), which is for requests that changed nothing.
	unfinished := func(what string, err error) error {
		return fmt.Errorf("project %s is down (train closed, %d landings drained); but %s (run down again): %w", name, drained, what, err)
	}
	// Running execs see the down flag and cancel themselves; they hold the
	// exec lock shared until they are gone.
	execs, err := execLock(cfg, name, unix.LOCK_EX, cfg.publicationWait())
	if err != nil {
		return unfinished("execs are still running", err)
	}
	execs.Close()
	if purge {
		// The purge removes the folder-private directory (folder
		// repositories, git views, shadow repositories): refused while a
		// folder of the project still exists (release it first).
		if ids := projectFolders(cfg, name); len(ids) > 0 {
			return unfinished("folders of the project still exist, so nothing was purged", fmt.Errorf("release them first: %s", strings.Join(ids, " ")))
		}
		// Journaled: a kill while releasing is finished by the recovery pass.
		if err := beginRelease(cfg, name); err != nil {
			return unfinished("journaling the release failed, so nothing was purged", err)
		}
		removed, err := releaseProjectSnapshots(ctx, cfg, name)
		if err != nil {
			return unfinished("releasing its snapshots failed, so nothing was purged", err)
		}
		_ = os.Remove(releaseJournalPath(cfg, name))
		mods, err := modulesLock(cfg, name, unix.LOCK_EX)
		if err != nil {
			return unfinished("its mirrors could not be locked, so nothing was purged", err)
		}
		defer mods.Close()
		paths := []string{p.repo, p.recordPath(), trainClosedPath(cfg, name), p.modulesDir(), p.liveModulesDir(), claimPath(cfg, name),
			cfg.shadowRepo(name), cfg.shadowRepo(name) + ".lock", cfg.folderPrivate(name)}
		if p.file.Landing != nil {
			for _, cache := range p.file.Landing.Caches {
				paths = append(paths, cache.Path)
			}
		}
		// Journaled before the first removal: a kill midway is rolled
		// forward by the daemon (finishPurges) or by the next up.
		if err := writePurgeJournal(cfg, name, paths); err != nil {
			return unfinished("journaling the purge failed, so nothing was purged", err)
		}
		killPoint("purge-journaled")
		if err := runPurge(cfg, name); err != nil {
			return unfinished("the purge failed", err)
		}
		fmt.Fprintf(clientStdout, "project %s is purged: train drained (%d landings finished), %d snapshots released, canonical repository deleted\n", name, drained, removed)
		logger.Info("project down", "project", name, "drained", drained, "purge", true, "released", removed)
		return nil
	}
	fmt.Fprintf(clientStdout, "project %s is down: train drained (%d landings finished), nothing deleted; up brings it back\n", name, drained)
	logger.Info("project down", "project", name, "drained", drained, "purge", false)
	return nil
}

// releaseProjectSnapshots removes every snapshot of the project that no live
// process holds, children before parents.
func releaseProjectSnapshots(ctx context.Context, cfg *Config, name string) (int, error) {
	sn, closeConn, err := dial(cfg)
	if err != nil {
		return 0, err
	}
	defer closeConn()
	maint, err := lockMaintenance(cfg, unix.LOCK_EX)
	if err != nil {
		return 0, err
	}
	defer maint.Close()
	removed := 0
	for {
		records, err := walkRecords(ctx, sn)
		if err != nil {
			return removed, err
		}
		parents := map[string]bool{}
		for _, info := range records {
			parents[info.Parent] = true
		}
		progress := false
		for _, info := range records {
			if !strings.HasPrefix(info.Name, name+".") && !strings.HasPrefix(info.Name, "flat-"+name+".") || parents[info.Name] {
				continue
			}
			held, lease, err := probeLease(leasePath(cfg, info.Name))
			if err != nil || held {
				continue
			}
			if err := sn.Remove(ctx, info.Name); err != nil && !errdefs.IsNotFound(err) {
				logger.Warn("down: remove snapshot failed", "snapshot", info.Name, "error", err)
			} else {
				removed++
				progress = true
				killPoint("down-released-one")
			}
			if lease != nil {
				lease.Close()
			}
		}
		if !progress {
			return removed, nil
		}
	}
}

// ps prints one line per project.
func ps(ctx context.Context, cfg *Config) error {
	names, err := projectNames(cfg)
	if err != nil {
		return err
	}
	sn, closeConn, err := dial(cfg)
	if err != nil {
		return err
	}
	defer closeConn()
	records, err := walkRecords(ctx, readOnly{sn, cfg.readonlyPluginTimeout()})
	if err != nil {
		return err
	}
	fmt.Fprintln(clientStdout, "PROJECT\tSTATE\tEPOCH\tPUBLISHED\tGENERATION\tQUEUED")
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil {
			fmt.Fprintf(clientStdout, "%s\tbroken: %v\n", name, err)
			continue
		}
		state := "up"
		if p.state.Down {
			state = "down"
		}
		if activity := upActivity(cfg, name); activity != "" {
			state += " (" + activity + ")"
		} else if data, err := os.ReadFile(runtimeStatePath(cfg, name)); err == nil {
			var rt map[string]string
			if json.Unmarshal(data, &rt) == nil && rt["state"] != "" && rt["state"] != "up" {
				state += " (" + rt["state"] + " since " + rt["time"] + ": " + rt["detail"] + ")"
			}
		}
		published, _ := gitText(p.repo, "rev-parse", "--verify", publishedRef)
		generation, _ := generationOf(ctx, p, records)
		depth, _ := trainQueue(cfg, name).depth(cfg)
		fmt.Fprintf(clientStdout, "%s\t%s\t%d\t%s\t%s\t%d\n", name, state, p.state.Epoch, published, generation, depth)
	}
	// A new project being brought up has no record yet: shown by its marker.
	markers, _ := filepath.Glob(filepath.Join(cfg.State, "runtime", "*.up.json"))
	for _, m := range markers {
		name := strings.TrimSuffix(filepath.Base(m), ".up.json")
		if slices.Contains(names, name) {
			continue
		}
		if activity := upActivity(cfg, name); activity != "" {
			fmt.Fprintf(clientStdout, "%s\tnew (%s)\t-\t-\t-\t0\n", name, activity)
		}
	}
	return nil
}

// showConfig prints the stored project file(s).
func showConfig(cfg *Config, name string) error {
	names := []string{name}
	if name == "" {
		var err error
		if names, err = projectNames(cfg); err != nil {
			return err
		}
	}
	for _, n := range names {
		p, err := loadProject(cfg, n)
		if err != nil {
			return err
		}
		if len(names) > 1 {
			fmt.Fprintf(clientStdout, "# %s\n", n)
		}
		clientStdout.Write(p.fileBytes())
	}
	return nil
}

// logs prints the audit records about a project (all records without one).
func logs(cfg *Config, name string) error {
	if cfg.LogFile == "" {
		return errors.New("logs: the config has no log_file")
	}
	file, err := os.Open(cfg.LogFile)
	if err != nil {
		return err
	}
	defer file.Close()
	var lines []string
	scanner := bufio.NewScanner(file)
	scanner.Buffer(make([]byte, 1<<20), 1<<20)
	for scanner.Scan() {
		line := scanner.Text()
		if !json.Valid([]byte(line)) {
			continue // an incomplete record (a writer killed mid-line): never shown, never fatal
		}
		if name != "" && !mentionsProject(line, name) {
			continue
		}
		lines = append(lines, line)
	}
	if len(lines) > 200 {
		lines = lines[len(lines)-200:]
	}
	for _, line := range lines {
		fmt.Fprintln(clientStdout, line)
	}
	return scanner.Err()
}

func mentionsProject(line, name string) bool {
	var record map[string]any
	if json.Unmarshal([]byte(line), &record) != nil {
		return false
	}
	if record["project"] == name || record["train"] == name {
		return true
	}
	// The audit log holds a command line as {command, project, args, ref}
	// (argv.go); an old record holds the list.
	if obj, ok := record["argv"].(map[string]any); ok && obj["project"] == name {
		return true
	}
	argv, _ := record["argv"].([]any)
	for i := 0; i+1 < len(argv); i++ {
		if argv[i] == "-project" && argv[i+1] == name {
			return true
		}
	}
	return slices.ContainsFunc([]string{"snapshot", "build", "parent", "layer"}, func(key string) bool {
		value, _ := record[key].(string)
		return strings.HasPrefix(value, name+".") || strings.HasPrefix(value, "flat-"+name+".")
	})
}

// claims returns the directories a project file claims (build path, caches).
func claims(spec *projectFile) []string {
	if spec.Landing == nil {
		return nil
	}
	dirs := []string{filepath.Clean(spec.Landing.Path)}
	for _, cache := range spec.Landing.Caches {
		dirs = append(dirs, filepath.Clean(cache.Path))
	}
	return dirs
}

// worktreeClaim is what a project's worktree mode claims: its root and its
// mountpoint name pattern. Recorded in the claim file as one entry
// "worktree:<pattern>:<root>" (the pattern has no "/", the root is absolute).
func worktreeClaim(spec *projectFile) string {
	if spec.Worktree == nil {
		return ""
	}
	return "worktree:" + spec.Worktree.Name + ":" + filepath.Clean(spec.Worktree.Root)
}

func parseWorktreeClaim(entry string) (pattern, root string, ok bool) {
	rest, found := strings.CutPrefix(entry, "worktree:")
	if !found {
		return "", "", false
	}
	i := strings.Index(rest, ":/")
	if i < 0 {
		return "", "", false
	}
	return rest[:i], rest[i+1:], true
}

// worktreeConflicts says how a directory DIR claimed by one project collides
// with another project's worktree root ROOT and pattern: equal to the root,
// around it, or inside it at a name the worktrees own (a mountpoint of the
// pattern, or the clients' uppers directory .overlayfs-pipeline-wt-<uid>).
func worktreeConflicts(dir, pattern, root string) bool {
	if dir == root || strings.HasPrefix(root, dir+"/") {
		return true
	}
	rest, inside := strings.CutPrefix(dir, root+"/")
	if !inside {
		return false
	}
	first, _, _ := strings.Cut(rest, "/")
	pre, post, _ := strings.Cut(pattern, "{name}")
	return strings.HasPrefix(first, ".overlayfs-pipeline-wt-") ||
		(len(first) >= len(pre)+len(post) && strings.HasPrefix(first, pre) && strings.HasSuffix(first, post))
}

// patternsCollide: two worktree patterns in one root can name the same
// mountpoint (a name with both prefixes and both suffixes exists).
func patternsCollide(a, b string) bool {
	apre, apost, _ := strings.Cut(a, "{name}")
	bpre, bpost, _ := strings.Cut(b, "{name}")
	return (strings.HasPrefix(apre, bpre) || strings.HasPrefix(bpre, apre)) &&
		(strings.HasSuffix(apost, bpost) || strings.HasSuffix(bpost, apost))
}

func claimPath(cfg *Config, name string) string { return filepath.Join(cfg.Projects, name+".claim") }

func overlaps(a, b string) bool {
	return a == b || strings.HasPrefix(a, b+"/") || strings.HasPrefix(b, a+"/")
}

// claim records the directories a project file claims, refusing any that
// equals, contains or lies inside another project's build path or cache. It
// runs under the global projects lock, so two ups cannot both claim one
// directory; a claim stays until down -purge.
func claim(cfg *Config, spec *projectFile) error {
	lock, err := lockFile(cfg, "projects.lock", unix.LOCK_EX, cfg.publicationWait(), "projects")
	if err != nil {
		return err
	}
	defer lock.Close()
	files, err := filepath.Glob(filepath.Join(cfg.Projects, "*.claim"))
	if err != nil {
		return err
	}
	claimed := map[string][]string{}
	for _, file := range files {
		data, err := os.ReadFile(file)
		if err != nil {
			return err
		}
		var dirs []string
		if err := json.Unmarshal(data, &dirs); err != nil {
			return fmt.Errorf("up: read the claim %s: %w", file, err)
		}
		claimed[strings.TrimSuffix(filepath.Base(file), ".claim")] = dirs
	}
	// Projects recorded before claims existed claim what their file names.
	if names, err := projectNames(cfg); err == nil {
		for _, name := range names {
			if _, ok := claimed[name]; !ok {
				if p, err := loadProject(cfg, name); err == nil {
					claimed[name] = claims(p.file)
					if w := worktreeClaim(p.file); w != "" {
						claimed[name] = append(claimed[name], w)
					}
				}
			}
		}
	}
	mine := claims(spec)
	myWorktree := worktreeClaim(spec)
	var mounts []string
	if spec.Landing != nil {
		mounts = spec.Landing.Mounts
	}
	var problems []string
	for other, theirs := range claimed {
		if other == spec.Project {
			continue
		}
		for _, dir := range append(slices.Clone(mine), mounts...) {
			for _, their := range theirs {
				if pattern, root, ok := parseWorktreeClaim(their); ok {
					if worktreeConflicts(dir, pattern, root) {
						problems = append(problems, fmt.Sprintf("%s collides with the worktree root %s (pattern %s) of project %s", dir, root, pattern, other))
					}
				} else if overlaps(dir, their) {
					problems = append(problems, fmt.Sprintf("%s overlaps %s, claimed by project %s", dir, their, other))
				}
			}
		}
		// This project's worktree root against the other's directories and
		// worktree root, both ways.
		if pattern, root, ok := parseWorktreeClaim(myWorktree); ok {
			for _, their := range theirs {
				if tpattern, troot, ok := parseWorktreeClaim(their); ok {
					switch {
					case troot == root:
						if patternsCollide(pattern, tpattern) {
							problems = append(problems, fmt.Sprintf("worktree pattern %s in %s collides with pattern %s of project %s in the same root", pattern, root, tpattern, other))
						}
					// Different roots: neither may be, contain or lie in the
					// other's worktree names or uppers directory.
					case worktreeConflicts(root, tpattern, troot) || worktreeConflicts(troot, pattern, root):
						problems = append(problems, fmt.Sprintf("the worktree root %s collides with the worktree root %s (pattern %s) of project %s", root, troot, tpattern, other))
					}
				} else if worktreeConflicts(their, pattern, root) {
					problems = append(problems, fmt.Sprintf("the worktree root %s (pattern %s) collides with %s, claimed by project %s", root, pattern, their, other))
				}
			}
		}
	}
	// Declared mounts are checked by what they are, not by their path: no
	// symlink on the way, and not the pipeline's directories, the kernel and
	// runtime trees or another project's claim (equal, inside or around).
	forbidden := append(pipelineDirs(cfg), "/run", "/proc", "/sys")
	for other, theirs := range claimed {
		if other != spec.Project {
			for _, their := range theirs {
				if _, root, ok := parseWorktreeClaim(their); ok {
					forbidden = append(forbidden, root) // no build mounts another project's worktrees
				} else {
					forbidden = append(forbidden, their)
				}
			}
		}
	}
	for _, dir := range mounts {
		fd, err := openNoSymlinks(dir)
		if err != nil {
			problems = append(problems, fmt.Sprintf("landing.mounts: %v", err))
			continue
		}
		if err := checkMountIdentity(fd, dir, forbidden); err != nil {
			problems = append(problems, err.Error())
		}
		unix.Close(fd)
	}
	testPause("claim-checked")
	if len(problems) != 0 {
		return usageError{fmt.Errorf("up: %s", strings.Join(problems, "; "))}
	}
	if myWorktree != "" {
		mine = append(mine, myWorktree)
	}
	data, err := json.Marshal(mine)
	if err != nil {
		return err
	}
	return writeAtomic(claimPath(cfg, spec.Project), data)
}

package main

import (
	"archive/tar"
	"bufio"
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path"
	"path/filepath"
	"regexp"
	"strings"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// Submodules travel like the main line: the client has every submodule
// commit in its own .git/modules, so `up --source` and `land` send packs of
// the submodule commits a commit names, as one tar stream on a descriptor
// (an entry <path>.pack per submodule, nested paths joined with /). The
// service keeps one bare mirror per submodule path, projects/<p>.modules/
// <path>.git (service-owned, group-readable), and seed, verify and exec
// check submodules out from those mirrors only: no network, no credentials.

// gitlink is one submodule entry of a commit's tree.
type gitlink struct{ path, name, commit string }

var oidLine = regexp.MustCompile(`^[0-9a-f]{40,64}$`)

func gitIn(dir string, args ...string) (string, error) {
	cmd := exec.Command("git", append([]string{"-C", dir}, args...)...)
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true} // see TestSpawnsLeadSessions
	var stderr bytes.Buffer
	cmd.Stderr = &stderr
	out, err := cmd.Output()
	if err != nil {
		return "", fmt.Errorf("git -C %s %s: %w: %s", dir, strings.Join(args, " "), err, strings.TrimSpace(stderr.String()))
	}
	return strings.TrimRight(string(out), "\n"), nil
}

// gitlinks lists the submodules a commit of the repository at dir names,
// with their names from that commit's .gitmodules.
func gitlinks(dir, commit string) ([]gitlink, error) {
	out, err := gitIn(dir, "ls-tree", "-r", "-z", commit)
	if err != nil {
		return nil, err
	}
	names := map[string]string{}
	if config, err := gitIn(dir, "config", "--blob", commit+":.gitmodules", "--get-regexp", `^submodule\..*\.path$`); err == nil {
		for _, line := range strings.Split(config, "\n") {
			key, value, ok := strings.Cut(line, " ")
			if ok {
				names[value] = strings.TrimSuffix(strings.TrimPrefix(key, "submodule."), ".path")
			}
		}
	}
	var links []gitlink
	for _, entry := range strings.Split(out, "\x00") {
		meta, file, ok := strings.Cut(entry, "\t")
		fields := strings.Fields(meta)
		if !ok || len(fields) != 3 || fields[0] != "160000" {
			continue
		}
		name := names[file]
		if name == "" {
			name = file
		}
		links = append(links, gitlink{path: file, name: name, commit: fields[2]})
	}
	return links, nil
}

// collectModulePacks writes, into tw, packs of the submodule commits that
// commit (in the repository whose git dir is gitDir) names, recursively;
// with old (the parent commit), only submodules whose commit changed, and
// only what the old commit lacks.
func collectModulePacks(tw *tar.Writer, gitDir, commit, old, prefix string) error {
	links, err := gitlinks(gitDir, commit)
	if err != nil {
		return err
	}
	before := map[string]string{}
	if old != "" {
		if prev, err := gitlinks(gitDir, old); err == nil {
			for _, l := range prev {
				before[l.path] = l.commit
			}
		}
	}
	for _, l := range links {
		if old != "" && before[l.path] == l.commit {
			continue
		}
		moduleDir := filepath.Join(gitDir, "modules", l.name)
		if _, err := os.Stat(moduleDir); err != nil {
			continue // the service names what is missing
		}
		if _, err := gitIn(moduleDir, "cat-file", "-e", l.commit+"^{commit}"); err != nil {
			continue
		}
		// The whole history of the new commit: the service's mirror may lack
		// the old one (a thin pack against it then cannot be completed).
		revs := l.commit + "\n"
		previous := before[l.path]
		pack := exec.Command("git", "-C", moduleDir, "pack-objects", "--stdout", "--revs", "-q")
		pack.SysProcAttr = &syscall.SysProcAttr{Setsid: true} // see TestSpawnsLeadSessions
		pack.Stdin = strings.NewReader(revs)
		var data bytes.Buffer
		pack.Stdout, pack.Stderr = &data, os.Stderr
		if err := pack.Run(); err != nil {
			return fmt.Errorf("client: pack submodule %s%s at %s: %w", prefix, l.path, l.commit, err)
		}
		header := &tar.Header{Name: prefix + l.path + ".pack", Mode: 0644, Size: int64(data.Len()), Typeflag: tar.TypeReg,
			PAXRecords: map[string]string{"OVERLAY.commit": l.commit}}
		if err := tw.WriteHeader(header); err != nil {
			return err
		}
		if _, err := tw.Write(data.Bytes()); err != nil {
			return err
		}
		if err := collectModulePacks(tw, moduleDir, l.commit, previous, prefix+l.path+"/"); err != nil {
			return err
		}
	}
	return nil
}

// modulePacks returns a pipe carrying the tar stream of submodule packs for
// commit (old: its parent for a landing, "" for a whole tree).
func modulePacks(repoDir, commit, old string) (*os.File, func() error, error) {
	gitDir, err := gitIn(repoDir, "rev-parse", "--path-format=absolute", "--git-common-dir")
	if err != nil {
		return nil, nil, err
	}
	r, w, err := os.Pipe()
	if err != nil {
		return nil, nil, err
	}
	done := make(chan error, 1)
	go func() {
		tw := tar.NewWriter(w)
		if d, err := time.ParseDuration(testHook("PACK_DELAY")); err == nil {
			time.Sleep(d) // test hook: a slow preparation of the submodule packs
		}
		err := collectModulePacks(tw, gitDir, commit, old, "")
		if cerr := tw.Close(); err == nil {
			err = cerr
		}
		w.Close()
		done <- err
	}()
	return r, func() error { return <-done }, nil
}

// mirrorPath is the service's mirror of the submodule at path (relative to
// the project's top, nested paths joined with /).
func (p *project) mirrorPath(modPath string) string {
	if p.modulesOverride != "" {
		return filepath.Join(p.modulesOverride, filepath.FromSlash(modPath)+".git")
	}
	return filepath.Join(p.modulesDir(), filepath.FromSlash(modPath)+".git")
}

// receiveModules stores the submodule packs of a tar stream in the
// project's mirrors, each received like the main line (quarantine), and
// keeps every received commit referenced so it is never pruned.
func (p *project) receiveModules(stream *os.File) error {
	defer stream.Close()
	tr := tar.NewReader(bufio.NewReader(stream))
	for entries := 0; ; entries++ {
		if entries > maxModuleEntries {
			return usageError{fmt.Errorf("receive submodules: more than %d entries", maxModuleEntries)}
		}
		header, err := tr.Next()
		if errors.Is(err, io.EOF) {
			return nil
		}
		if err != nil {
			return fmt.Errorf("receive submodules: %w", err)
		}
		modPath, ok := strings.CutSuffix(header.Name, ".pack")
		clean := path.Clean(modPath)
		commit := header.PAXRecords["OVERLAY.commit"]
		if !ok || clean != modPath || strings.HasPrefix(clean, "../") || strings.HasPrefix(clean, "/") || clean == "." || !oidLine.MatchString(commit) {
			return usageError{fmt.Errorf("receive submodules: bad entry %q (commit %q)", header.Name, commit)}
		}
		mirror := p.mirrorPath(modPath)
		testMark("modules-mutating") // test marker: this request is about to change a mirror
		if p.modulesOverride != "" {
			// A request's private mirror borrows the shared one's objects.
			if err := p.privateMirror(project{cfg: p.cfg, name: p.name}, modPath); err != nil {
				return err
			}
		}
		if _, err := os.Stat(mirror); errors.Is(err, os.ErrNotExist) {
			if err := os.MkdirAll(filepath.Dir(mirror), 0750); err != nil {
				return err
			}
			for _, args := range [][]string{
				{"init", "-q", "--bare", mirror},
				{"-C", mirror, "config", "core.sharedRepository", "0640"},
				{"-C", mirror, "config", "core.fsync", gitFsync},
				{"-C", mirror, "config", "uploadpack.allowAnySHA1InWant", "true"},
			} {
				git := exec.Command("git", args...)
				git.SysProcAttr = &syscall.SysProcAttr{Setsid: true} // see TestSpawnsLeadSessions
				if out, err := git.CombinedOutput(); err != nil {
					return fmt.Errorf("receive submodules: git %s: %w: %s", strings.Join(args, " "), err, out)
				}
			}
		}
		if err := receiveObjectsFrom(mirror, tr); err != nil {
			return fmt.Errorf("receive submodule %s: %w", modPath, err)
		}
		if _, err := gitIn(mirror, "update-ref", "refs/pipeline/"+commit, commit); err != nil {
			return fmt.Errorf("receive submodule %s: %w", modPath, err)
		}
		killPoint("modules-ref-created")
		if err := touchPin(mirror, commit); err != nil {
			return fmt.Errorf("receive submodule %s: %w", modPath, err)
		}
	}
}

// checkModules refuses a commit whose submodule commits (recursively) are
// not all in the project's mirrors, naming the first one missing.
func (p *project) checkModules(dir, commit, prefix string) error {
	links, err := gitlinks(dir, commit)
	if err != nil {
		return err
	}
	for _, l := range links {
		mirror := p.mirrorPath(prefix + l.path)
		if _, err := gitIn(mirror, "cat-file", "-e", l.commit+"^{commit}"); err != nil {
			return fmt.Errorf("submodule %s%s at %s is not available to the pipeline: the client did not send it (its checkout lacks that commit); fetch the submodule and land again",
				prefix, l.path, l.commit)
		}
		if err := p.checkModules(mirror, l.commit, prefix+l.path+"/"); err != nil {
			return err
		}
	}
	return nil
}

// maxSpoolBytes and maxModuleEntries bound what a client may send.
const (
	maxSpoolBytes    = 16 << 30
	maxModuleEntries = 4096
)

// spool reads a client's stream into a temporary file under the projects
// directory before any project lock is taken: a client that stalls is cut
// off after idle (no byte for that long) and holds nothing meanwhile.
func spool(cfg *Config, fd int, what string) (*os.File, error) {
	defer unix.Close(fd)
	dir := filepath.Join(cfg.Projects, ".incoming")
	if err := os.MkdirAll(dir, 0700); err != nil {
		return nil, err
	}
	dst, err := os.CreateTemp(dir, what+"-*")
	if err != nil {
		return nil, err
	}
	_ = os.Remove(dst.Name()) // anonymous: gone with the descriptor
	idle := time.Duration(cfg.RequestTimeoutSeconds) * time.Second
	if err := readIdle(fd, idle, maxSpoolBytes, dst); err != nil {
		dst.Close()
		var over errTooLarge
		if errors.As(err, &over) {
			return nil, usageError{fmt.Errorf("receive %s: more than %d bytes", what, int64(maxSpoolBytes))}
		}
		if errors.Is(err, errIdle) {
			return nil, refusal{fmt.Errorf("receive %s: the client sent nothing for %s (request_timeout_seconds); cut off", what, idle)}
		}
		return nil, fmt.Errorf("receive %s: %w", what, err)
	}
	if _, err := dst.Seek(0, io.SeekStart); err != nil {
		dst.Close()
		return nil, err
	}
	return dst, nil
}

var errIdle = errors.New("idle deadline")

type errTooLarge struct{}

func (errTooLarge) Error() string { return "too large" }

// readIdle copies fd (a client's descriptor, left exactly as it is: its
// blocking mode belongs to the client's open file description) to w until
// EOF. poll(2) waits for data at most idle each time; a read after POLLIN
// returns what is there or EOF without blocking. More than limit bytes is
// errTooLarge, no data for idle is errIdle.
func readIdle(fd int, idle time.Duration, limit int64, w io.Writer) error {
	buf := make([]byte, 1<<20)
	var total int64
	for {
		fds := []unix.PollFd{{Fd: int32(fd), Events: unix.POLLIN}}
		n, err := unix.Poll(fds, int(idle/time.Millisecond))
		if errors.Is(err, unix.EINTR) {
			continue
		}
		if err != nil {
			return err
		}
		if n == 0 {
			return errIdle
		}
		got, err := unix.Read(fd, buf)
		if errors.Is(err, unix.EINTR) || errors.Is(err, unix.EAGAIN) {
			continue
		}
		if err != nil {
			return err
		}
		if got == 0 {
			return nil
		}
		if total += int64(got); total > limit {
			return errTooLarge{}
		}
		if _, err := w.Write(buf[:got]); err != nil {
			return err
		}
	}
}

// modulesLock serializes changes to a project's submodule mirrors (import,
// collection, purge). Order: a project's up lock, if held, before it; it is
// released before the maintenance, state and train locks are taken.
func modulesLock(cfg *Config, name string, how int) (*os.File, error) {
	return lockFile(cfg, "project-"+name+".modules.lock", how, cfg.publicationWait(), "project "+name+" modules")
}

// liveModulesDir holds one lease per landing in flight: a file naming its
// commit, held locked by the landing until it ends. Pin collection keeps
// every submodule commit such a commit (recursively) names, whatever its age.
func (p *project) liveModulesDir() string { return filepath.Join(p.cfg.Projects, p.name+".live") }

// holdModules marks a landing's commit as live; the returned file is the
// lease (closed when the landing process ends, however it ends).
func (p *project) holdModules(commit string) (*os.File, error) {
	return p.holdModulesIn(commit, "")
}

// holdModulesIn is holdModules for a commit that lives in REPO (an exec
// -commit request's private repository; "": the canonical one), recorded
// in the marker so pin collection reads its gitlinks there.
func (p *project) holdModulesIn(commit, repo string) (*os.File, error) {
	// Created, written and locked under the modules lock: pin collection
	// (which takes it too) never sees an unlocked marker of a live landing.
	lock, err := modulesLock(p.cfg, p.name, unix.LOCK_EX)
	if err != nil {
		return nil, err
	}
	defer lock.Close()
	if err := os.MkdirAll(p.liveModulesDir(), 0700); err != nil {
		return nil, err
	}
	lease, err := os.CreateTemp(p.liveModulesDir(), "landing-*")
	if err != nil {
		return nil, err
	}
	if _, err := lease.WriteString(strings.TrimSpace(commit + " " + repo)); err != nil {
		lease.Close()
		return nil, err
	}
	testPause("live-marker-written")
	if err := unix.Flock(int(lease.Fd()), unix.LOCK_EX); err != nil {
		lease.Close()
		return nil, err
	}
	return lease, nil
}

// liveCommits lists the commits of landings in flight; stale markers (their
// landing is gone: the lock is free) are removed.
// liveCommit is a commit in flight and the repository that has it.
type liveCommit struct{ commit, repo string }

func (p *project) liveCommits() []liveCommit {
	files, _ := filepath.Glob(filepath.Join(p.liveModulesDir(), "landing-*"))
	var commits []liveCommit
	for _, file := range files {
		f, err := os.Open(file)
		if err != nil {
			continue
		}
		if unix.Flock(int(f.Fd()), unix.LOCK_EX|unix.LOCK_NB) == nil {
			_ = os.Remove(file)
			f.Close()
			killPoint("live-marker-removed")
			continue
		}
		data, _ := io.ReadAll(f)
		f.Close()
		commit, repo, _ := strings.Cut(strings.TrimSpace(string(data)), " ")
		if !oidLine.MatchString(commit) {
			continue
		}
		if repo == "" || !strings.HasPrefix(repo, p.execRepoDir()+"/") {
			repo = p.repo
		}
		commits = append(commits, liveCommit{commit, repo})
	}
	return commits
}

// importModules stores a spooled submodule stream (if any) in the mirrors and
// checks that commit's submodule commits are all there, under the modules
// lock.
func (p *project) importModules(modules *os.File, commit string) error {
	return p.importModulesIn(modules, commit, p.repo)
}

// importModulesIn is importModules for a commit that lives in REPO.
func (p *project) importModulesIn(modules *os.File, commit, repo string) error {
	lock, err := modulesLock(p.cfg, p.name, unix.LOCK_EX)
	if err != nil {
		if modules != nil {
			modules.Close()
		}
		return err
	}
	defer lock.Close()
	testPauseFirst("modules-locked") // test barrier: the first request is held inside the mirrors' critical section
	if modules != nil {
		if err := p.receiveModules(modules); err != nil {
			return err
		}
	}
	return p.checkModules(repo, commit, "")
}

// Every received submodule commit is pinned (refs/pipeline/<oid>) and its
// last receipt recorded in <mirror>/pipeline-pins.json, so collectPins can
// drop pins the published line no longer uses once they are older than
// module_pin_retention_seconds (a landing in flight is younger).
func pinsPath(mirror string) string { return filepath.Join(mirror, "pipeline-pins.json") }

func readPins(mirror string) map[string]int64 {
	pins := map[string]int64{}
	if data, err := os.ReadFile(pinsPath(mirror)); err == nil {
		_ = json.Unmarshal(data, &pins)
	}
	return pins
}

func touchPin(mirror, commit string) error {
	pins := readPins(mirror)
	pins[commit] = time.Now().Unix()
	data, err := json.Marshal(pins)
	if err != nil {
		return err
	}
	return writeAtomic(pinsPath(mirror), data)
}

// usedModules maps each submodule path (nested joined with /) to the commits
// the published tip and the landings in flight use, recursively.
func (p *project) usedModules() (map[string]map[string]bool, error) {
	used := map[string]map[string]bool{}
	// private: the root is an exec -commit candidate, whose own submodule
	// commits live in its private mirrors, not the shared ones walked here:
	// a commit the shared mirror lacks is the candidate's own, not an error.
	var walk func(dir, commit, prefix string, private bool) error
	walk = func(dir, commit, prefix string, private bool) error {
		links, err := gitlinks(dir, commit)
		if err != nil {
			return err
		}
		for _, l := range links {
			if used[prefix+l.path] == nil {
				used[prefix+l.path] = map[string]bool{}
			}
			used[prefix+l.path][l.commit] = true
			if mirror := p.mirrorPath(prefix + l.path); dirExists(mirror) {
				if private {
					if _, err := gitIn(mirror, "cat-file", "-e", l.commit+"^{commit}"); err != nil {
						continue
					}
				}
				if err := walk(mirror, l.commit, prefix+l.path+"/", private); err != nil {
					return err
				}
			}
		}
		return nil
	}
	// The published tip and every landing in flight.
	roots := p.liveCommits()
	if tip, err := gitText(p.repo, "rev-parse", "--verify", publishedRef); err == nil {
		roots = append(roots, liveCommit{tip, p.repo})
	}
	for _, root := range roots {
		if err := walk(root.repo, root.commit, "", root.repo != p.repo); err != nil {
			return used, err
		}
	}
	return used, nil
}

func dirExists(dir string) bool {
	info, err := os.Stat(dir)
	return err == nil && info.IsDir()
}

// collectPins drops, in every mirror of the project, the pins the published
// tip does not use that are older than the retention, then prunes what they
// alone kept. It skips a project whose modules lock is busy (it runs inside a
// sweep, which holds the maintenance lock: it must never wait for a lock
// taken before maintenance).
func (p *project) collectPins() (dropped int, err error) {
	lock, err := lockFile(p.cfg, "project-"+p.name+".modules.lock", unix.LOCK_EX|unix.LOCK_NB, 0, "project "+p.name+" modules")
	if err != nil {
		return 0, nil
	}
	defer lock.Close()
	used, err := p.usedModules()
	if err != nil {
		return 0, err
	}
	retention := time.Duration(p.cfg.ModulePinRetentionSeconds) * time.Second
	err = filepath.WalkDir(p.modulesDir(), func(dir string, d os.DirEntry, werr error) error {
		if werr != nil || !d.IsDir() || !strings.HasSuffix(dir, ".git") || strings.Contains(strings.TrimPrefix(dir, p.modulesDir()), ".git/") {
			return werr
		}
		rel, _ := filepath.Rel(p.modulesDir(), dir)
		modPath := filepath.ToSlash(strings.TrimSuffix(rel, ".git"))
		pins := readPins(dir)
		refs, err := gitIn(dir, "for-each-ref", "--format=%(objectname)", "refs/pipeline/")
		if err != nil {
			return err
		}
		// Journaled by pins.collecting (R4): a collection killed after
		// dropping refs is finished (pins rewritten, objects pruned) by
		// this same code, rerun by the daemon's recovery pass.
		marker := filepath.Join(dir, pinsCollecting)
		_, merr := os.Stat(marker)
		changed := merr == nil
		live := map[string]bool{}
		var drop []string
		for _, oid := range strings.Fields(refs) {
			live[oid] = true
			if used[modPath][oid] || time.Since(time.Unix(pins[oid], 0)) < retention {
				continue
			}
			drop = append(drop, oid)
		}
		// A pin whose ref is gone is the trace of a killed collection.
		for oid := range pins {
			if !live[oid] {
				delete(pins, oid)
				changed = true
			}
		}
		if len(drop) > 0 && !changed {
			if err := os.WriteFile(marker, nil, 0600); err != nil {
				return err
			}
			changed = true
			killPoint("pins-collecting")
		}
		for _, oid := range drop {
			if _, err := gitIn(dir, "update-ref", "-d", "refs/pipeline/"+oid); err != nil {
				return err
			}
			killPoint("pins-ref-dropped")
			delete(pins, oid)
			dropped++
		}
		if changed {
			if _, err := os.Stat(marker); err != nil {
				if err := os.WriteFile(marker, nil, 0600); err != nil {
					return err
				}
			}
			data, _ := json.Marshal(pins)
			if err := writeAtomic(pinsPath(dir), data); err != nil {
				return err
			}
			killPoint("pins-written")
			if _, err := gitIn(dir, "gc", "-q", "--prune=now"); err != nil {
				return err
			}
			if err := os.Remove(marker); err != nil {
				return err
			}
		}
		return filepath.SkipDir
	})
	if errors.Is(err, os.ErrNotExist) {
		err = nil
	}
	return dropped, err
}

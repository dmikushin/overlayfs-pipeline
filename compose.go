package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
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
// generation keeps serving until the new one is committed); finally the
// project's train is open.
func up(ctx context.Context, cfg *Config, fileFD, objectsFD int, tip string) error {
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
	lock, err := lockProject(cfg, spec.Project)
	if err != nil {
		return err
	}
	defer lock.Close()
	p := &project{name: spec.Project, repo: filepath.Join(cfg.Projects, spec.Project+".git"), cfg: cfg}
	old, oldErr := loadProject(cfg, spec.Project)
	if _, err := os.Stat(p.repo); errors.Is(err, os.ErrNotExist) {
		if objectsFD < 0 {
			return usageError{fmt.Errorf("up: project %s is new; give its first published commit with --source REPO", spec.Project)}
		}
		if err := createCanonical(p.repo, os.NewFile(uintptr(objectsFD), "objects"), tip); err != nil {
			return err
		}
		logger.Info("project created", "project", p.name, "tip", tip)
	} else if objectsFD >= 0 {
		os.NewFile(uintptr(objectsFD), "objects").Close()
		fmt.Fprintf(os.Stderr, "up: project %s exists; --source ignored\n", p.name)
	}
	p.file = spec
	if oldErr == nil {
		p.state = old.state
	} else {
		p.state = projectState{Epoch: 1, Down: true}
	}
	epoch := p.state.Epoch
	if oldErr == nil && spec.Landing != nil && (old.file.Landing == nil || old.file.Landing.Path != spec.Landing.Path || old.file.Landing.Seed != spec.Landing.Seed) {
		epoch++
	}
	seeded := false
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
		generation, err := generationOf(&probe, records)
		if err != nil {
			return err
		}
		if generation == "" {
			if err := probe.checkQuota(ctx); err != nil {
				return err
			}
			cmd, err := probe.adapterCmd(epoch, "--seed")
			if err != nil {
				return err
			}
			cmd.Stdout = os.Stderr
			logger.Info("seeding project", "project", p.name, "epoch", epoch)
			if err := cmd.Run(); err != nil {
				return fmt.Errorf("up: seed of project %s (epoch %d) failed; the project keeps its previous state: %w", p.name, epoch, err)
			}
			seeded = true
		}
	}
	unchanged := oldErr == nil && bytes.Equal(old.fileBytes(), data) && !p.state.Down && epoch == p.state.Epoch && !seeded
	if err := writeAtomic(p.filePath(), data); err != nil {
		return err
	}
	p.state = projectState{Epoch: epoch, Down: false}
	if err := p.saveState(); err != nil {
		return err
	}
	if err := os.Remove(trainClosedPath(cfg, p.name)); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	published, _ := gitText(p.repo, "rev-parse", "--verify", publishedRef)
	if unchanged {
		fmt.Printf("project %s is up to date (epoch %d, published %s)\n", p.name, epoch, published)
	} else {
		fmt.Printf("project %s is up (epoch %d, published %s, seeded %t)\n", p.name, epoch, published, seeded)
	}
	logger.Info("project up", "project", p.name, "epoch", epoch, "seeded", seeded, "unchanged", unchanged)
	return nil
}

func (p *project) fileBytes() []byte {
	data, _ := os.ReadFile(p.filePath())
	return data
}

func gitText(dir string, args ...string) (string, error) {
	out, err := exec.Command("git", append([]string{"-C", dir}, args...)...).Output()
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
		{"-C", staging, "symbolic-ref", "HEAD", publishedRef},
	} {
		if out, err := exec.Command("git", args...).CombinedOutput(); err != nil {
			objects.Close()
			return fmt.Errorf("up: git %s: %w: %s", strings.Join(args, " "), err, out)
		}
	}
	if err := receiveObjects(staging, objects); err != nil {
		return err
	}
	if out, err := exec.Command("git", "-C", staging, "update-ref", publishedRef, tip, "").CombinedOutput(); err != nil {
		return fmt.Errorf("up: publish the first commit %s: %w: %s", tip, err, out)
	}
	return os.Rename(staging, repo)
}

func trainClosedPath(cfg *Config, name string) string {
	return filepath.Join(cfg.lockDir(), trainPrefix+name+".closed")
}

// down closes the project's train (new landings exit 75 "project is down",
// landings in flight cancel), waits until the train is empty and releases
// every snapshot of the project; the canonical repository and the stored
// file stay, so up reopens it. purge (operator only) deletes them too.
func down(ctx context.Context, cfg *Config, name string, purge bool) error {
	p, err := loadProject(cfg, name)
	if err != nil {
		return err
	}
	lock, err := lockProject(cfg, name)
	if err != nil {
		return err
	}
	defer lock.Close()
	p.state.Down = true
	if err := p.saveState(); err != nil {
		return err
	}
	if err := writeAtomic(trainClosedPath(cfg, name), []byte("project is down\n")); err != nil {
		return err
	}
	q := trainQueue(cfg, name)
	deadline := time.Now().Add(cfg.publicationWait())
	for {
		depth, err := q.depth(cfg)
		if err != nil && !errors.Is(err, os.ErrNotExist) {
			return err
		}
		if depth == 0 {
			break
		}
		if time.Now().After(deadline) {
			return refusal{fmt.Errorf("down: %d landings of project %s are still in the train after %s", depth, name, cfg.publicationWait())}
		}
		time.Sleep(trainPoll)
	}
	removed, err := releaseProjectSnapshots(ctx, cfg, name)
	if err != nil {
		return err
	}
	if purge {
		for _, path := range []string{p.repo, p.filePath(), p.statePath(), trainClosedPath(cfg, name)} {
			if err := os.RemoveAll(path); err != nil {
				return err
			}
		}
	}
	fmt.Printf("project %s is down: train closed, %d snapshots released%s\n", name, removed, map[bool]string{true: ", canonical repository purged"}[purge])
	logger.Info("project down", "project", name, "released", removed, "purge", purge)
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
	records, err := walkRecords(ctx, sn)
	if err != nil {
		return err
	}
	fmt.Println("PROJECT\tSTATE\tEPOCH\tPUBLISHED\tGENERATION\tQUEUED")
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil {
			fmt.Printf("%s\tbroken: %v\n", name, err)
			continue
		}
		state := "up"
		if p.state.Down {
			state = "down"
		}
		published, _ := gitText(p.repo, "rev-parse", "--verify", publishedRef)
		generation, _ := generationOf(p, records)
		depth, _ := trainQueue(cfg, name).depth(cfg)
		fmt.Printf("%s\t%s\t%d\t%s\t%s\t%d\n", name, state, p.state.Epoch, published, generation, depth)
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
			fmt.Printf("# %s\n", n)
		}
		os.Stdout.Write(p.fileBytes())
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
		if name != "" && !mentionsProject(line, name) {
			continue
		}
		lines = append(lines, line)
	}
	if len(lines) > 200 {
		lines = lines[len(lines)-200:]
	}
	for _, line := range lines {
		fmt.Println(line)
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

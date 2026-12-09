package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"syscall"
	"time"

	"github.com/containerd/containerd/v2/core/snapshots"
	"golang.org/x/sys/unix"
	"gopkg.in/yaml.v3"
)

// A project is declared by its own file, overlayfs-pipeline.yml (the
// docker-compose analogue). The pipeline knows nothing else about it: how it
// seeds and verifies is the business of two scripts in the project's tree,
// run in the build sandbox at the project's build path. The service keeps,
// under its projects directory:
//
//	<project>.git    the canonical bare repository; its one published line is
//	                 publishedRef, owned by the train
//	<project>.json   the project's one state record: the accepted project
//	                 file, the active epoch and the down flag, replaced
//	                 atomically and changed only under the project's state lock
//
// Decisions that pair the record with the published line (publication,
// epoch activation, a sweep's protected generations) are made under the
// state lock (locks/project-<project>.lock); up and down as a whole are
// serialized by locks/project-<project>.up.lock.
//
// Snapshots of a project are named <project>.<epoch>.git-<oid>; the epoch
// changes when a changed seed or build path requires a new seed, so the old
// generation keeps serving until the new one is committed.
const publishedRef = "refs/heads/published"

var projectName = regexp.MustCompile(`^[a-z0-9][a-z0-9-]*$`)

type projectFile struct {
	Version  int           `yaml:"version"`
	Project  string        `yaml:"project"`
	Landing  *landingSpec  `yaml:"landing"`
	Worktree *worktreeSpec `yaml:"worktree"`
	// Folder bounds the project's agent folders (folder.go).
	Folder *folderSpec `yaml:"folder"`
	// Sandbox: the agent sandbox's policy (deploy/agent_sandbox.py, A7).
	Sandbox *sandboxSpec `yaml:"sandbox"`
	// Restart is the restart policy (as compose's restart:): unless-stopped
	// (default) or no; see storeloss.go.
	Restart string `yaml:"restart"`
}

// defaultIdleReapHours: a worktree whose upper did not change for a day is
// past an agent's working session (sessions end within hours; a day also
// spans a night's pause), and R3 still keeps any with unsaved work. With
// ~150 agents the alternative, 0, leaves every abandoned worktree pinning
// its layers until someone deletes it by hand (redteam finding 9).
const defaultIdleReapHours = 24.0

func (w *worktreeSpec) idleReapHours() float64 {
	if w.IdleReapHours == nil {
		return defaultIdleReapHours
	}
	return *w.IdleReapHours
}

// worktreeSpec declares worktree mode: development trees mounted by clients
// (fuse-overlayfs, as themselves) over the service's source-layer chain.
type worktreeSpec struct {
	Root  string `yaml:"root"`  // where mountpoints are created; under config project_paths
	Name  string `yaml:"name"`  // mountpoint name pattern, exactly one {name}, no "/"
	Quota string `yaml:"quota"` // optional: bytes of the project's lower layers
	// IdleReapHours: a worktree nobody holds whose upper did not change for
	// that long and that holds no unsaved work (R3) is removed by its owner's
	// reaper timer (deploy/provision.sh); absent: defaultIdleReapHours; 0: never.
	IdleReapHours *float64 `yaml:"idle_reap_hours"`
	// DurableRefs: refs of the canonical repository (besides the published
	// one) whose history counts as saved: an idle worktree whose HEAD is
	// contained in one may be reaped (R3).
	DurableRefs []string `yaml:"durable_refs"`
	// TrashHours: how long files removed from a worktree's upper through its
	// mount stay restorable (`worktree undelete`); 0: the default, 24.
	TrashHours float64 `yaml:"trash_hours"`
	// TrashMaxBytes bounds each worktree's trash (oldest evicted first);
	// "" : 1 GiB.
	TrashMaxBytes string `yaml:"trash_max_bytes"`
	// ShadowMaxBytes caps the project's private repository of engine state
	// (oldest states dropped first, audited); "" : 8 GiB.
	ShadowMaxBytes string `yaml:"shadow_max_bytes"`
	// DiscardHours: how long `worktree remove --discard` keeps the upper and
	// its trash parked under <uppers>/.discarded (`worktree undelete NAME
	// --discarded`); unset: 24; 0: kept until removed by hand.
	DiscardHours *float64 `yaml:"discard_hours"`
	// ShadowWorktreeMaxBytes caps one worktree's shadow (R8: its changes and
	// index in the private repository), "" : 256 MiB; a larger shadow is
	// refused whole, never truncated.
	ShadowWorktreeMaxBytes string `yaml:"shadow_worktree_max_bytes"`
	// MaxUpperBytes bounds each worktree's private upper (the trash has its
	// own bound, trash_max_bytes): a write through the mount that would grow
	// it beyond this fails with ENOSPC (the fork's max_upper_bytes).
	// "": the client's default, 2 GiB; "0": no limit.
	MaxUpperBytes string `yaml:"max_upper_bytes"`
}

// folderSpec: a folder's upper cap (the fork's max_upper_bytes, the trash
// not counted; "": Q x default_worktree_reservation_bytes), its trash
// bound ("": 1 GiB) and the project's build and cache directories inside
// the tree (BuildDirs: relative to landing.path, e.g. "build", "out/obj").
// BuildDirs are the fork's trash_exclude prefixes (design C4) and the only
// places a rechain deletes ignored files from (C2 as corrected: ignored
// files anywhere else are the agent's work, A5); none declared: a rechain
// deletes no ignored file.
type folderSpec struct {
	MaxUpperBytes string `yaml:"max_upper_bytes"`
	TrashMaxBytes string `yaml:"trash_max_bytes"`
	// BuildDirs: the folder's build output paths, relative to the tree root
	// (a directory covers everything below it; a file names itself). Removals
	// there make no trash entry (C4), a rechain deletes ignored files only
	// there (C2 as corrected), and ignored files there are not work for the
	// shadow and the reaper (A5). The project's cache volumes that lie inside
	// the build path count too (folderBuildPaths: the one reader).
	BuildDirs []string `yaml:"build_dirs"`
	// IgnoredWork: globs (path.Match, against the path relative to the tree
	// root) of ignored files that count as work even below a build directory.
	IgnoredWork []string `yaml:"ignored_work"`
	// IdleReapHours: a folder whose upper did not change for that long and
	// that holds no unsaved work (R3, A5) is removed by the service's folder
	// pass; absent: defaultIdleReapHours; 0: never.
	IdleReapHours *float64 `yaml:"idle_reap_hours"`
	// LeaseIdleSeconds: a folder lease not renewed for that long is free
	// (folder_lease.go); absent: defaultLeaseIdleSeconds; 0: never expires
	// by time (only when its holder exits).
	LeaseIdleSeconds *float64 `yaml:"lease_idle_seconds"`
}

// sandboxSpec: sandbox.network: the sandbox gets outbound network access
// (default false: loopback only).
type sandboxSpec struct {
	Network bool `yaml:"network"`
}

// folderSandboxNetwork: the folder project's sandbox.network (false when the
// project cannot be loaded).
func folderSandboxNetwork(cfg *Config, r *folderRecord) bool {
	p, err := loadProject(cfg, r.Project)
	return err == nil && p.file.Sandbox != nil && p.file.Sandbox.Network
}

// folderIdleReapHours: the project's folder.idle_reap_hours, default 24.
func (p *project) folderIdleReapHours() float64 {
	if f := p.file.Folder; f != nil && f.IdleReapHours != nil {
		return *f.IdleReapHours
	}
	return defaultIdleReapHours
}

// folderBuildPaths: the build directories (folder.build_dirs) and the cache
// volumes inside the build path, relative to the tree root, normalized.
func (p *project) folderBuildPaths() []string {
	var out []string
	add := func(rel string) {
		rel = filepath.Clean(strings.Trim(rel, "/"))
		if rel != "." && rel != "" && !strings.HasPrefix(rel, "..") && !slices.Contains(out, rel) {
			out = append(out, rel)
		}
	}
	if f := p.file.Folder; f != nil {
		for _, d := range f.BuildDirs {
			add(d)
		}
	}
	if l := p.file.Landing; l != nil {
		for _, c := range l.Caches {
			if rel, err := filepath.Rel(l.Path, c.Path); err == nil && !strings.HasPrefix(rel, "..") {
				add(rel)
			}
		}
	}
	slices.Sort(out)
	return out
}

type landingSpec struct {
	Path   string      `yaml:"path"`
	Seed   string      `yaml:"seed"`
	Verify string      `yaml:"verify"`
	Limits *limitsSpec `yaml:"limits"`
	// Caches are the project's cache volumes: name -> absolute directory,
	// created by up like the build path, writable in this project's builds
	// only, kept across snapshots and epochs, removed by down -purge.
	Caches map[string]cacheVolume `yaml:"caches"`
	// Network gives the project's builds the host network (default: only
	// loopback, in a network namespace of their own).
	Network *bool `yaml:"network"`
	// Mounts are host directories the project's builds need besides the
	// system directories (a toolchain, an SDK), bound read-only.
	Mounts []string `yaml:"mounts"`
	// MaxReservationBytes caps the reservation of the project's landings and
	// execs (a size: "8G", "512M"); their cgroup's memory.max is Q x the
	// capped number. Unset: only the host cap (25 % of MemTotal) applies.
	MaxReservationBytes string `yaml:"max_reservation_bytes"`
}

var cacheName = regexp.MustCompile(`^[a-z0-9][a-z0-9_-]*$`)

// defaultCacheSoftBytes is a cache volume's soft size when its soft_bytes
// is not given (ENGINE-GOALS B4 (2)).
const defaultCacheSoftBytes = 10 << 30

// cacheVolume is one entry of landing.caches: either its directory alone
// (`NAME: DIR`) or `NAME: {path: DIR, soft_bytes: SIZE}`. Reclaim (B4 step
// 2) cuts the volume back to soft_bytes, least recently used files first.
type cacheVolume struct {
	Path      string
	SoftBytes uint64
}

func (c *cacheVolume) UnmarshalYAML(node *yaml.Node) error {
	c.SoftBytes = defaultCacheSoftBytes
	switch node.Kind {
	case yaml.ScalarNode:
		return node.Decode(&c.Path)
	case yaml.MappingNode:
		for i := 0; i+1 < len(node.Content); i += 2 {
			key, value := node.Content[i].Value, node.Content[i+1]
			switch key {
			case "path":
				if err := value.Decode(&c.Path); err != nil {
					return err
				}
			case "soft_bytes":
				size, err := parseSize(value.Value)
				if err != nil {
					return fmt.Errorf("line %d: soft_bytes: %v", value.Line, err)
				}
				c.SoftBytes = size
			default:
				return fmt.Errorf("line %d: field %s not found in a cache volume (path, soft_bytes)", node.Content[i].Line, key)
			}
		}
		return nil
	}
	return fmt.Errorf("line %d: a cache volume is a directory or {path: DIR, soft_bytes: SIZE}", node.Line)
}

// pathProblems checks a directory a project file names (its build path or a
// cache): under an allowed prefix, and never over or around the pipeline's
// own directories.
func pathProblems(cfg *Config, key, dir string) []string {
	if !slices.ContainsFunc(cfg.ProjectPaths, func(prefix string) bool { return strings.HasPrefix(dir, prefix+"/") }) {
		return []string{fmt.Sprintf("%s %q is not under an allowed prefix (config project_paths: %s)", key, dir, strings.Join(cfg.ProjectPaths, " "))}
	}
	var problems []string
	for _, own := range pipelineDirs(cfg) {
		if overlapsDir(dir, own) {
			problems = append(problems, fmt.Sprintf("%s %q overlaps the pipeline's directory %s", key, dir, own))
		}
	}
	return problems
}

type limitsSpec struct {
	SpeculationDepth int    `yaml:"speculation_depth"`
	QueueMax         int    `yaml:"queue_max"`
	Quota            string `yaml:"quota"`
}

type projectState struct {
	File  string `json:"file"`
	Epoch int    `json:"epoch"`
	Down  bool   `json:"down"`
	// Hooks: the seed and verify hooks at the last up (R8).
	Hooks hookState `json:"hooks,omitzero"`
}

// reservedPrefixes are the managed and checkpoint prefixes of snapshot
// names; a project named like them would share their namespace.
var reservedPrefixes = []string{"flat-", "build-", "ckpt-", "arch-", "rest-"}

// parseProjectFile decodes and validates a project file; unknown keys are
// errors.
func parseProjectFile(cfg *Config, data []byte) (*projectFile, error) {
	decoder := yaml.NewDecoder(bytes.NewReader(data))
	decoder.KnownFields(true)
	var file projectFile
	if err := decoder.Decode(&file); err != nil {
		return nil, usageError{fmt.Errorf("project file: %w", err)}
	}
	var problems []string
	if file.Version != 1 {
		problems = append(problems, fmt.Sprintf("version must be 1, got %d", file.Version))
	}
	switch file.Restart {
	case "":
		file.Restart = "unless-stopped"
	case "no", "unless-stopped":
	default:
		problems = append(problems, fmt.Sprintf("restart must be no or unless-stopped, got %q", file.Restart))
	}
	if !projectName.MatchString(file.Project) {
		problems = append(problems, fmt.Sprintf("project %q must match %s", file.Project, projectName))
	}
	for _, prefix := range reservedPrefixes {
		if strings.HasPrefix(file.Project, prefix) {
			problems = append(problems, fmt.Sprintf("project %q starts with %s, a reserved snapshot prefix", file.Project, prefix))
		}
	}
	if w := file.Worktree; w != nil {
		if cfg.WorktreeLayers == "" {
			problems = append(problems, fmt.Sprintf("worktree: config %s has no worktree_layers directory", cfg.path))
		}
		if !absolute(w.Root) {
			problems = append(problems, fmt.Sprintf("worktree.root %q must be an absolute canonical path", w.Root))
		} else if !slices.ContainsFunc(cfg.ProjectPaths, func(prefix string) bool { return w.Root == prefix || strings.HasPrefix(w.Root, prefix+"/") }) {
			problems = append(problems, fmt.Sprintf("worktree.root %q is not under an allowed prefix (config project_paths: %s)", w.Root, strings.Join(cfg.ProjectPaths, " ")))
		} else {
			// The root may hold the pipeline's directories (the root's file system
			// may hold the store), but never lie inside one, and none of them may be named
			// like a worktree mountpoint.
			pre, post, _ := strings.Cut(w.Name, "{name}")
			for _, own := range pipelineDirs(cfg) {
				if w.Root == own || strings.HasPrefix(w.Root, own+"/") {
					problems = append(problems, fmt.Sprintf("worktree.root %q lies inside the pipeline's directory %s", w.Root, own))
				} else if base := filepath.Base(own); filepath.Dir(own) == w.Root && strings.HasPrefix(base, pre) && strings.HasSuffix(base, post) {
					problems = append(problems, fmt.Sprintf("the pipeline's directory %s is named like a worktree of pattern %q", own, w.Name))
				}
			}
		}
		if strings.Count(w.Name, "{name}") != 1 || strings.Contains(w.Name, "/") || strings.HasPrefix(w.Name, ".") {
			problems = append(problems, fmt.Sprintf("worktree.name %q must contain {name} exactly once, no \"/\" and not start with \".\"", w.Name))
		}
		if w.Quota != "" {
			if _, err := parseSize(w.Quota); err != nil {
				problems = append(problems, fmt.Sprintf("worktree.quota: %v", err))
			}
		}
		for _, ref := range w.DurableRefs {
			if !strings.HasPrefix(ref, "refs/") || sessionCommand("git", "check-ref-format", ref).Run() != nil {
				problems = append(problems, fmt.Sprintf("worktree.durable_refs: %q is not a full ref name (refs/...)", ref))
			}
		}
		if w.MaxUpperBytes != "" && w.MaxUpperBytes != "0" {
			if _, err := parseSize(w.MaxUpperBytes); err != nil {
				problems = append(problems, fmt.Sprintf("worktree.max_upper_bytes: %v", err))
			}
		}
		if w.TrashMaxBytes != "" {
			if _, err := parseSize(w.TrashMaxBytes); err != nil {
				problems = append(problems, fmt.Sprintf("worktree.trash_max_bytes: %v", err))
			}
		}
		if w.ShadowMaxBytes != "" {
			if _, err := parseSize(w.ShadowMaxBytes); err != nil {
				problems = append(problems, fmt.Sprintf("worktree.shadow_max_bytes: %v", err))
			}
		}
		if w.DiscardHours != nil && *w.DiscardHours < 0 {
			problems = append(problems, "worktree.discard_hours must not be negative (0: kept forever; unset: 24)")
		}
		if w.ShadowWorktreeMaxBytes != "" {
			if _, err := parseSize(w.ShadowWorktreeMaxBytes); err != nil {
				problems = append(problems, fmt.Sprintf("worktree.shadow_worktree_max_bytes: %v", err))
			}
		}
		if w.TrashHours < 0 {
			problems = append(problems, "worktree.trash_hours must not be negative (0: the default, 24)")
		}
		if w.IdleReapHours != nil && *w.IdleReapHours < 0 {
			problems = append(problems, "worktree.idle_reap_hours must not be negative (0: never)")
		}
	}
	if f := file.Folder; f != nil {
		if f.LeaseIdleSeconds != nil && *f.LeaseIdleSeconds < 0 {
			problems = append(problems, fmt.Sprintf("folder.lease_idle_seconds must be >= 0, got %v", *f.LeaseIdleSeconds))
		}
		for key, value := range map[string]string{"folder.max_upper_bytes": f.MaxUpperBytes, "folder.trash_max_bytes": f.TrashMaxBytes} {
			if value != "" {
				if _, err := parseSize(value); err != nil {
					problems = append(problems, fmt.Sprintf("%s: %v", key, err))
				}
			}
		}
		for _, d := range f.BuildDirs {
			if d == "" || d == "." || path.IsAbs(d) || path.Clean(d) != d || d == ".." || strings.HasPrefix(d, "../") || strings.Contains(d, ":") || strings.Contains(d, ",") {
				problems = append(problems, fmt.Sprintf("folder.build_dirs entry %q must be a clean relative path inside the tree (not the root, no \"..\", \":\" or \",\")", d))
			}
		}
	}
	if l := file.Landing; l != nil {
		if l.MaxReservationBytes != "" {
			if n, err := parseSize(l.MaxReservationBytes); err != nil || n <= 0 {
				problems = append(problems, fmt.Sprintf("landing.max_reservation_bytes %q must be a positive size", l.MaxReservationBytes))
			}
		}
		if !absolute(l.Path) {
			problems = append(problems, fmt.Sprintf("landing.path %q must be an absolute canonical path", l.Path))
		} else {
			problems = append(problems, pathProblems(cfg, "landing.path", l.Path)...)
		}
		for name, cache := range l.Caches {
			dir := cache.Path
			switch {
			case !cacheName.MatchString(name):
				problems = append(problems, fmt.Sprintf("landing.caches: cache name %q must match %s", name, cacheName))
			case !absolute(dir):
				problems = append(problems, fmt.Sprintf("landing.caches.%s %q must be an absolute canonical path", name, dir))
			default:
				problems = append(problems, pathProblems(cfg, "landing.caches."+name, dir)...)
				if dir == l.Path || strings.HasPrefix(dir, l.Path+"/") || strings.HasPrefix(l.Path, dir+"/") {
					problems = append(problems, fmt.Sprintf("landing.caches.%s %q overlaps landing.path", name, dir))
				}
			}
		}
		for _, dir := range l.Mounts {
			if !absolute(dir) {
				problems = append(problems, fmt.Sprintf("landing.mounts entry %q must be an absolute canonical path", dir))
				continue
			}
			if !slices.ContainsFunc(cfg.AllowedMounts, func(prefix string) bool { return dir == prefix || strings.HasPrefix(dir, prefix+"/") }) {
				problems = append(problems, fmt.Sprintf("landing.mounts entry %q is not under an operator-allowed prefix (config allowed_mounts: %s)", dir, strings.Join(cfg.AllowedMounts, " ")))
				continue
			}
		}
		for _, hook := range []struct{ key, value string }{{"seed", l.Seed}, {"verify", l.Verify}} {
			if hook.value == "" || path.IsAbs(hook.value) || path.Clean(hook.value) != hook.value || slices.Contains(strings.Split(hook.value, "/"), "..") {
				problems = append(problems, fmt.Sprintf("landing.%s %q must be a relative path inside the project tree, without ..", hook.key, hook.value))
			}
		}
		if lim := l.Limits; lim != nil {
			if lim.SpeculationDepth < 0 || lim.QueueMax < 0 {
				problems = append(problems, "landing.limits must not be negative")
			}
			if lim.Quota != "" {
				if _, err := parseSize(lim.Quota); err != nil {
					problems = append(problems, fmt.Sprintf("landing.limits.quota: %v", err))
				}
			}
		}
	}
	if len(problems) != 0 {
		return nil, usageError{fmt.Errorf("project file: %s", strings.Join(problems, "; "))}
	}
	return &file, nil
}

// parseSize reads 64G, 512M, 1024K or a plain byte count.
func parseSize(text string) (uint64, error) {
	units := map[byte]uint64{'K': 1 << 10, 'M': 1 << 20, 'G': 1 << 30, 'T': 1 << 40}
	multiplier := uint64(1)
	if n := len(text); n > 0 && units[text[n-1]] != 0 {
		multiplier, text = units[text[n-1]], text[:n-1]
	}
	value, err := strconv.ParseUint(text, 10, 64)
	if err != nil || value == 0 {
		return 0, fmt.Errorf("size %q must be a positive number with an optional K, M, G or T", text)
	}
	return value * multiplier, nil
}

type project struct {
	name, repo string
	file       *projectFile
	state      projectState
	cfg        *Config
	// modulesOverride: the root of a request's private mirrors (exec
	// -commit); "" for the project's shared mirrors.
	modulesOverride string
}

func projectsDir(cfg *Config) (string, error) {
	if cfg.Projects == "" {
		return "", usageError{fmt.Errorf("config %s has no projects directory", cfg.path)}
	}
	return cfg.Projects, nil
}

func (p *project) recordPath() string { return filepath.Join(p.cfg.Projects, p.name+".json") }
func (p *project) modulesDir() string { return filepath.Join(p.cfg.Projects, p.name+".modules") }
func (p *project) lockPath() string   { return stateLockPath(p.cfg, p.name) }

func stateLockPath(cfg *Config, name string) string {
	return filepath.Join(cfg.lockDir(), "project-"+name+".lock")
}

// prefix names the project's snapshots of one epoch.
func (p *project) prefix(epoch int) string { return fmt.Sprintf("%s.%d.git-", p.name, epoch) }

func loadProject(cfg *Config, name string) (*project, error) {
	dir, err := projectsDir(cfg)
	if err != nil {
		return nil, err
	}
	if !projectName.MatchString(name) {
		return nil, usageError{fmt.Errorf("project name %q must match %s", name, projectName)}
	}
	p := &project{name: name, repo: filepath.Join(dir, name+".git"), cfg: cfg}
	data, err := os.ReadFile(p.recordPath())
	if errors.Is(err, os.ErrNotExist) {
		return nil, fmt.Errorf("project %s does not exist on this service", name)
	}
	if err != nil {
		return nil, err
	}
	if err := json.Unmarshal(data, &p.state); err != nil {
		return nil, fmt.Errorf("project %s: parse its record: %w", name, err)
	}
	if p.file, err = parseProjectFile(cfg, []byte(p.state.File)); err != nil {
		return nil, fmt.Errorf("stored file of project %s: %w", name, err)
	}
	return p, nil
}

func (p *project) saveState() error {
	data, err := json.Marshal(p.state)
	if err != nil {
		return err
	}
	return writeAtomic(p.recordPath(), append(data, '\n'))
}

// environ is the adapter's environment for the given epoch.
func (p *project) environ(epoch int) ([]string, error) {
	self, err := os.Executable()
	if err != nil {
		return nil, err
	}
	l := p.file.Landing
	if l == nil {
		return nil, fmt.Errorf("project %s declares no landing section", p.name)
	}
	env := append(os.Environ(), "BUILD_SNAPSHOTTER="+self, configEnv+"="+p.cfg.path,
		"OVERLAY_LAND_PROJECT="+p.name, "OVERLAY_LAND_REPO="+p.repo, "OVERLAY_LAND_REF="+publishedRef, "OVERLAY_LAND_MODULES="+p.modulesDir(),
		"OVERLAY_LAND_PATH="+l.Path, "OVERLAY_LAND_SEED="+l.Seed, "OVERLAY_LAND_VERIFY="+l.Verify,
		"OVERLAY_LAND_LOCK="+p.lockPath(), "OVERLAY_LAND_MAINT_LOCK="+p.cfg.maintLock(),
		"OVERLAY_LAND_LOCK_TIMEOUT="+strconv.Itoa(p.cfg.LockTimeoutSeconds), "OVERLAY_LAND_PREFIX="+p.prefix(epoch), "OVERLAY_LAND_EPOCH="+strconv.Itoa(epoch),
		"OVERLAY_LAND_TRAIN="+p.name)
	var caches []string
	for _, cache := range l.Caches {
		caches = append(caches, cache.Path)
	}
	slices.Sort(caches)
	// The hooks' view of the project: its build path and cache volumes.
	env = append(env, "PIPELINE_PATH="+l.Path)
	for name, cache := range l.Caches {
		env = append(env, "PIPELINE_CACHE_"+strings.ToUpper(strings.ReplaceAll(name, "-", "_"))+"="+cache.Path)
	}
	env = append(env, "OVERLAY_LAND_MOUNTS="+strings.Join(l.Mounts, string(filepath.ListSeparator)),
		"OVERLAY_LAND_NETWORK="+strconv.FormatBool(l.Network != nil && *l.Network),
		"OVERLAY_LAND_CACHES="+strings.Join(caches, string(filepath.ListSeparator)))
	// Test builds only: the harness's I/O volume `testio` stays shared in
	// verification folders (isolation.go), so its gates can report.
	if io, ok := l.Caches["testio"]; ok && testHooksBuilt {
		env = append(env, "OVERLAY_LAND_TEST_IO="+io.Path)
	}
	var train []string
	if lim := l.Limits; lim != nil {
		if lim.SpeculationDepth > 0 {
			train = append(train, "-speculation-depth", strconv.Itoa(lim.SpeculationDepth))
		}
		if lim.QueueMax > 0 {
			train = append(train, "-queue-max", strconv.Itoa(lim.QueueMax))
		}
	}
	return append(env, "OVERLAY_LAND_TRAIN_FLAGS="+strings.Join(train, " ")), nil
}

func adapterPath() (string, error) {
	self, err := os.Executable()
	if err != nil {
		return "", err
	}
	script := filepath.Join(filepath.Dir(self), "overlay-land.sh")
	if _, err := os.Stat(script); err != nil {
		return "", fmt.Errorf("overlay-land.sh is installed next to the binary: %w", err)
	}
	return script, nil
}

// adapter runs overlay-land.sh for the project; mode is always fixed here.
func (p *project) adapterCmd(epoch int, args ...string) (*exec.Cmd, error) {
	env, err := p.environ(epoch)
	if err != nil {
		return nil, err
	}
	script, err := adapterPath()
	if err != nil {
		return nil, err
	}
	cmd := sessionCommand(script, args...)
	cmd.Env, cmd.Dir = env, p.repo
	cmd.Stdin, cmd.Stdout, cmd.Stderr = os.Stdin, os.Stdout, os.Stderr
	return cmd, nil
}

// adapter runs overlay-land.sh as a child whose stdout is buffered for the
// client (printed when this process ends) and whose stderr goes through
// buildOutput: whatever the client does with its descriptors, the landing
// reaches its outcome, and its exit status is relayed unchanged.
func (p *project) adapter(ctx context.Context, args ...string) error {
	cmd, err := p.adapterCmd(p.state.Epoch, args...)
	if err != nil {
		return err
	}
	cmd.Stdout, cmd.Stderr = clientStdout, buildOutput
	// Once the adapter has exited, wait for its output only briefly: on a
	// hang-up its train and build may still hold the pipes; they end with the
	// request's PID namespace when this process exits.
	cmd.WaitDelay = time.Second
	// The arguments are not logged: the audit log is the group's to read.
	logger.Info("running landing adapter", "project", p.name, "arguments", len(args))
	if err := cmd.Start(); err != nil {
		return err
	}
	// Cancelled with SIGTERM, which the adapter passes on to its train.
	stop := context.AfterFunc(ctx, func() { _ = cmd.Process.Signal(syscall.SIGTERM) })
	defer stop()
	err = cmd.Wait()
	// The adapter's own status decides. A pipe still held by a process it left
	// behind (a hook's background job) only cut the wait for its output short.
	if errors.Is(err, exec.ErrWaitDelay) && cmd.ProcessState != nil {
		logger.Warn("adapter output still open after it exited (a process it started holds it); not waited for", "adapter_exit", cmd.ProcessState.ExitCode())
		if cmd.ProcessState.Success() {
			return nil
		}
		return exitStatus(exitStatusOf(cmd.ProcessState))
	}
	if err != nil {
		var exit *exec.ExitError
		if errors.As(err, &exit) {
			return exitStatus(exitStatusOf(exit.ProcessState))
		}
		return err
	}
	return nil
}

// checkQuota refuses work (exit 75) while the project's snapshots use more
// than its limits.quota.
func (p *project) checkQuota(ctx context.Context) error {
	l := p.file.Landing
	if l == nil || l.Limits == nil || l.Limits.Quota == "" {
		return nil
	}
	quota, _ := parseSize(l.Limits.Quota)
	sn, closeConn, err := dial(p.cfg)
	if err != nil {
		return err
	}
	defer closeConn()
	var used uint64
	err = sn.Walk(ctx, func(ctx context.Context, info snapshots.Info) error {
		if strings.HasPrefix(info.Name, p.name+".") || strings.HasPrefix(info.Name, "flat-"+p.name+".") {
			usage, err := sn.Usage(ctx, info.Name)
			if err == nil {
				used += uint64(usage.Size)
			}
		}
		return nil
	})
	if err != nil {
		return err
	}
	if used > quota {
		return refusal{fmt.Errorf("project %s uses %d bytes of snapshots, over its quota %s; a sweep or down releases them", p.name, used, l.Limits.Quota)}
	}
	return nil
}

// projectCommand runs the project commands as the service.
func projectCommand(ctx context.Context, cfg *Config, command, name string, tarOut bool, execCommit string, objectsFD, modulesFD int, positional []string) error {
	p, err := loadProject(cfg, name)
	if err != nil {
		return err
	}
	switch command {
	case "project":
		fmt.Fprintf(clientStdout, "repo=%s\nref=%s\nepoch=%d\ndown=%t\n", p.repo, publishedRef, p.state.Epoch, p.state.Down)
		return nil
	case "exec":
		if len(positional) == 0 {
			return usageError{errors.New("exec requires -project P -- command [args...]")}
		}
		if err := p.requireRuntime(ctx); err != nil {
			return err
		}
		args := []string{"--exec"}
		if tarOut {
			args = append(args, "--tar-out")
		}
		if execCommit != "" {
			return p.execCandidate(ctx, cfg, execCommit, objectsFD, modulesFD, args, positional)
		}
		return p.exec(ctx, append(append(args, "--"), positional...))
	}
	// land
	if len(positional) < 1 {
		return usageError{errors.New("land requires -project P COMMIT [ARG...]")}
	}
	if err := p.requireRuntime(ctx); err != nil {
		return err
	}
	if err := p.checkQuota(ctx); err != nil {
		return err
	}
	// The client's streams are read completely first, holding no lock.
	var objects, modules *os.File
	if objectsFD >= 0 {
		if objects, err = spool(cfg, objectsFD, "objects"); err != nil {
			return err
		}
	}
	if modulesFD >= 0 {
		if modules, err = spool(cfg, modulesFD, "modules"); err != nil {
			return err
		}
	}
	if objects != nil {
		if err := receiveObjects(p.repo, objects); err != nil {
			return err
		}
	}
	// The landing's submodule commits stay pinned while it is in flight.
	live, err := p.holdModules(positional[0])
	if err != nil {
		return err
	}
	defer live.Close()
	// Every submodule commit the change names must be in the mirrors before
	// anything is built: the build has no other source for it.
	if err := p.importModules(modules, positional[0]); err != nil {
		return err
	}
	return p.adapter(ctx, append([]string{"--land"}, positional...)...)
}

// client runs a client command through the daemon.
func client(ctx context.Context, command string, args []string) error {
	switch command {
	case "folder":
		return folderClient(ctx, args)
	case "land":
		return clientLand(ctx, args)
	case "up":
		return clientUp(ctx, args)
	case "down", "config", "logs":
		// down [PROJECT], config [PROJECT], logs [PROJECT|REQUEST]
		var argv []string
		for _, arg := range args {
			if command == "logs" && requestIDPattern.MatchString(arg) {
				argv = append(argv, arg)
			} else if !strings.HasPrefix(arg, "-") {
				argv = append(argv, "-project", arg)
			} else {
				argv = append(argv, arg)
			}
		}
		return relay(ctx, append([]string{command}, argv...))
	case "exec":
		flags := flag.NewFlagSet("exec", flag.ContinueOnError)
		name := flags.String("project", "", "project name")
		out := flags.String("o", "", "extract the files the command writes to $OVERLAY_LAND_OUT into this directory")
		commit := flags.String("commit", "", "build this commit of the caller's repository (unpublished; nothing is landed) instead of the published tip")
		if err := flags.Parse(args); err != nil {
			return usageError{err}
		}
		if *commit != "" {
			return clientExecCommit(ctx, *name, *commit, *out, flags.Args())
		}
		if *out == "" {
			return relay(ctx, append([]string{command}, args...))
		}
		return clientExecOut(ctx, *name, *out, flags.Args())
	}
	return relay(ctx, append([]string{command}, args...))
}

func relay(ctx context.Context, argv []string, extra ...*os.File) error {
	code, err := call(ctx, argv, os.Stdin, os.Stdout, os.Stderr, extra...)
	if err != nil {
		return err
	}
	return statusError(code)
}

// clientExecCommit builds an unpublished commit of the caller's repository:
// its objects and submodule packs are prepared (as `land` prepares them)
// before connecting; with OUT the results are extracted there.
func clientExecCommit(ctx context.Context, name, rev, out string, command []string) error {
	if len(command) == 0 {
		return usageError{errors.New("exec -commit requires -project P -commit REV [-o DIR] -- COMMAND [ARG...]")}
	}
	commit, objects, modules, err := candidateStreams(ctx, name, rev)
	if err != nil {
		return err
	}
	defer objects.Close()
	defer modules.Close()
	argv := []string{"exec", "-project", name, "-commit", commit, "-objects-fd", "3", "-modules-fd", "4"}
	if out == "" {
		return relay(ctx, append(append(argv, "--"), command...), objects, modules)
	}
	if err := os.MkdirAll(out, 0755); err != nil {
		return err
	}
	r, w, err := os.Pipe()
	if err != nil {
		return err
	}
	tar := sessionCommand("tar", "-x", "-C", out)
	tar.Stdin, tar.Stdout, tar.Stderr = r, os.Stderr, os.Stderr
	if err := tar.Start(); err != nil {
		return err
	}
	r.Close()
	code, err := call(ctx, append(append(argv, "-tar-out", "--"), command...), os.Stdin, w, os.Stderr, objects, modules)
	w.Close()
	terr := tar.Wait()
	if err != nil {
		return err
	}
	if code == 0 && terr != nil {
		return fmt.Errorf("client: extract results into %s: %w", out, terr)
	}
	return statusError(code)
}

// clientExecOut runs exec with its tar stream on a pipe and extracts it into
// dir as the client: the daemon never writes the client's directories.
func clientExecOut(ctx context.Context, name, dir string, command []string) error {
	if err := os.MkdirAll(dir, 0755); err != nil {
		return err
	}
	r, w, err := os.Pipe()
	if err != nil {
		return err
	}
	tar := sessionCommand("tar", "-x", "-C", dir)
	tar.Stdin, tar.Stdout, tar.Stderr = r, os.Stderr, os.Stderr
	if err := tar.Start(); err != nil {
		return err
	}
	r.Close()
	code, err := call(ctx, append([]string{"exec", "-project", name, "-tar-out", "--"}, command...), os.Stdin, w, os.Stderr)
	w.Close()
	terr := tar.Wait()
	if err != nil {
		return err
	}
	if code == 0 && terr != nil {
		return fmt.Errorf("client: extract results into %s: %w", dir, terr)
	}
	return statusError(code)
}

// capture runs a request and returns its standard output.
func capture(ctx context.Context, argv []string) (string, error) {
	r, w, err := os.Pipe()
	if err != nil {
		return "", err
	}
	var out bytes.Buffer
	read := make(chan struct{})
	go func() { _, _ = io.Copy(&out, r); close(read) }()
	code, err := callRequest(ctx, controlRequest{Argv: argv, Quiet: true}, os.Stdin, w, os.Stderr)
	w.Close()
	<-read
	r.Close()
	if err == nil && code != 0 {
		err = statusError(code)
	}
	return out.String(), err
}

// gitOutputStderr is gitOutput with git's own stderr captured: a client-side
// failure names the operation, the directory it ran in and what git said (I2),
// instead of git's words going to the client's stderr unattributed.
func gitOutputStderr(dir string, args ...string) (string, string, error) {
	cmd := sessionCommand("git", args...)
	cmd.Dir = dir
	var errbuf bytes.Buffer
	cmd.Stderr = &errbuf
	out, err := cmd.Output()
	if err != nil {
		cwd, cerr := os.Getwd()
		if cerr != nil {
			cwd = "unreadable: " + cerr.Error()
		}
		where := dir
		if where == "" {
			where = cwd
		}
		return "", strings.TrimSpace(errbuf.String()), fmt.Errorf("client: git %s in %s failed: %w; git said: %s", strings.Join(args, " "), where, err, strings.TrimSpace(errbuf.String()))
	}
	return strings.TrimSpace(string(out)), strings.TrimSpace(errbuf.String()), nil
}

func gitOutput(dir string, args ...string) (string, error) {
	cmd := sessionCommand("git", args...)
	cmd.Dir, cmd.Stderr = dir, os.Stderr
	out, err := cmd.Output()
	if err != nil {
		return "", fmt.Errorf("git %s: %w", strings.Join(args, " "), err)
	}
	return strings.TrimSpace(string(out)), nil
}

// prepareStreams prepares the object pack of revs (in dir) and the
// submodule packs of commit (in repoDir; old: its parent, or "") as files,
// before any connection to the daemon.
func prepareStreams(dir, repoDir string, revs []string, commit, old string) (*os.File, *os.File, error) {
	pack, wait, err := packObjects(dir, revs...)
	if err != nil {
		return nil, nil, err
	}
	objects, err := prepared(pack, wait, "objects")
	if err != nil {
		return nil, nil, err
	}
	stream, waitModules, err := modulePacks(repoDir, commit, old)
	if err != nil {
		objects.Close()
		return nil, nil, err
	}
	modules, err := prepared(stream, waitModules, "modules")
	if err != nil {
		objects.Close()
		return nil, nil, err
	}
	return objects, modules, nil
}

// prepared reads a stream the client will send (a pack, the submodules'
// tar) completely into an unlinked temporary file before the client
// connects, and returns that file at offset 0: the daemon's idle deadline
// (request_timeout_seconds) then measures only the transfer, not the
// client's preparation (measured on a 26k-file tree: preparing submodule packs at
// host load 469 sent nothing for 10 s and the request was cut off).
func prepared(stream *os.File, wait func() error, what string) (*os.File, error) {
	dir := os.TempDir()
	// O_TMPFILE: the file never has a name, so a kill at any point leaves
	// nothing in the shared directory (R4, slice r4-none: CreateTemp then
	// unlink left a named file when killed in between, and no pass of the
	// engine can sweep a client's TMPDIR). A filesystem without O_TMPFILE
	// is refused with its name: set TMPDIR to one that has it.
	fd, err := unix.Open(dir, unix.O_TMPFILE|unix.O_RDWR|unix.O_CLOEXEC, 0600)
	if err != nil {
		stream.Close()
		_ = wait()
		return nil, fmt.Errorf("client: spool %s in %s (TMPDIR): open an unnamed file (O_TMPFILE): %w", what, dir, err)
	}
	file := os.NewFile(uintptr(fd), filepath.Join(dir, "build-snapshotter-"+what+" (unnamed)"))
	_, copyErr := io.Copy(file, stream)
	// The read end is closed before waiting: a producer still writing (the
	// copy stopped early, e.g. on ENOSPC) then gets EPIPE and exits instead
	// of blocking on a full pipe forever.
	stream.Close()
	waitErr := wait()
	if copyErr != nil {
		file.Close()
		return nil, fmt.Errorf("client: spool %s in %s (TMPDIR): %w", what, dir, copyErr)
	}
	if waitErr != nil {
		file.Close()
		return nil, fmt.Errorf("client: prepare %s: %w", what, waitErr)
	}
	if _, err := file.Seek(0, io.SeekStart); err != nil {
		file.Close()
		return nil, err
	}
	return file, nil
}

// packObjects streams `git pack-objects` of revs from dir into a pipe whose
// read end is returned; wait reports the packer's outcome.
func packObjects(dir string, revs ...string) (*os.File, func() error, error) {
	r, w, err := os.Pipe()
	if err != nil {
		return nil, nil, err
	}
	pack := sessionCommand("git", "pack-objects", "--stdout", "--revs", "--thin", "-q")
	pack.Dir = dir
	pack.Stdin = strings.NewReader(strings.Join(revs, "\n") + "\n")
	pack.Stdout, pack.Stderr = w, os.Stderr
	if err := pack.Start(); err != nil {
		return nil, nil, err
	}
	w.Close()
	return r, pack.Wait, nil
}

// candidateStreams resolves REV in the caller's repository and prepares its
// objects as a thin pack against the project's published line, and its
// submodule packs, as `land` sends them (exec -commit sends the same).
func candidateStreams(ctx context.Context, name, rev string) (string, *os.File, *os.File, error) {
	text, err := capture(ctx, []string{"project", "-project", name})
	if err != nil {
		return "", nil, nil, err
	}
	info := map[string]string{}
	for _, line := range strings.Split(text, "\n") {
		if key, value, ok := strings.Cut(line, "="); ok {
			info[key] = value
		}
	}
	if info["repo"] == "" || info["ref"] == "" {
		return "", nil, nil, fmt.Errorf("client: project %s did not name its repository and ref (got %q)", name, text)
	}
	commit, _, err := gitOutputStderr("", "rev-parse", "--verify", rev+"^{commit}")
	if err != nil {
		return "", nil, nil, err
	}
	// The pack excludes what the published line already has. The canonical
	// repository belongs to the service user: git refuses to read a
	// repository owned by another user unless it is named safe.
	// The tip is read with ls-remote and the objects fetched without
	// writing FETCH_HEAD: several landings (or any other fetch) in one
	// repository must not read each other's FETCH_HEAD (measured: a
	// concurrent fetch made rev-parse FETCH_HEAD fail, exit 128).
	listed, err := gitOutput("", "-c", "safe.directory="+info["repo"], "ls-remote", info["repo"], info["ref"])
	if err != nil {
		return "", nil, nil, err
	}
	tip, _, _ := strings.Cut(listed, "\t")
	if !oidPattern.MatchString(tip) {
		return "", nil, nil, fmt.Errorf("client: the canonical repository has no %s (ls-remote printed %q)", info["ref"], listed)
	}
	if _, err := gitOutput("", "-c", "safe.directory="+info["repo"], "fetch", "-q", "--no-tags", "--no-write-fetch-head", info["repo"], info["ref"]); err != nil {
		return "", nil, nil, err
	}
	exclude := "^" + tip
	if _, err := gitOutput("", "cat-file", "-e", tip+"^{commit}"); err != nil {
		exclude = "" // the line moved since ls-remote: send without exclusion
	}
	revs := []string{commit}
	if exclude != "" {
		revs = append(revs, exclude)
	}
	// A root commit has no parent: all its submodule commits are sent.
	parent, _ := gitOutput("", "rev-parse", "--verify", "--quiet", commit+"^")
	objects, modules, err := prepareStreams("", ".", revs, commit, parent)
	if err != nil {
		return "", nil, nil, err
	}
	return commit, objects, modules, nil
}

// clientLand sends COMMIT (resolved in the caller's repository) as a thin pack
// against the published line and lands it; the daemon prints the published
// OID. Following the line in a developer repository is the project's own
// business.
func clientLand(ctx context.Context, args []string) error {
	flags := flag.NewFlagSet("land", flag.ContinueOnError)
	name := flags.String("project", "", "project name")
	if err := flags.Parse(args); err != nil {
		return usageError{err}
	}
	positional := flags.Args()
	if *name == "" || len(positional) < 1 {
		return usageError{errors.New("land requires -project P COMMIT [ARG...]")}
	}
	commit, objects, modules, err := candidateStreams(ctx, *name, positional[0])
	if err != nil {
		return err
	}
	code, err := call(ctx, append([]string{"land", "-project", *name, "-objects-fd", "3", "-modules-fd", "4", commit}, positional[1:]...),
		os.Stdin, os.Stdout, os.Stderr, objects, modules)
	objects.Close()
	modules.Close()
	if err != nil {
		return err
	}
	return statusError(code)
}

// clientUp sends the project file (and, with --source, the source's HEAD as
// the first published commit of a new project) to the daemon.
func clientUp(ctx context.Context, args []string) error {
	flags := flag.NewFlagSet("up", flag.ContinueOnError)
	file := flags.String("f", "overlayfs-pipeline.yml", "project file")
	source := flags.String("source", "", "repository whose HEAD becomes the first published commit of a new project")
	if err := flags.Parse(args); err != nil {
		return usageError{err}
	}
	data, err := os.Open(*file)
	if err != nil {
		return fmt.Errorf("client: read project file: %w", err)
	}
	defer data.Close()
	if *source == "" {
		return relay(ctx, []string{"up", "-file-fd", "3"}, data)
	}
	tip, err := gitOutput(*source, "rev-parse", "--verify", "HEAD^{commit}")
	if err != nil {
		return err
	}
	objects, modules, err := prepareStreams(*source, *source, []string{tip}, tip, "")
	if err != nil {
		return err
	}
	code, err := call(ctx, []string{"up", "-file-fd", "3", "-objects-fd", "4", "-modules-fd", "5", "-tip", tip}, os.Stdin, os.Stdout, os.Stderr, data, objects, modules)
	objects.Close()
	modules.Close()
	if err != nil {
		return err
	}
	return statusError(code)
}

// receiveObjects indexes a client's pack in a quarantine directory (as git
// receive-pack does) and moves the pack into the repository only once it is
// complete: index-pack writes its temporary pack where it does not clean it
// up when it is killed, and a client that hangs up kills it.
func receiveObjects(repo string, objects *os.File) error {
	defer objects.Close()
	return receiveObjectsFrom(repo, objects)
}

// receiveObjectsFrom is receiveObjects for any reader.
func receiveObjectsFrom(repo string, objects io.Reader) error {
	store := filepath.Join(repo, "objects")
	quarantine, err := os.MkdirTemp(store, "incoming-")
	if err != nil {
		return fmt.Errorf("receive objects: create quarantine in %s: %w", store, err)
	}
	defer os.RemoveAll(quarantine)
	// --strict: fsck every object, so a tree with "..", ".git" or an absolute
	// name (which would write outside a worktree layer) never enters.
	index := sessionCommand("git", "-C", repo, "index-pack", "--stdin", "--fix-thin", "--strict")
	index.Env = append(os.Environ(), "GIT_OBJECT_DIRECTORY="+quarantine, "GIT_ALTERNATE_OBJECT_DIRECTORIES="+store)
	var indexErr bytes.Buffer
	index.Stdin, index.Stdout, index.Stderr = objects, io.Discard, &indexErr
	if err := os.MkdirAll(filepath.Join(quarantine, "pack"), 0750); err != nil {
		return err
	}
	if err := index.Run(); err != nil {
		return fmt.Errorf("receive objects into %s: %w: %s", repo, err, strings.TrimSpace(indexErr.String()))
	}
	// The .idx last: git uses a pack once its index exists.
	packs, err := filepath.Glob(filepath.Join(quarantine, "pack", "*"))
	if err != nil {
		return err
	}
	slices.SortFunc(packs, func(a, b string) int {
		return strings.Compare(fmt.Sprint(strings.HasSuffix(a, ".idx"), a), fmt.Sprint(strings.HasSuffix(b, ".idx"), b))
	})
	for _, file := range packs {
		if err := os.Rename(file, filepath.Join(store, "pack", filepath.Base(file))); err != nil {
			return fmt.Errorf("receive objects: move %s into %s: %w", file, store, err)
		}
	}
	return nil
}

// generationOf is the snapshot of the nearest first-parent ancestor of the
// published line (its tip first) that has one in the project's current epoch,
// named <project>.<epoch>.git-<oid> (or its flat- checkpoint); "" when none of
// the 256 nearest has.
func generationOf(ctx context.Context, p *project, records map[string]snapshots.Info) (string, error) {
	// Bounded by ctx (a sweep's sweep_timeout_seconds): a hung git ends with it.
	if err := sessionCommandContext(ctx, "git", "-C", p.repo, "rev-parse", "--verify", "--quiet", publishedRef).Run(); err != nil {
		if ctx.Err() != nil {
			return "", ctx.Err()
		}
		return "", nil // nothing published
	}
	out, err := sessionCommandContext(ctx, "git", "-C", p.repo, "rev-list", "--first-parent", "--max-count=256", publishedRef, "--").Output()
	if err != nil {
		return "", fmt.Errorf("project %s: list the history of %s: %w", p.name, publishedRef, err)
	}
	for _, oid := range strings.Fields(string(out)) {
		name := p.prefix(p.state.Epoch) + oid
		for _, candidate := range []string{name, "flat-" + name} {
			if info, ok := records[candidate]; ok && info.Kind == snapshots.KindCommitted {
				return name, nil
			}
		}
	}
	return "", nil
}

func projectNames(cfg *Config) ([]string, error) {
	if cfg.Projects == "" {
		return nil, nil
	}
	files, err := filepath.Glob(filepath.Join(cfg.Projects, "*.json"))
	if err != nil {
		return nil, err
	}
	var names []string
	for _, file := range files {
		names = append(names, strings.TrimSuffix(filepath.Base(file), ".json"))
	}
	return names, nil
}

// projectGenerations lists the generation of every project that is up: a
// sweep protects them (derived from the canonical repositories, so nothing can
// go stale).
func projectGenerations(ctx context.Context, cfg *Config, records map[string]snapshots.Info) ([]string, error) {
	names, err := projectNames(cfg)
	if err != nil {
		return nil, err
	}
	var generations []string
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil {
			return nil, err
		}
		if p.state.Down {
			continue
		}
		generation, err := generationOf(ctx, p, records)
		if err != nil {
			return nil, err
		}
		if generation != "" {
			generations = append(generations, generation)
		}
	}
	return generations, nil
}

func walkRecords(ctx context.Context, sn snapshots.Snapshotter) (map[string]snapshots.Info, error) {
	records := map[string]snapshots.Info{}
	err := sn.Walk(ctx, func(_ context.Context, info snapshots.Info) error { records[info.Name] = info; return nil })
	return records, err
}

// printGeneration prints the generation of the project's published line.
func printGeneration(ctx context.Context, cfg *Config, name string) error {
	p, err := loadProject(cfg, name)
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
	generation, err := generationOf(ctx, p, records)
	if err != nil {
		return err
	}
	if generation == "" {
		return fmt.Errorf("project %s: no snapshot of its published line in epoch %d; the service recorded it", name, p.state.Epoch)
	}
	fmt.Fprintln(clientStdout, generation)
	return nil
}

// stateLock guards the decisions that pair a project's record with its
// published line; held only for short critical sections.
func stateLock(cfg *Config, name string, how int) (*os.File, error) {
	return lockFile(cfg, "project-"+name+".lock", how, cfg.lockTimeout(), "project "+name+" state")
}

// upLock serializes up, down and the restore of one project as a whole. It
// never waits: while one holds it, another ends at once with 75 naming the
// holder's operation, pid and start (a second up used to wait up to
// publication_wait_seconds, and nine concurrent ups queued on 2026-12-08).
// WHAT is shown to others while this one holds it (status, ps).
type heldUpLock struct {
	file   *os.File
	marker string
}

func (h *heldUpLock) Close() error {
	_ = os.Remove(h.marker)
	return h.file.Close()
}

func upMarkerPath(cfg *Config, name string) string {
	return filepath.Join(cfg.State, "runtime", name+".up.json")
}

// upActivity is what holds the project's up lock now ("bringing up, pid N,
// since T"), or "" (a marker left by a killed holder is not shown).
func upActivity(cfg *Config, name string) string {
	data, err := os.ReadFile(upMarkerPath(cfg, name))
	if err != nil {
		return ""
	}
	var held struct {
		What  string `json:"what"`
		PID   int    `json:"pid"`
		Since string `json:"since"`
	}
	if json.Unmarshal(data, &held) != nil {
		return ""
	}
	file, err := os.OpenFile(filepath.Join(cfg.lockDir(), "project-"+name+".up.lock"), os.O_RDWR|syscall.O_CLOEXEC, 0)
	if err != nil {
		return ""
	}
	defer file.Close()
	if unix.Flock(int(file.Fd()), unix.LOCK_EX|unix.LOCK_NB) == nil {
		return "" // nobody holds it: a stale marker
	}
	return fmt.Sprintf("%s, pid %d, since %s", held.What, held.PID, held.Since)
}

func upLock(cfg *Config, name, what string) (*heldUpLock, error) {
	file, err := lockFile(cfg, "project-"+name+".up.lock", unix.LOCK_EX, 0, "project "+name)
	if err != nil {
		var held struct {
			What  string `json:"what"`
			PID   int    `json:"pid"`
			Since string `json:"since"`
		}
		if data, rerr := os.ReadFile(upMarkerPath(cfg, name)); rerr == nil && json.Unmarshal(data, &held) == nil {
			return nil, refusal{fmt.Errorf("project %s: %s since %s (pid %d); retry when it is done", name, held.What, held.Since, held.PID)}
		}
		return nil, refusal{fmt.Errorf("project %s: another up, down or restore is running (%v); retry when it is done", name, err)}
	}
	marker := upMarkerPath(cfg, name)
	_ = os.MkdirAll(filepath.Dir(marker), 0700)
	data, _ := json.Marshal(map[string]any{"what": what, "pid": os.Getpid(), "since": time.Now().UTC().Format(time.RFC3339)})
	if err := writeAtomic(marker, append(data, '\n')); err != nil {
		file.Close()
		return nil, err
	}
	return &heldUpLock{file: file, marker: marker}, nil
}

// execDir holds the private directories of `exec -commit` requests of
// every project, in the service's state (0700, never bound into builds):
// <state>/exec/<project>/exec-*/{repo.git,modules/} with a lease
// exec-*.lease each. Only the request's own directory is bound into its
// build, read-only (OVERLAY_LAND_EXEC_DIR); other builds of the project and
// other users never see a candidate's contents.
func execDir(cfg *Config) string { return filepath.Join(cfg.State, "exec") }

func (p *project) execRepoDir() string { return filepath.Join(execDir(p.cfg), p.name) }

// execCandidate builds an unpublished commit: its objects go into a private
// repository of this request (its own object store, the canonical one as an
// alternate, the commit referenced only there), its submodule commits into
// private mirrors (each borrowing the shared mirror's objects), never into
// the canonical repository or the shared mirrors; no ref, record or train
// changes. The private directory is removed when the request ends; one left
// by a request killed outright is removed at the daemon's start, every
// reap interval, or by the next exec -commit (its lease is free).
func (p *project) execCandidate(ctx context.Context, cfg *Config, commit string, objectsFD, modulesFD int, args, command []string) error {
	if !oidPattern.MatchString(commit) {
		return usageError{fmt.Errorf("exec -commit %q: a full commit id is required", commit)}
	}
	if objectsFD < 0 {
		return usageError{errors.New("exec -commit requires -objects-fd (the client sends the commit's objects)")}
	}
	if err := p.checkQuota(ctx); err != nil {
		return err
	}
	objects, err := spool(cfg, objectsFD, "objects")
	if err != nil {
		return err
	}
	var modules *os.File
	if modulesFD >= 0 {
		if modules, err = spool(cfg, modulesFD, "modules"); err != nil {
			objects.Close()
			return err
		}
	}
	if err := os.MkdirAll(p.execRepoDir(), 0700); err != nil {
		return err
	}
	sweepExecDirs(cfg)
	// The lease first (created and locked), then the directory it names:
	// a sweep never sees a directory without its locked lease.
	lease, err := os.CreateTemp(p.execRepoDir(), "exec-*.lease")
	if err != nil {
		return err
	}
	if err := unix.Flock(int(lease.Fd()), unix.LOCK_EX); err != nil {
		lease.Close()
		os.Remove(lease.Name())
		return err
	}
	dir := strings.TrimSuffix(lease.Name(), ".lease")
	defer func() {
		os.RemoveAll(dir)
		os.Remove(lease.Name())
		lease.Close()
	}()
	if err := os.Mkdir(dir, 0700); err != nil {
		return err
	}
	repo := filepath.Join(dir, "repo.git")
	testPause("exec-repo-created")
	if err := initBorrowing(repo, filepath.Join(p.repo, "objects")); err != nil {
		return err
	}
	if err := receiveObjects(repo, objects); err != nil {
		return err
	}
	if out, err := sessionCommand("git", "-C", repo, "update-ref", "refs/pipeline/exec", commit).CombinedOutput(); err != nil {
		return usageError{fmt.Errorf("exec -commit: %s is not a commit the client sent: %v: %s", commit, err, strings.TrimSpace(string(out)))}
	}
	// The shared mirrors' objects the candidate borrows stay pinned while it
	// builds (the marker names the private repository); its own submodule
	// commits go into private mirrors only.
	live, err := p.holdModulesIn(commit, repo)
	if err != nil {
		return err
	}
	defer live.Close()
	private := *p
	private.modulesOverride = filepath.Join(dir, "modules")
	if err := private.privateMirrors(repo, commit, ""); err != nil {
		return err
	}
	if modules != nil {
		if err := private.receiveModules(modules); err != nil {
			return err
		}
		// Nested submodules of the received commits.
		if err := private.privateMirrors(repo, commit, ""); err != nil {
			return err
		}
	}
	if err := private.checkModules(repo, commit, ""); err != nil {
		return err
	}
	os.Setenv("OVERLAY_LAND_EXEC_DIR", dir)
	os.Setenv("OVERLAY_LAND_EXEC_REPO", repo)
	os.Setenv("OVERLAY_LAND_EXEC_MODULES", private.modulesOverride)
	return p.exec(ctx, append(append(args, "--commit", commit, "--"), command...))
}

// initBorrowing creates a bare repository whose object store borrows from
// objects (an alternate): it holds only what is added to it.
func initBorrowing(repo, objects string) error {
	if out, err := sessionCommand("git", "init", "-q", "--bare", repo).CombinedOutput(); err != nil {
		return fmt.Errorf("init %s: %w: %s", repo, err, out)
	}
	if out, err := sessionCommand("git", "-C", repo, "config", "uploadpack.allowAnySHA1InWant", "true").CombinedOutput(); err != nil {
		return fmt.Errorf("configure %s: %w: %s", repo, err, out)
	}
	if err := setGitFsync(repo); err != nil {
		return err
	}
	if objects == "" {
		return nil
	}
	return os.WriteFile(filepath.Join(repo, "objects", "info", "alternates"), []byte(objects+"\n"), 0600)
}

// privateMirrors creates, for every submodule the commit names
// (recursively, as far as the commits are known), a private mirror that
// borrows the shared mirror's objects, so the build finds every submodule
// under one private root.
func (p *project) privateMirrors(dir, commit, prefix string) error {
	links, err := gitlinks(dir, commit)
	if err != nil {
		return err
	}
	shared := project{cfg: p.cfg, name: p.name}
	for _, l := range links {
		mirror := p.mirrorPath(prefix + l.path)
		if err := p.privateMirror(shared, prefix+l.path); err != nil {
			return err
		}
		if _, err := gitIn(mirror, "cat-file", "-e", l.commit+"^{commit}"); err == nil {
			if err := p.privateMirrors(mirror, l.commit, prefix+l.path+"/"); err != nil {
				return err
			}
		}
	}
	return nil
}

// privateMirror creates the private mirror of modPath (if missing), borrowing
// the shared mirror's objects when there is one.
func (p *project) privateMirror(shared project, modPath string) error {
	mirror := p.mirrorPath(modPath)
	if dirExists(mirror) {
		return nil
	}
	if err := os.MkdirAll(filepath.Dir(mirror), 0700); err != nil {
		return err
	}
	borrow := ""
	if sharedMirror := shared.mirrorPath(modPath); dirExists(sharedMirror) {
		borrow = filepath.Join(sharedMirror, "objects")
	}
	return initBorrowing(mirror, borrow)
}

// sweepExecDirs removes the private directories of exec -commit requests
// that ended without removing them (killed outright): their lease is free.
func sweepExecDirs(cfg *Config) {
	leases, _ := filepath.Glob(filepath.Join(execDir(cfg), "*", "exec-*.lease"))
	for _, name := range leases {
		f, err := os.OpenFile(name, os.O_RDWR, 0)
		if err != nil {
			continue
		}
		if unix.Flock(int(f.Fd()), unix.LOCK_EX|unix.LOCK_NB) == nil {
			os.RemoveAll(strings.TrimSuffix(name, ".lease"))
			os.Remove(name)
		}
		f.Close()
	}
}

// execLock is held shared by every exec of the project; down takes it
// exclusively once running ones are cancelled.
func execLock(cfg *Config, name string, how int, timeout time.Duration) (*os.File, error) {
	return lockFile(cfg, "project-"+name+".exec.lock", how, timeout, "project "+name+" exec")
}

// exec runs a command at the project's tip while the project is up: it holds
// the exec lock shared (down waits for it exclusively) and cancels the
// command (SIGTERM, then SIGKILL after cleanup_timeout_seconds) as soon as
// it sees the project down, which for a project already down is at once.
func (p *project) exec(ctx context.Context, args []string) error {
	lock, err := execLock(p.cfg, p.name, unix.LOCK_SH, p.cfg.lockTimeout())
	if err != nil {
		return err
	}
	defer lock.Close()
	// Only the record's Down flag means down; a record that cannot be read
	// is a read failure, reported with its cause.
	checkDown := func() (bool, error) {
		current, err := loadProject(p.cfg, p.name)
		if err != nil {
			return false, err
		}
		return current.state.Down, nil
	}
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	plain, err := p.adapterCmd(p.state.Epoch, args...)
	if err != nil {
		return err
	}
	cmd := sessionCommandContext(ctx, plain.Path, plain.Args[1:]...)
	cmd.Env, cmd.Dir = plain.Env, plain.Dir
	cmd.Stdin, cmd.Stdout, cmd.Stderr = os.Stdin, os.Stdout, os.Stderr
	cmd.Cancel = func() error { return cmd.Process.Signal(syscall.SIGTERM) }
	cmd.WaitDelay = p.cfg.cleanupTimeout()
	if err := cmd.Start(); err != nil {
		return err
	}
	wentDown := make(chan struct{})
	var readErr error // set before stopped is closed
	stopped := make(chan struct{})
	go func() {
		for ctx.Err() == nil {
			down, err := checkDown()
			if err != nil {
				readErr = err
				close(stopped)
				cancel()
				return
			}
			if down {
				close(wentDown)
				cancel()
				return
			}
			time.Sleep(200 * time.Millisecond)
		}
	}()
	err = cmd.Wait()
	select {
	case <-wentDown:
		return refusal{fmt.Errorf("project %s is down; exec cancelled", p.name)}
	case <-stopped:
		return fmt.Errorf("exec cancelled: could not read the record of project %s to check that it is still up: %w", p.name, readErr)
	default:
	}
	return err
}

// pipelineDirs are the pipeline's own directories, which no project file may
// name, overlap or mount.
func pipelineDirs(cfg *Config) []string {
	var dirs []string
	for _, own := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects, cfg.WorktreeLayers, filepath.Dir(cfg.Socket), filepath.Dir(cfg.LogFile), filepath.Dir(cfg.Control)} {
		if own != "" && own != "." {
			dirs = append(dirs, own)
		}
	}
	return dirs
}

func overlapsDir(a, b string) bool {
	return a == b || strings.HasPrefix(a, b+"/") || strings.HasPrefix(b, a+"/")
}

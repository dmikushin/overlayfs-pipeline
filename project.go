package main

import (
	"bytes"
	"context"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"slices"
	"strings"
	"syscall"

	"github.com/containerd/containerd/v2/core/snapshots"
)

// A project is one canonical bare repository <projects>/<name>.git, written
// only by the service (its locks live inside it), and its settings
// <projects>/<name>.env (owned by root in a deployment), KEY=VALUE
// lines (value verbatim to the end of the line, # comments). Clients name
// only the project; every path and setting comes from these files.
var (
	projectName = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._-]*$`)
	// Settings a project file may set; overlay-land.sh documents them.
	projectKeys = []string{"OVERLAY_LAND_WARM", "OVERLAY_LAND_MAIN_REF", "OVERLAY_LAND_PRESETS",
		"OVERLAY_LAND_OBJECT_SUFFIXES", "OVERLAY_LAND_SEED_TARGETS", "OVERLAY_LAND_PILOT_REF",
		"OVERLAY_LAND_LOCAL_FILES", "OVERLAY_LAND_COVER", "OVERLAY_LAND_CONFIGURE"}
)

type project struct {
	name, repo string
	settings   map[string]string
}

func loadProject(cfg *Config, name string) (*project, error) {
	if cfg.Projects == "" {
		return nil, usageError{fmt.Errorf("config %s has no projects directory", cfg.path)}
	}
	if !projectName.MatchString(name) {
		return nil, usageError{fmt.Errorf("project name %q must match %s", name, projectName)}
	}
	path := filepath.Join(cfg.Projects, name+".env")
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, fmt.Errorf("project %s: read settings: %w", name, err)
	}
	p := &project{name: name, repo: filepath.Join(cfg.Projects, name+".git"), settings: map[string]string{}}
	for n, line := range strings.Split(string(data), "\n") {
		line = strings.TrimSpace(line)
		if line == "" || strings.HasPrefix(line, "#") {
			continue
		}
		key, value, ok := strings.Cut(line, "=")
		if !ok || !slices.Contains(projectKeys, key) {
			return nil, fmt.Errorf("project %s: %s:%d: expected KEY=VALUE with KEY one of %s, got %q", name, path, n+1, strings.Join(projectKeys, " "), line)
		}
		p.settings[key] = value
	}
	return p, nil
}

// environ is the adapter's environment: the service's own environment plus
// the project's settings (later entries win).
func (p *project) environ(cfg *Config) ([]string, error) {
	self, err := os.Executable()
	if err != nil {
		return nil, err
	}
	env := append(os.Environ(), "BUILD_SNAPSHOTTER="+self, configEnv+"="+cfg.path,
		"OVERLAY_LAND_REPO="+p.repo, "OVERLAY_LAND_NAMESPACE="+p.name, "OVERLAY_LAND_LOCK="+filepath.Join(p.repo, "overlay-land.lock"))
	for _, key := range projectKeys {
		if value, ok := p.settings[key]; ok {
			env = append(env, key+"="+value)
		}
	}
	return env, nil
}

// adapter replaces this process with overlay-land.sh installed next to the
// binary, running in the canonical repository.
func (p *project) adapter(cfg *Config, args ...string) error {
	env, err := p.environ(cfg)
	if err != nil {
		return err
	}
	script, err := adapterPath()
	if err != nil {
		return err
	}
	if err := os.Chdir(p.repo); err != nil {
		return fmt.Errorf("project %s: %w", p.name, err)
	}
	logger.Info("running landing adapter", "project", p.name, "args", args)
	return syscall.Exec(script, append([]string{script}, args...), env)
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

// projectCommand runs land, exec, seed and project as the service.
func projectCommand(cfg *Config, command, name string, pilot, tarOut bool, objectsFD int, positional []string) error {
	p, err := loadProject(cfg, name)
	if err != nil {
		return err
	}
	switch command {
	case "project":
		fmt.Printf("repo=%s\nmain_ref=%s\npilot_ref=%s\nlocal_files=%s\n", p.repo, p.settings["OVERLAY_LAND_MAIN_REF"],
			p.settings["OVERLAY_LAND_PILOT_REF"], p.settings["OVERLAY_LAND_LOCAL_FILES"])
		return nil
	case "seed":
		return p.adapter(cfg, "--seed-warm")
	case "exec":
		if len(positional) == 0 {
			return usageError{errors.New("exec requires -project P -- command [args...]")}
		}
		args := []string{"--exec"}
		if tarOut {
			args = append(args, "--tar-out")
		}
		return p.adapter(cfg, append(append(args, "--"), positional...)...)
	}
	// land
	if len(positional) < 2 {
		return usageError{errors.New("land requires -project P [-pilot] COMMIT TARGET...")}
	}
	if objectsFD >= 0 {
		if err := receiveObjects(p.repo, os.NewFile(uintptr(objectsFD), "objects")); err != nil {
			return err
		}
	}
	// The adapter's mode is fixed here, never taken from the request: the
	// daemon has already checked that positional is a commit id and targets.
	args := []string{"--land"}
	if pilot {
		args = append(args, "--pilot")
	}
	return p.adapter(cfg, append(args, positional...)...)
}

// client runs a client command through the daemon.
func client(ctx context.Context, command string, args []string) error {
	switch command {
	case "land":
		return clientLand(ctx, args)
	case "exec":
		flags := flag.NewFlagSet("exec", flag.ContinueOnError)
		name := flags.String("project", "", "project name")
		out := flags.String("o", "", "extract the files the command writes to $OVERLAY_LAND_OUT into this directory")
		if err := flags.Parse(args); err != nil {
			return usageError{err}
		}
		if *out == "" {
			return relay(ctx, append([]string{command}, args...))
		}
		return clientExecOut(ctx, *name, *out, flags.Args())
	}
	return relay(ctx, append([]string{command}, args...))
}

func relay(ctx context.Context, argv []string) error {
	code, err := call(ctx, argv, os.Stdin, os.Stdout, os.Stderr)
	if err != nil {
		return err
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
	tar := exec.Command("tar", "-x", "-C", dir)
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
	code, err := call(ctx, argv, os.Stdin, w, os.Stderr)
	w.Close()
	<-read
	r.Close()
	if err == nil && code != 0 {
		err = fmt.Errorf("client: %s failed with exit status %d", argv[0], code)
	}
	return out.String(), err
}

func gitOutput(args ...string) (string, error) {
	cmd := exec.Command("git", args...)
	cmd.Stderr = os.Stderr
	out, err := cmd.Output()
	if err != nil {
		return "", fmt.Errorf("git %s: %w", strings.Join(args, " "), err)
	}
	return strings.TrimSpace(string(out)), nil
}

// clientLand sends the commit (resolved in the client's repository) as a
// thin pack against the canonical ref, lands it through the daemon, and
// after a publication mirrors the canonical ref into the client's
// repository as the client.
func clientLand(ctx context.Context, args []string) error {
	flags := flag.NewFlagSet("land", flag.ContinueOnError)
	name := flags.String("project", "", "project name")
	pilot := flags.Bool("pilot", false, "land on the project's pilot ref")
	if err := flags.Parse(args); err != nil {
		return usageError{err}
	}
	positional := flags.Args()
	if *name == "" || len(positional) < 2 {
		return usageError{errors.New("land requires -project P [-pilot] COMMIT TARGET...")}
	}
	text, err := capture(ctx, []string{"project", "-project", *name})
	if err != nil {
		return err
	}
	info := map[string]string{}
	for _, line := range strings.Split(text, "\n") {
		if key, value, ok := strings.Cut(line, "="); ok {
			info[key] = value
		}
	}
	ref := info["main_ref"]
	if *pilot {
		ref = info["pilot_ref"]
	}
	if info["repo"] == "" || ref == "" {
		return fmt.Errorf("client: project %s did not name its repository and ref (got %q)", *name, text)
	}
	commit, err := gitOutput("rev-parse", "--verify", positional[0]+"^{commit}")
	if err != nil {
		return err
	}
	// The pack excludes what the canonical ref already has.
	// The canonical repository belongs to the service user: git refuses to
	// read a repository owned by another user unless it is named safe.
	if _, err := gitOutput("-c", "safe.directory="+info["repo"], "fetch", "-q", "--no-tags", info["repo"], ref); err != nil {
		return err
	}
	tip, err := gitOutput("rev-parse", "--verify", "FETCH_HEAD^{commit}")
	if err != nil {
		return err
	}
	r, w, err := os.Pipe()
	if err != nil {
		return err
	}
	pack := exec.Command("git", "pack-objects", "--stdout", "--revs", "--thin", "-q")
	pack.Stdin = strings.NewReader(commit + "\n^" + tip + "\n")
	pack.Stdout, pack.Stderr = w, os.Stderr
	if err := pack.Start(); err != nil {
		return err
	}
	w.Close()
	argv := []string{"land", "-project", *name, "-objects-fd", "3"}
	if *pilot {
		argv = append(argv, "-pilot")
	}
	code, err := call(ctx, append(append(argv, commit), positional[1:]...), os.Stdin, os.Stdout, os.Stderr, r)
	r.Close()
	if perr := pack.Wait(); perr != nil && err == nil && code == 0 {
		return fmt.Errorf("client: git pack-objects: %w", perr)
	}
	if err != nil || code != 0 {
		if err == nil {
			err = statusError(code)
		}
		return err
	}
	// Bring the client's repository along; a failure here does not undo the
	// publication, and the next landing's client catches up.
	script, err := adapterPath()
	if err == nil {
		mirror := exec.Command(script, append([]string{"--mirror", info["repo"], ref}, strings.Fields(info["local_files"])...)...)
		mirror.Stdout, mirror.Stderr = os.Stderr, os.Stderr
		err = mirror.Run()
	}
	if err != nil {
		fmt.Fprintf(os.Stderr, "build-snapshotter: published; mirroring %s into this repository failed: %v\n", ref, err)
	}
	return nil
}

// receiveObjects indexes the client's thin pack in a quarantine directory
// (as git receive-pack does) and moves the pack into the repository only once
// it is complete: index-pack writes its temporary pack where it does not
// clean it up when it is killed, and a client that hangs up kills it.
func receiveObjects(repo string, objects *os.File) error {
	defer objects.Close()
	store := filepath.Join(repo, "objects")
	quarantine, err := os.MkdirTemp(store, "incoming-")
	if err != nil {
		return fmt.Errorf("land: create quarantine in %s: %w", store, err)
	}
	defer os.RemoveAll(quarantine)
	index := exec.Command("git", "-C", repo, "index-pack", "--stdin", "--fix-thin")
	index.Env = append(os.Environ(), "GIT_OBJECT_DIRECTORY="+quarantine, "GIT_ALTERNATE_OBJECT_DIRECTORIES="+store)
	index.Stdin, index.Stdout, index.Stderr = objects, io.Discard, os.Stderr
	if err := os.MkdirAll(filepath.Join(quarantine, "pack"), 0750); err != nil {
		return err
	}
	if err := index.Run(); err != nil {
		return fmt.Errorf("land: store the client's objects in %s: %w", repo, err)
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
			return fmt.Errorf("land: move %s into %s: %w", file, store, err)
		}
	}
	return nil
}

// generationOf is the snapshot of the nearest first-parent ancestor of ref (ref
// itself first) in the project's canonical repository that has one, named
// <project>.git-<oid> (or its flat- checkpoint); "" when none of the 256
// nearest has.
func generationOf(p *project, records map[string]snapshots.Info, ref string) (string, error) {
	out, err := exec.Command("git", "-C", p.repo, "rev-list", "--first-parent", "--max-count=256", ref, "--").Output()
	if err != nil {
		return "", fmt.Errorf("project %s: list the history of %s: %w", p.name, ref, err)
	}
	for _, oid := range strings.Fields(string(out)) {
		name := p.name + ".git-" + oid
		for _, candidate := range []string{name, "flat-" + name} {
			if info, ok := records[candidate]; ok && info.Kind == snapshots.KindCommitted {
				return name, nil
			}
		}
	}
	return "", nil
}

// projectGenerations lists the generation of every project's published refs.
func projectGenerations(cfg *Config, records map[string]snapshots.Info) ([]string, error) {
	if cfg.Projects == "" {
		return nil, nil
	}
	files, err := filepath.Glob(filepath.Join(cfg.Projects, "*.env"))
	if err != nil {
		return nil, err
	}
	var names []string
	for _, file := range files {
		p, err := loadProject(cfg, strings.TrimSuffix(filepath.Base(file), ".env"))
		if err != nil {
			return nil, err
		}
		for _, key := range []string{"OVERLAY_LAND_MAIN_REF", "OVERLAY_LAND_PILOT_REF"} {
			ref := p.settings[key]
			if ref == "" {
				continue
			}
			if exec.Command("git", "-C", p.repo, "rev-parse", "--verify", "--quiet", ref).Run() != nil {
				continue // not published yet
			}
			name, err := generationOf(p, records, ref)
			if err != nil {
				return nil, err
			}
			if name != "" {
				names = append(names, name)
			}
		}
	}
	return names, nil
}

// printGeneration prints the generation of the project's main ref.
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
	records := map[string]snapshots.Info{}
	if err := sn.Walk(ctx, func(_ context.Context, info snapshots.Info) error { records[info.Name] = info; return nil }); err != nil {
		return err
	}
	generation, err := generationOf(p, records, p.settings["OVERLAY_LAND_MAIN_REF"])
	if err != nil {
		return err
	}
	if generation == "" {
		return fmt.Errorf("project %s: no snapshot for any of the 256 first-parent ancestors of %s; seed it", name, p.settings["OVERLAY_LAND_MAIN_REF"])
	}
	fmt.Println(generation)
	return nil
}

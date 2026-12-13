package engine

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
	"sort"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
	"gopkg.in/yaml.v3"
)

// A project is declared by its own file, overlayfs-pipeline.yml (the
// docker-compose analogue). The service only supplies workspaces: up
// materializes the source of the project's commit as a snapshot at the
// project's path (a checkout, no project code runs) and folders stand on it.
// Verification and publication belong to ordinary Git remotes and their own
// hooks, never to the service. The service keeps, under its projects
// directory:
//
//	<project>.git    the canonical bare repository; publishedRef is the
//	                 commit whose source up materialized (internal)
//	<project>.json   the project's one state record: the accepted project
//	                 file, the active epoch and the down flag, replaced
//	                 atomically and changed only under the project's state lock
//
// Decisions that pair the record with the published line (epoch activation,
// a sweep's protected generations) are made under the state lock
// (locks/project-<project>.lock); up and down as a whole are serialized by
// locks/project-<project>.up.lock.
//
// Snapshots of a project are named <project>.<epoch>.git-<oid>; the epoch
// changes when a changed path requires a new checkout, so the old
// generation keeps serving until the new one is committed.
const publishedRef = "refs/heads/published"

// projectName: a project's name is a directory and file name (projects/<name>.json,
// <name>.git, its lock files) and is quoted in refusals, so it is bounded:
// maxProjectName characters of a-z, 0-9 and '-', not starting with '-'. The
// request schemas (daemon.go) and the project file share this one pattern.
const maxProjectName = 64

var projectName = regexp.MustCompile(fmt.Sprintf(`^[a-z0-9][a-z0-9-]{0,%d}$`, maxProjectName-1))

// projectNameRule states projectName for a refusal.
var projectNameRule = fmt.Sprintf("%s (a-z, 0-9 and '-', at most %d characters)", projectName, maxProjectName)

type projectFile struct {
	Version int    `yaml:"version"`
	Project string `yaml:"project"`
	// Path: where the project tree appears in its folders (absolute, under
	// config project_paths). The service only supplies workspaces there;
	// verification and publication belong to ordinary Git remotes and hooks.
	Path string `yaml:"path"`
	// Folder bounds the project's agent folders (folder.go).
	Folder *folderSpec `yaml:"folder"`
	// Restart is the restart policy (as compose's restart:): unless-stopped
	// (default) or no; see storeloss.go.
	Restart string `yaml:"restart"`
}

// folderSpec: a folder's upper cap (the fork's max_upper_bytes, the trash
// not counted; "": Q x default_worktree_reservation_bytes, folderCaps in
// folder.go, which reaches it through cfg.defaultWorktreeReservation), its
// trash bound ("": 1 GiB) and the project's build directories inside
// the tree (BuildDirs: relative to path, e.g. "build", "out/obj").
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
	// shadow and the reaper (A5); folderBuildPaths is the one reader.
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

// defaultIdleReapHours: a folder whose upper did not change for a day is
// past an agent's working session (sessions end within hours; a day also
// spans a night's pause), and R3 still keeps any with unsaved work. With
// ~150 agents the alternative, 0, leaves every abandoned tree pinning its
// layers until someone deletes it by hand (redteam finding 9).
const defaultIdleReapHours = 24.0

// folderIdleReapHours: the project's folder.idle_reap_hours, default 24.
func (p *project) folderIdleReapHours() float64 {
	if f := p.file.Folder; f != nil && f.IdleReapHours != nil {
		return *f.IdleReapHours
	}
	return defaultIdleReapHours
}

// folderBuildPaths: the build directories (folder.build_dirs), relative to
// the tree root, normalized.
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
	slices.Sort(out)
	return out
}

// maxProblems and problemsBudget bound the list of problems a refusal
// carries: problems are listed until maxProblems are listed or the next one
// would take the list past problemsBudget bytes, whichever comes first; the
// first is always listed (cut to the budget if it alone exceeds it), then how
// many more there are. The size counted is the one the client receives:
// joinProblems counts each problem as its bytes inside a JSON string (each
// '<' of a quoted value is six bytes there) plus the "; " before it;
// decodeError counts the same for each line plus the two spaces it is
// indented by, the header included. The problems come from the client's
// file, so their number and size must not set the size of what the client
// receives. A project-file or up refusal reaches the client as the request
// process's log line on its stderr (the reply carries only the exit code);
// that line quotes the message no larger than JSON does, around an envelope
// of at most 260 bytes (request id line, time, level, component, op, request,
// invocation, pid, exit), so 260 + "project file: " + 730 + "; and NNNNN
// more" stays under 1 KiB, and so does a JSON reply carrying the message.
const (
	maxProblems    = 10
	problemsBudget = 730
)

// joinProblems returns PROBLEMS joined by "; " under the bounds above.
func joinProblems(problems []string) string {
	var b strings.Builder
	listed, cut := cappedProblems(&b, "", "; ", "", problems, 0)
	if cut {
		b.Reset()
		b.WriteString(cutProblem(problems[0], problemsBudget-len("; and N more")))
		listed = 1
	}
	if rest := len(problems) - listed; rest > 0 {
		fmt.Fprintf(&b, "; and %d more", rest)
	}
	return b.String()
}

// cappedProblems applies the bounds above to PROBLEMS and writes the listed
// ones into B: HEAD first when it is not empty (it counts as one of the
// maxProblems entries), then each further entry after SEP, INDENT standing for
// the indentation the caller adds to every entry. Nothing is written when the
// first entry alone is over the budget: then cut is true and the caller lists
// that entry cut. The entries are one per error the client must fix: lines
// that name the same key are written once and count as that key's copies, so
// the restatement after the listed entries stays the file's number of errors.
func cappedProblems(b *strings.Builder, indent, sep, head string, problems []string, used int) (listed int, cut bool) {
	entries, copies := collapseRepeats(problems)
	listed = used
	if head != "" {
		b.WriteString(head)
		listed++
	}
	written := head != ""
	for _, p := range entries {
		if listed >= maxProblems {
			break
		}
		cost := jsonSize(p) + len(indent)
		if written {
			cost += jsonSize(sep)
		}
		if cost+sizeOf(b) > problemsBudget && written {
			break
		}
		if cost > problemsBudget {
			return 0, true
		}
		if written {
			b.WriteString(sep)
		}
		b.WriteString(p)
		listed += copies[repeatedKey(p)]
		written = true
	}
	return listed, false
}

// sizeOf is the JSON size of what B holds, the amount a refusal carrying B
// spends.
func sizeOf(b *strings.Builder) int { return jsonSize(b.String()) }

// collapseRepeats returns the distinct entries of PROBLEMS in the order of
// their first appearance, and how many lines each one stands for.
func collapseRepeats(problems []string) ([]string, map[string]int) {
	var order []string
	copies := make(map[string]int, len(problems))
	for _, p := range problems {
		key := repeatedKey(p)
		if _, seen := copies[key]; !seen {
			order = append(order, p)
		}
		copies[key]++
	}
	return order, copies
}

// cutProblem returns P as cutJSON to N, then "...(cut)": a problem that may
// quote several clipped values (a path, a root, a pattern), listed whole
// would fill the refusal by itself.
func cutProblem(p string, n int) string {
	return cutJSON(p, n-len("...(cut)")) + "...(cut)"
}

// fullSize: the bytes S takes in a refusal after JSON quoting, as joinProblems
// and decodeError are measured (a separator counts as its bytes).
func fullSize(s string) int { return jsonSize(s) }

// repeatedKey is the part of a decoder line that is not the occurrence: a
// "mapping key ... already defined at line ..." line is the one key it names,
// whatever its two line numbers (yaml.v3 reports N copies of a key as N-1
// errors, each against the copy before it), and any other line is itself. The
// reader made one mistake, so the lines naming one key are written once and
// counted as the copies of that key.
func repeatedKey(line string) string {
	rest := line
	if after, ok := strings.CutPrefix(rest, "line "); ok {
		if i := strings.IndexByte(after, ' '); i >= 0 {
			rest = after[i+1:]
		}
	}
	if i := strings.Index(rest, " at line "); i >= 0 {
		rest = rest[:i]
	}
	return rest
}

// cutJSON returns the longest prefix of s, cut on a rune boundary, whose
// jsonSize is at most n.
func cutJSON(s string, n int) string {
	s = strings.ToValidUTF8(s, "\uFFFD")
	size := 0
	for i, r := range s {
		size += jsonSize(string(r))
		if size > n {
			return s[:i]
		}
	}
	return s
}

// jsonSize: the bytes S takes inside a JSON string (json.Marshal escapes
// '<', '>' and '&' as well as quotes, backslashes and controls).
func jsonSize(s string) int {
	data, _ := json.Marshal(s)
	return len(data) - 2
}

// pathProblems checks the directory a project file names (its path): under an allowed prefix, and never over or around the pipeline's
// own directories.
func pathProblems(cfg *Config, key, dir string) []string {
	if !slices.ContainsFunc(cfg.ProjectPaths, func(prefix string) bool { return strings.HasPrefix(dir, prefix+"/") }) {
		return []string{fmt.Sprintf("%s %q is not under an allowed prefix (config project_paths: %s)", key, clipClient(dir), strings.Join(cfg.ProjectPaths, " "))}
	}
	var problems []string
	for _, own := range pipelineDirs(cfg) {
		if overlapsDir(dir, own) {
			problems = append(problems, fmt.Sprintf("%s %q overlaps the pipeline's directory %s", key, clipClient(dir), own))
		}
	}
	return problems
}

type projectState struct {
	File  string `json:"file"`
	Epoch int    `json:"epoch"`
	Down  bool   `json:"down"`
	// Owner is the uid that created the base (ruling R2): `up --source` run
	// through the control socket records the peer uid here, and a client's
	// `down -purge` is refused unless it comes from that uid. A record without
	// it (an operator's own up, or one from before this field) stays
	// operator-only for purging; nothing is migrated.
	Owner int `json:"owner,omitempty"`
	// Kind is the kind of the base (baseKind, OVERLAY-DESIGN O1). Empty in a
	// record written before the kind existed, and then a git base: every base
	// was a repository then, and a record is never migrated.
	Kind string `json:"kind,omitempty"`
}

// reservedPrefixes are the managed and checkpoint prefixes of snapshot
// names; a project named like them would share their namespace.
var reservedPrefixes = []string{"flat-", "build-", "ckpt-", "arch-", "rest-"}

// parseProjectFile decodes and validates a project file; unknown keys are
// errors.
// unknownFieldNotType rewrites the decoder's "field NAME not found in type
// PACKAGE.STRUCT" lines to "field NAME not found": the struct is the engine's
// own (its package name is not the reader's business and has moved once), the
// field is what the reader wrote and what they must fix. It also names the
// repeated field of "line N: field NAME already set in type PACKAGE.STRUCT"
// as "field NAME not found" — the two share the "field NAME ..." shape.
func unknownFieldNotType(line string) string {
	for _, suffix := range []string{" not found in type ", " already set in type "} {
		if i := strings.Index(line, suffix); i >= 0 {
			return line[:i] + " not found"
		}
	}
	return line
}

// decodeError joins the decoder's errors the way joinProblems joins a
// schema refusal: cappedProblems writes them under the same maxProblems and
// problemsBudget, the header as its first line, one per line as the decoder
// reported it, then "; and N more". How many lines the decoder reports is its
// business and unbounded (one per repeated key, N-1 of them, and a key is as
// long as the client's file makes it); the refusal's size is not.
func decodeError(err error) string {
	text := err.Error()
	const header = "yaml: unmarshal errors:"
	if !strings.HasPrefix(text, header) {
		return unknownFieldNotType(text)
	}
	var lines []string
	for _, line := range strings.Split(text[len(header):], "\n") {
		if line = strings.TrimPrefix(line, "  "); line != "" {
			lines = append(lines, unknownFieldNotType(line))
		}
	}
	if len(lines) == 0 {
		return header
	}
	// The bounds are on the lines the client reads: the header is one of them,
	// written here, and the restatement "and N more" is budgeted for as one
	// more line so that adding it cannot take the refusal past the budget.
	const indent = "  "
	sep := "\n" + indent
	var b strings.Builder
	listed, cut := cappedProblems(&b, indent, sep, header, lines, 0)
	if cut {
		b.Reset()
		b.WriteString(header)
		b.WriteString(sep)
		b.WriteString(cutProblem(lines[0], problemsBudget-len(header)-len(sep)-len(indent)))
	}
	if omitted := len(lines) - listed; omitted > 0 {
		b.WriteString(fmt.Sprintf(sep+"and %d more", omitted))
	}
	return b.String()
}

func parseProjectFile(cfg *Config, data []byte) (*projectFile, error) {
	decoder := yaml.NewDecoder(bytes.NewReader(data))
	decoder.KnownFields(true)
	var file projectFile
	if err := decoder.Decode(&file); err != nil {
		// The decoder names the Go type it could not fill ("field landing not
		// found in type main.projectFile"): that type is engine-internal, its
		// package moved once already, and a reader wants the field's name, not
		// the struct's. The fragment goes, the field stays.
		return nil, usageError{fmt.Errorf("project file: %w", errors.New(decodeError(err)))}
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
		problems = append(problems, fmt.Sprintf("restart must be no or unless-stopped, got %q", clipClient(file.Restart)))
	}
	if !projectName.MatchString(file.Project) {
		problems = append(problems, fmt.Sprintf("project %q must match %s", clipClient(file.Project), projectNameRule))
	}
	for _, prefix := range reservedPrefixes {
		if strings.HasPrefix(file.Project, prefix) {
			problems = append(problems, fmt.Sprintf("project %q starts with %s, a reserved snapshot prefix", clipClient(file.Project), prefix))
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
				problems = append(problems, fmt.Sprintf("folder.build_dirs entry %q must be a clean relative path inside the tree (not the root, no \"..\", \":\" or \",\")", clipClient(d)))
			}
		}
	}
	if file.Path != "" {
		if !absolute(file.Path) {
			problems = append(problems, fmt.Sprintf("path %q must be an absolute canonical path", clipClient(file.Path)))
		} else {
			problems = append(problems, pathProblems(cfg, "path", file.Path)...)
		}
	}
	if len(problems) != 0 {
		return nil, usageError{fmt.Errorf("project file: %s", joinProblems(problems))}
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
		return 0, fmt.Errorf("size %q must be a positive number with an optional K, M, G or T", clipClient(text))
	}
	return value * multiplier, nil
}

type project struct {
	name, repo string
	file       *projectFile
	state      projectState
	cfg        *Config
}

func projectsDir(cfg *Config) (string, error) {
	if cfg.Projects == "" {
		return "", usageError{fmt.Errorf("config %s has no projects directory", cfg.path)}
	}
	return cfg.Projects, nil
}

func (p *project) recordPath() string { return filepath.Join(p.cfg.Projects, p.name+".json") }
func (p *project) modulesDir() string { return filepath.Join(p.cfg.Projects, p.name+".modules") }

// prefix names the project's snapshots of one epoch.
func (p *project) prefix(epoch int) string { return fmt.Sprintf("%s.%d.git-", p.name, epoch) }

func loadProject(cfg *Config, name string) (*project, error) {
	dir, err := projectsDir(cfg)
	if err != nil {
		return nil, err
	}
	if !projectName.MatchString(name) {
		return nil, usageError{fmt.Errorf("project name %q must match %s", clipClient(name), projectNameRule)}
	}
	p := &project{name: name, repo: filepath.Join(dir, name+".git"), cfg: cfg}
	data, err := os.ReadFile(p.recordPath())
	if errors.Is(err, os.ErrNotExist) {
		return nil, noProjectError{name}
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

// noProjectError: the project has no record (never brought up, or purged).
type noProjectError struct{ name string }

func (e noProjectError) Error() string {
	return fmt.Sprintf("project %s does not exist on this service", e.name)
}
func (e noProjectError) Is(target error) bool { return target == os.ErrNotExist }

// A stored project whose record or file does not load (a file written for an
// older release, a torn record) is broken for itself only. A request for that
// project fails with the load error (loadProject); a pass over every project
// (maintenance, recovery, the space loop, pins, releases) skips it and serves
// the others, and ps and status name it with the error (brokenProjects).
//
// The skip is logged when a project breaks or its error changes and again
// when it loads, not on every pass: the daemon's passes run every second.
var brokenLogged = struct {
	sync.Mutex
	errs map[string]string
}{errs: map[string]string{}}

// skipBrokenProject records that PASS skips stored project NAME, which does
// not load (ERR). A project that no longer exists (purged meanwhile) is not
// broken and is skipped silently.
func skipBrokenProject(pass, name string, err error) {
	if errors.Is(err, os.ErrNotExist) {
		return
	}
	brokenLogged.Lock()
	defer brokenLogged.Unlock()
	if brokenLogged.errs[name] == err.Error() {
		return
	}
	brokenLogged.errs[name] = err.Error()
	logger.Error("stored project skipped: it does not load, every pass over the projects leaves it out until up stores a file that loads; the other projects are served",
		"project", name, "pass", pass, "error", err)
}

// projectLoads: stored project NAME loaded; a breakage logged before is over.
func projectLoads(name string) {
	brokenLogged.Lock()
	defer brokenLogged.Unlock()
	if _, was := brokenLogged.errs[name]; was {
		delete(brokenLogged.errs, name)
		logger.Info("stored project loads again; passes over the projects include it", "project", name)
	}
}

// loadProjectsForPass loads every stored project for PASS, a pass over all
// of them. It returns the projects that load, in name order, and the names of
// those that do not (each skipped by skipBrokenProject). Only a projects
// directory that cannot be listed fails the pass.
func loadProjectsForPass(cfg *Config, pass string) ([]*project, []string, error) {
	names, err := projectNames(cfg)
	if err != nil {
		return nil, nil, err
	}
	var loaded []*project
	var broken []string
	for _, name := range names {
		p, err := loadProject(cfg, name)
		if err != nil {
			if !errors.Is(err, os.ErrNotExist) {
				broken = append(broken, name)
			}
			skipBrokenProject(pass, name, err)
			continue
		}
		projectLoads(name)
		loaded = append(loaded, p)
	}
	return loaded, broken, nil
}

// brokenProjects maps every stored project that does not load to its load
// error, on one line (ps, status, config).
func brokenProjects(cfg *Config) (map[string]string, error) {
	names, err := projectNames(cfg)
	if err != nil {
		return nil, err
	}
	broken := map[string]string{}
	for _, name := range names {
		if _, err := loadProject(cfg, name); err != nil && !errors.Is(err, os.ErrNotExist) {
			broken[name] = oneLine(err.Error())
		}
	}
	return broken, nil
}

// oneLine folds a multi-line error (yaml lists one problem per line) into one
// line: "a:\n  b\n  c" -> "a: b; c".
func oneLine(text string) string {
	lines := strings.Split(text, "\n")
	for i := range lines {
		lines[i] = strings.TrimSpace(lines[i])
	}
	out := lines[0]
	for i, line := range lines[1:] {
		sep := "; "
		if i == 0 && strings.HasSuffix(out, ":") {
			sep = " "
		}
		out += sep + line
	}
	return out
}

func (p *project) saveState() error {
	data, err := json.Marshal(p.state)
	if err != nil {
		return err
	}
	return writeAtomic(p.recordPath(), append(data, '\n'))
}

// projectCommand prints the project's record (`project -project P`).
// projectCommand prints one project's state; with no NAME it prints the name of
// every stored project, one per line, which is what `workspace git ls`
// counts attachments against.
func projectCommand(cfg *Config, name string) error {
	if name == "" {
		names, err := projectNames(cfg)
		if err != nil {
			return err
		}
		sort.Strings(names)
		for _, n := range names {
			fmt.Fprintln(clientStdout, n)
		}
		return nil
	}
	p, err := loadProject(cfg, name)
	if err != nil {
		return err
	}
	// kind= names the base's kind (overlay or git; empty in a record from
	// before kinds existed, and then a git base): `workspace overlay ls` and
	// `git ls` tell their bases apart by it.
	fmt.Fprintf(clientStdout, "repo=%s\nref=%s\nepoch=%d\ndown=%t\nkind=%s\n", p.repo, publishedRef, p.state.Epoch, p.state.Down, p.state.Kind)
	return nil
}

// sourceCheckout is the script `run -commit` executes in a fresh snapshot
// inside the source materialization's sandbox (isolation.go, narrowed by the
// OVERLAY_LAND_* environment) to materialize a commit's source at the project
// path: the commit from the canonical repository (borrowed through an
// alternate) and its submodules from the service mirrors only (no network,
// no credentials). Nothing of the project runs: no hook, no build script.
const sourceCheckout = `
path=$1 repo=$2 tip=$3 mirrors=$4
modules() {
    local dir=$1 prefix=$2 key name path
    [ -f "$dir/.gitmodules" ] || return 0
    git -C "$dir" config -f .gitmodules --get-regexp "^submodule\..*\.path$" | while read -r key path; do
        name=${key#submodule.}
        name=${name%.path}
        git -C "$dir" config "submodule.$name.url" "$mirrors/$prefix$path.git"
        [ ! -e "$dir/$path/.git" ] || git -C "$dir/$path" remote set-url origin "$mirrors/$prefix$path.git"
        git -C "$dir" -c protocol.file.allow=always -c core.hooksPath=/dev/null submodule update -q --init -- "$path"
        modules "$dir/$path" "$prefix$path/"
    done
}
mount --bind "$PWD" "$path"
cd "$path"
git init -q .
git config core.hooksPath /dev/null
alt=.git/objects/info/alternates
grep -qxF "$repo/objects" "$alt" 2>/dev/null || echo "$repo/objects" >> "$alt"
git fetch -q --no-tags --no-recurse-submodules "$repo" "$tip"
git checkout -q --detach "$tip"
modules . ""
dirty=$(git status --porcelain --ignore-submodules=none)
test -z "$dirty" || { printf "workspaced: the checkout of %s is not clean:\n%s\n" "$tip" "$dirty" >&2; exit 1; }
`

// prepareSourceSnapshotCommand materializes TIP's source as the committed snapshot
// <prefix(epoch)><TIP> (no-op when it exists): `run -commit` of this binary
// in the source snapshotter's sandbox, the project path, repository and
// mirrors exposed.
// Callers (up, the store-loss restore) hold the project's up lock and lease
// the snapshot until the epoch is recorded.
func (p *project) prepareSourceSnapshotCommand(ctx context.Context, epoch int, tip string) (*exec.Cmd, error) {
	if p.file.Path == "" {
		return nil, fmt.Errorf("project %s declares no path", p.name)
	}
	self, err := engineBin()
	if err != nil {
		return nil, err
	}
	name := p.prefix(epoch) + tip
	sn, closeConn, err := dial(p.cfg)
	if err != nil {
		return nil, err
	}
	info, statErr := sn.Stat(ctx, name)
	if statErr == nil && info.Kind == KindCommitted {
		closeConn()
		return sessionCommandContext(ctx, "true"), nil
	}
	// The checkout of TIP is a layer over the nearest first-parent ancestor's
	// checkout in this epoch (when there is one): a new tip costs its change,
	// not a copy of the tree, and the chain flattens at checkpoint_depth.
	records, err := walkRecords(ctx, sn)
	closeConn()
	if err != nil {
		return nil, err
	}
	argv := []string{"run", "-config", p.cfg.path, "-commit", name}
	if parent := p.ancestorCheckout(ctx, epoch, tip, records); parent != "" {
		argv = append(argv, "-generation", parent)
	}
	argv = append(argv, "--", "bash", "-euc", sourceCheckout, "seed", p.file.Path, p.repo, tip, p.modulesDir())
	cmd := sessionCommandContext(ctx, self, argv...)
	// The sandbox's view of the project (isolation.go, which reads the
	// OVERLAY_LAND_* names) and git's: no automatic gc or maintenance writes
	// into the snapshot.
	cmd.Env = append(os.Environ(), configEnv+"="+p.cfg.path,
		"OVERLAY_LAND_PROJECT="+p.name, "OVERLAY_LAND_REPO="+p.repo, "OVERLAY_LAND_MODULES="+p.modulesDir(), "OVERLAY_LAND_PATH="+p.file.Path,
		"GIT_CONFIG_COUNT=2", "GIT_CONFIG_KEY_0=gc.auto", "GIT_CONFIG_VALUE_0=0", "GIT_CONFIG_KEY_1=maintenance.auto", "GIT_CONFIG_VALUE_1=false")
	cmd.Dir = p.repo
	return cmd, nil
}

// ancestorCheckout is the committed checkout (or its flat- checkpoint) of
// the nearest proper first-parent ancestor of TIP in EPOCH; "" when none of
// the 256 nearest has one.
func (p *project) ancestorCheckout(ctx context.Context, epoch int, tip string, records map[string]Info) string {
	out, err := sessionCommandContext(ctx, "git", "-C", p.repo, "rev-list", "--first-parent", "--max-count=256", tip+"^", "--").Output()
	if err != nil {
		return "" // a root commit, or no history: a checkout from nothing
	}
	for _, oid := range strings.Fields(string(out)) {
		name := p.prefix(epoch) + oid
		for _, candidate := range []string{name, "flat-" + name} {
			if info, ok := records[candidate]; ok && info.Kind == KindCommitted {
				return candidate
			}
		}
	}
	return ""
}

// client runs a client command through the daemon.
func client(ctx context.Context, command string, args []string) error {
	switch command {
	case "folder":
		return folderClient(ctx, args)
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

// clientUp sends the project file (and, with --source, the source's HEAD as
// the first published commit of a new project) to the daemon.
func clientUp(ctx context.Context, args []string) error {
	flags := flag.NewFlagSet("up", flag.ContinueOnError)
	file := flags.String("f", "overlayfs-pipeline.yml", "project file")
	source := flags.String("source", "", "repository whose HEAD becomes the source of a new project, or fast-forwards an existing one")
	// dir: the directory the project file's relative paths and the source's
	// git commands read from. Empty is the process's working directory, which
	// is what the `up` command of the binary gives; an in-process caller such
	// as `workspace volume create` names it instead of changing the cwd.
	dir := flags.String("dir", "", "directory for the project file's relative paths (default: the working directory)")
	if err := flags.Parse(args); err != nil {
		return usageError{err}
	}
	rel := func(p string) string {
		if *dir == "" || filepath.IsAbs(p) {
			return p
		}
		return filepath.Join(*dir, p)
	}
	data, err := os.Open(rel(*file))
	if err != nil {
		return fmt.Errorf("client: read project file: %w", err)
	}
	defer data.Close()
	if *source == "" {
		return relay(ctx, []string{"up", "-file-fd", "3"}, data)
	}
	tip, err := gitOutput(rel(*source), "rev-parse", "--verify", "HEAD^{commit}")
	if err != nil {
		return err
	}
	objects, modules, err := prepareStreams(rel(*source), rel(*source), []string{tip}, tip, "")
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
	// name (which would write outside a folder's upper) never enters.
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
//
// A project that does not load (skipBrokenProject) cannot name its
// generation, and whether it is up is unknown: every committed snapshot of
// it (<name>.<epoch>.git-<oid>, flat- or not) is protected instead, so the
// sweep reclaims nothing of it and still serves the other projects.
func projectGenerations(ctx context.Context, cfg *Config, records map[string]Info) ([]string, error) {
	loaded, broken, err := loadProjectsForPass(cfg, "sweep roots")
	if err != nil {
		return nil, err
	}
	var generations []string
	for _, name := range broken {
		for snapshot, info := range records {
			if info.Kind == KindCommitted && strings.HasPrefix(strings.TrimPrefix(snapshot, "flat-"), name+".") {
				generations = append(generations, snapshot)
			}
		}
	}
	slices.Sort(generations)
	for _, p := range loaded {
		if p.state.Down {
			continue
		}
		k, err := kindOf(p)
		if err != nil {
			return nil, err
		}
		roots, err := k.Roots(ctx, p, records)
		if err != nil {
			return nil, err
		}
		generations = append(generations, roots...)
	}
	return generations, nil
}

func walkRecords(ctx context.Context, sn Snapshotter) (map[string]Info, error) {
	records := map[string]Info{}
	err := sn.Walk(ctx, func(_ context.Context, info Info) error { records[info.Name] = info; return nil })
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
	k, err := kindOf(p)
	if err != nil {
		return err
	}
	generation, err := k.Generation(ctx, p, records)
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
	return upLockWithin(cfg, name, what, 0)
}

func upLockWithin(cfg *Config, name, what string, wait time.Duration) (*heldUpLock, error) {
	file, err := lockFile(cfg, "project-"+name+".up.lock", unix.LOCK_EX, wait, "project "+name)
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

// candidateStreams resolves REV in the caller's repository and prepares its
// objects as a thin pack against the project's published line, and its
// submodule packs (folder -op create -base sends them).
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
	// writing FETCH_HEAD: several folder creates (or any other fetch) in one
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

// pipelineDirs are the pipeline's own directories, which no project file may
// name, overlap or mount.
func pipelineDirs(cfg *Config) []string {
	var dirs []string
	for _, own := range []string{cfg.Root, cfg.State, cfg.View, cfg.Projects, filepath.Dir(cfg.Socket), filepath.Dir(cfg.LogFile), filepath.Dir(cfg.Control)} {
		if own != "" && own != "." {
			dirs = append(dirs, own)
		}
	}
	return dirs
}

func overlapsDir(a, b string) bool {
	return a == b || strings.HasPrefix(a, b+"/") || strings.HasPrefix(b, a+"/")
}

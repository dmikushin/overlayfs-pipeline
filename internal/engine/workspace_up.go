package engine

// Up (W1 workspace-spec slice S3): one `workspace up -f FILE --name NAME`
// reads the container file, validates its native document with
// `bwrap --check FILE`, and only then reserves the container's record and its
// folders, starts the unit whose main process is `workspace bridge`, leases
// every folder on that process and waits for the bridge's READY.
//
// The order below is the one the Python client used, kept because the files
// and the handshake are: read the container file, resolve the socket of every
// cache, check the native document, take the container's lock, load its
// record, refuse while the unit runs, reset-failed, compute the folder id of
// every attachment, save the record, create the missing folders, make the
// fifo, start the unit whose main process is `workspace bridge`, lease the
// folders on the unit's MainPID, write "go", wait for READY; on any failure
// stop the unit and wait, drop the leases, release the folders this attempt
// created, restore or remove the record.
//
// The native document is checked by bwrap itself, through `bwrap --check`
// (bubblewrap b1-config-check 4e6a68f): the same reader, catalog and source
// validation a launch performs, without starting anything. That keeps this
// code free of a copy of the option list, and it is why the check runs before
// the record exists.

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
	"gopkg.in/yaml.v3"
)

// workspaceGitName: git base names are project names (projectName, project.go).
var workspaceGitName = projectName

// workspaceRuntimeDir is the per-caller runtime directory: $XDG_RUNTIME_DIR,
// else /run/user/UID, with the workspace subdirectory (0700).
func workspaceRuntimeDir() (string, error) {
	base := os.Getenv("XDG_RUNTIME_DIR")
	if base == "" {
		base = fmt.Sprintf("/run/user/%d", os.Getuid())
	}
	d := filepath.Join(base, "overlayfs-workspace")
	return d, os.MkdirAll(d, 0700)
}

// workspaceBwrapBin resolves the bwrap executable: the flag, then $BWRAP_BIN,
// then the bwrap a release ships beside its binaries (bin/bwrap), then PATH.
func workspaceBwrapBin(flagValue string) string {
	if flagValue != "" {
		return flagValue
	}
	if v := os.Getenv("BWRAP_BIN"); v != "" {
		return v
	}
	if self, err := os.Executable(); err == nil {
		if bin, ok := workspaceReleaseBwrap(filepath.Dir(self)); ok {
			return bin
		}
	}
	return "bwrap"
}

// workspaceReleaseBwrap is the bwrap a release ships beside its binaries
// (<dir>/bin/bwrap), when it is there, executable and not a directory.
func workspaceReleaseBwrap(dir string) (string, bool) {
	bin := filepath.Join(dir, "bin", "bwrap")
	info, err := os.Stat(bin)
	if err != nil || info.IsDir() || info.Mode()&0o111 == 0 {
		return "", false
	}
	return bin, true
}

// ------------------------------------------------------------------ container file

// workspaceMountEntry is one validated `{name, target}` entry of the container
// file's `gits` or `caches` list.
type workspaceMountEntry struct {
	Name   string
	Target string
}

// workspaceMountsNamed is workspaceAttachments for one kind: the `gits` and
// `overlays` lists have the same rules, and their targets share ONE set with
// each other and with the caches (the same target twice is refused).
func (l *containerLoad) mounts(kind, key string, nameRe *regexp.Regexp) ([]workspaceMountEntry, error) {
	return workspaceMounts(kind, nameRe, l.fields[key], &l.targets, l.filename)
}

// containerLoad is loadWorkspaceContainer's in-flight document.
type containerLoad struct {
	fields   map[string]any
	targets  []string
	filename string
}

// loadWorkspaceContainer reads FILE as a container document: YAML with every
// scalar kept as its text (never a number or a bool), the top level one
// mapping, no aliases, anchors or explicit tags, no duplicate keys; `gits`,
// `overlays` and `caches` are taken out and validated, and the remainder is the
// native document handed to bwrap unchanged.
func loadWorkspaceContainer(filename string) (native json.RawMessage, attachments []workspaceAttachment, caches []workspaceCache, err error) {
	data, err := os.ReadFile(filename)
	if err != nil {
		return nil, nil, nil, fmt.Errorf("workspace: cannot read container YAML %s: %w", filename, err)
	}
	var root yaml.Node
	if err := yaml.Unmarshal(data, &root); err != nil {
		return nil, nil, nil, fmt.Errorf("workspace: cannot read container YAML %s: %w", filename, err)
	}
	if root.Kind != yaml.DocumentNode || len(root.Content) != 1 || root.Content[0].Kind != yaml.MappingNode {
		return nil, nil, nil, fmt.Errorf("workspace: %s: container YAML must be a mapping", filename)
	}
	doc, err := workspaceYAMLValue(root.Content[0])
	if err != nil {
		return nil, nil, nil, fmt.Errorf("workspace: %s: %w", filename, err)
	}
	fields := doc.(map[string]any)

	if _, stale := fields["volumes"]; stale {
		// The key before O0; no migration (owner ruling), so a document that still
		// uses it is refused rather than silently starting with no git base.
		return nil, nil, nil, fmt.Errorf("workspace: %s: unknown key volumes; use gits", filename)
	}
	l := &containerLoad{fields: fields, filename: filename}
	gits, err := l.mounts("git", "gits", workspaceGitName)
	if err != nil {
		return nil, nil, nil, err
	}
	overlays, err := l.mounts("overlay", "overlays", workspaceGitName)
	if err != nil {
		return nil, nil, nil, err
	}
	endpoints, err := workspaceMounts("cache", workspaceName, fields["caches"], &l.targets, filename)
	if err != nil {
		return nil, nil, nil, err
	}
	delete(fields, "gits")
	delete(fields, "overlays")
	delete(fields, "caches")
	native, err = json.Marshal(fields)
	if err != nil {
		return nil, nil, nil, fmt.Errorf("workspace: %s: %w", filename, err)
	}
	for _, v := range gits {
		attachments = append(attachments, workspaceAttachment{Kind: attachmentGit, Git: v.Name, Target: v.Target})
	}
	for _, v := range overlays {
		attachments = append(attachments, workspaceAttachment{Kind: attachmentOverlay, Git: v.Name, Target: v.Target})
	}
	for _, c := range endpoints {
		caches = append(caches, workspaceCache{Cache: c.Name, Target: c.Target})
	}
	return native, attachments, caches, nil
}

// workspaceYAMLValue walks one YAML node into the plain Go values the native
// document is made of: every scalar is its text (the file's string, never a
// number or a bool), a sequence is a slice, a mapping is a map. Anchors,
// aliases, explicit tags and duplicate keys are refused.
func workspaceYAMLValue(n *yaml.Node) (any, error) {
	if n.Kind == yaml.AliasNode || n.Anchor != "" || n.Style&yaml.TaggedStyle != 0 {
		return nil, errors.New("YAML aliases, anchors and explicit tags are not supported")
	}
	switch n.Kind {
	case yaml.ScalarNode:
		return n.Value, nil
	case yaml.SequenceNode:
		out := make([]any, 0, len(n.Content))
		for _, c := range n.Content {
			v, err := workspaceYAMLValue(c)
			if err != nil {
				return nil, err
			}
			out = append(out, v)
		}
		return out, nil
	case yaml.MappingNode:
		out := make(map[string]any, len(n.Content)/2)
		for i := 0; i+1 < len(n.Content); i += 2 {
			key := n.Content[i]
			if key.Kind != yaml.ScalarNode {
				return nil, fmt.Errorf("invalid or duplicate mapping key %q", key.Value)
			}
			if _, dup := out[key.Value]; dup {
				return nil, fmt.Errorf("invalid or duplicate mapping key %q", key.Value)
			}
			v, err := workspaceYAMLValue(n.Content[i+1])
			if err != nil {
				return nil, err
			}
			out[key.Value] = v
		}
		return out, nil
	}
	return nil, errors.New("configuration must be a mapping")
}

// workspaceMounts validates one `{name, target}` list: each entry holds exactly
// name and target, its name matches NAME_RE and does not repeat, and its target
// is a canonical absolute path other than / that overlaps no target taken so
// far (gits and caches share one set, so a cache target can never subsume a
// git target).
func workspaceMounts(kind string, nameRe *regexp.Regexp, value any, targets *[]string, filename string) ([]workspaceMountEntry, error) {
	if value == nil {
		return nil, nil
	}
	list, ok := value.([]any)
	if !ok {
		return nil, fmt.Errorf("workspace: %s: %ss must be a list", filename, kind)
	}
	var out []workspaceMountEntry
	for _, e := range list {
		entry, ok := e.(map[string]any)
		if !ok || len(entry) != 2 {
			return nil, fmt.Errorf("workspace: %s: each %s has exactly name and target", filename, kind)
		}
		name, nameOK := entry["name"].(string)
		target, targetOK := entry["target"].(string)
		if !nameOK || !targetOK {
			return nil, fmt.Errorf("workspace: %s: each %s has exactly name and target", filename, kind)
		}
		repeated := false
		for _, prev := range out {
			if prev.Name == name {
				repeated = true
			}
		}
		if !nameRe.MatchString(name) || repeated {
			return nil, fmt.Errorf("workspace: %s: invalid or repeated %s name %q", filename, kind, name)
		}
		if !strings.HasPrefix(target, "/") || strings.HasPrefix(target, "//") || target == "/" ||
			filepath.Clean(target) != target || strings.ContainsRune(target, 0) {
			return nil, fmt.Errorf("workspace: %s: %s %s: target must be a canonical absolute path other than /", filename, kind, name)
		}
		for _, t := range *targets {
			if t == target || strings.HasPrefix(target, t+"/") || strings.HasPrefix(t, target+"/") {
				return nil, fmt.Errorf("workspace: %s: %s %s: overlapping mount target %q", filename, kind, name, target)
			}
		}
		*targets = append(*targets, target)
		out = append(out, workspaceMountEntry{Name: name, Target: target})
	}
	return out, nil
}

// workspaceCheckNative validates NATIVE with `bwrap --check FILE` before the
// container is reserved: bwrap applies the reader, catalog and source checks a
// launch performs and starts nothing. The file must end in .yml or .yaml (the
// CLI's rule for a positional document).
func workspaceCheckNative(ctx context.Context, bwrapBin string, native json.RawMessage, name string) error {
	dir, err := workspaceRuntimeDir()
	if err != nil {
		return err
	}
	f, err := os.CreateTemp(dir, "check-"+name+"-*.yml")
	if err != nil {
		return err
	}
	path := f.Name()
	defer os.Remove(path)
	_, werr := f.Write(append(native, '\n'))
	if err := errors.Join(werr, f.Close()); err != nil {
		return err
	}
	out, code, err := workspaceBwrapCheck(ctx, bwrapBin, path)
	if err != nil {
		return fmt.Errorf("workspace: container %s: the native configuration could not be checked with %s: %w", name, bwrapBin, err)
	}
	if code != 0 {
		return fmt.Errorf("workspace: container %s: the native configuration is refused: %s", name, strings.TrimSpace(out))
	}
	return nil
}

// workspaceBwrapCheck runs `bwrap --check FILE` and returns what it printed and
// its exit status.
func workspaceBwrapCheck(ctx context.Context, bwrapBin, path string) (string, int, error) {
	return workspaceExec(ctx, bwrapBin, "--check", path)
}

// workspaceExec runs ARGV and returns its combined output and exit status; a
// failure to start it at all is the error.
func workspaceExec(ctx context.Context, name string, args ...string) (string, int, error) {
	cmd := sessionCommandContext(ctx, name, args...)
	out, err := cmd.CombinedOutput()
	if err == nil {
		return string(out), 0, nil
	}
	var exit interface{ ExitCode() int }
	if errors.As(err, &exit) {
		return string(out), exit.ExitCode(), nil
	}
	return string(out), -1, err
}

// ------------------------------------------------------------------ up

type workspaceUpOptions struct {
	file  string
	name  string
	bwrap string
}

// workspaceUpArgs parses `up -f FILE --name NAME [--bwrap BIN]`.
func workspaceUpArgs(ctx context.Context, args []string) error {
	fs := flag.NewFlagSet("workspace up", flag.ContinueOnError)
	fs.SetOutput(os.Stderr)
	file := fs.String("f", "", "the container file")
	name := fs.String("name", "", "the container's name")
	bwrap := fs.String("bwrap", "", "the bwrap executable (default $BWRAP_BIN, then bin/bwrap of the release, else bwrap)")
	if err := fs.Parse(args); err != nil {
		return usageError{err}
	}
	if fs.NArg() > 0 {
		return usageError{fmt.Errorf("unexpected argument %q", fs.Arg(0))}
	}
	if *file == "" || *name == "" {
		return usageError{errors.New("workspace up needs -f FILE and --name NAME")}
	}
	return workspaceUp(ctx, workspaceUpOptions{file: *file, name: *name, bwrap: *bwrap})
}

// workspaceUp starts or restarts the caller's container NAME from FILE.
func workspaceUp(ctx context.Context, o workspaceUpOptions) error {
	if !workspaceName.MatchString(o.name) {
		return fmt.Errorf("workspace: container name %q must match %s", o.name, workspaceName)
	}
	bwrapBin := workspaceBwrapBin(o.bwrap)

	native, attachments, caches, err := loadWorkspaceContainer(o.file)
	if err != nil {
		return err
	}
	for i := range caches {
		sock, err := workspaceCacheSocket(caches[i].Cache, o.file)
		if err != nil {
			return err
		}
		caches[i].Socket = sock
	}
	// Before anything is reserved: the native document, with the two
	// Workspace keys taken out, is what bwrap would be asked to launch.
	if err := workspaceCheckNative(ctx, bwrapBin, native, o.name); err != nil {
		return err
	}

	unit := workspaceUnit(o.name)
	lock, err := lockWorkspace(o.name)
	if err != nil {
		return err
	}
	defer lock.Close()

	old, err := loadWorkspaceRecord(o.name)
	if err != nil {
		return err
	}
	st, err := workspaceUnitShow(ctx, unit)
	if err != nil {
		return err
	}
	if workspaceUnitActive(st["ActiveState"]) {
		return fmt.Errorf("workspace: container %s is already up (unit %s)", o.name, unit)
	}
	_, _, _ = systemdVerb(ctx, "reset-failed", unit)

	for i := range attachments {
		attachments[i].Folder = workspaceFolderID(os.Getuid(), o.name, attachments[i].Git)
	}
	// ControlSocket: the socket this up's control requests went to. The unit runs the bridge as the user
	// manager's environment carries it, and that manager is per-user, not per-session: without this the
	// bridge would fall back to the default socket, which is not the one this up reached (a disposable
	// instance, or any $BUILD_SNAPSHOTTER_CONTROL), and its first lease would be refused "permission
	// denied" or "no such file" before the sandbox starts.
	controlSocket := controlPath()
	rec := &workspaceRecord{
		Name:          o.name,
		UID:           os.Getuid(),
		Unit:          unit,
		Native:        native,
		Attachments:   attachments,
		Caches:        caches,
		ControlSocket: controlSocket,
	}
	attempt := &workspaceAttempt{created: nil, leased: nil}
	err = workspaceReserve(ctx, o, unit, bwrapBin, rec, attempt)
	if err != nil {
		return workspaceUnwind(ctx, o.name, unit, old, attempt, err)
	}
	fmt.Fprintf(os.Stdout, "container %s is up (unit %s)\n", o.name, unit)
	return nil
}

// workspaceUnitActive: the unit states in which a value is on its way up or
// up; a loaded unit in any other state is down.
func workspaceUnitActive(state string) bool {
	switch state {
	case "active", "activating", "deactivating", "reloading":
		return true
	}
	return false
}

// workspaceAttempt is what one up reserved, in the order it must be undone:
// record first, then the folders this attempt created, then the leases.
type workspaceAttempt struct {
	created []string
	leased  []string
	started bool
}

// workspaceReserve writes the record, creates the folders it names, starts the
// unit and leases the folders on its main process; on error the caller unwinds
// everything this attempt did.
func workspaceReserve(ctx context.Context, o workspaceUpOptions, unit, bwrapBin string, rec *workspaceRecord, attempt *workspaceAttempt) error {
	if err := saveWorkspaceRecord(rec); err != nil {
		return err
	}
	existing, err := workspaceFolders(ctx)
	if err != nil {
		return err
	}
	for _, a := range rec.Attachments {
		if f := existing[a.Folder]; f != nil {
			if f.Project != a.BaseName() {
				return fmt.Errorf("workspace: folder %s belongs to project %s, not to %s %s", a.Folder, f.Project, a.kind(), a.BaseName())
			}
			continue
		}
		if _, err := workspaceService(ctx, "create", "-project", a.Git, "-id", a.Folder, "-json"); err != nil {
			return err
		}
		attempt.created = append(attempt.created, a.Folder)
	}

	dir, err := workspaceRuntimeDir()
	if err != nil {
		return err
	}
	fifo := filepath.Join(dir, o.name+".go")
	ready := filepath.Join(dir, o.name+".ready")
	removeIfExists(ready)
	removeIfExists(fifo)
	defer removeIfExists(fifo)
	defer removeIfExists(ready)
	if err := unix.Mkfifo(fifo, 0600); err != nil {
		return fmt.Errorf("workspace: container %s: the handshake fifo %s: %w", o.name, fifo, err)
	}

	self, err := os.Executable()
	if err != nil {
		return err
	}
	argv := []string{self, "run-container", "--up-pid", strconv.Itoa(os.Getpid()), "--bwrap", bwrapBin, o.name}
	// The unit writes its own stdout and stderr (the sandbox's) to the
	// caller's log file; `workspace logs` reads it with the exit result systemd
	// records. journald cannot serve that on hosts whose SplitMode keeps user
	// units' output in the system journal, which their owner may not read.
	logPath, err := workspaceLogPath(o.name)
	if err != nil {
		return err
	}
	out, code, err := workspaceRunUnit(ctx, unit, logPath, workspaceUnitEnv(bwrapBin), argv)
	if err != nil {
		return fmt.Errorf("workspace: systemd-run --user %s: %w", unit, err)
	}
	if code != 0 {
		return fmt.Errorf("workspace: systemd-run --user %s failed (exit %d): %s", unit, code, strings.TrimSpace(out))
	}
	attempt.started = true

	st, err := workspaceUnitShow(ctx, unit)
	if err != nil {
		return err
	}
	pid, _ := strconv.Atoi(st["MainPID"])
	if pid == 0 {
		return fmt.Errorf("workspace: unit %s has no main process after its start (%s/%s)", unit, st["ActiveState"], st["Result"])
	}
	for _, a := range rec.Attachments {
		if _, err := workspaceService(ctx, "lease", "-id", a.Folder, "-pid", strconv.Itoa(pid),
			"-label", "workspace:"+o.name, "-json"); err != nil {
			return fmt.Errorf("workspace: folder %s: %w. One sandbox per folder: refusing a second one", a.Folder, err)
		}
		attempt.leased = append(attempt.leased, a.Folder)
	}

	if err := workspaceReleaseGo(ctx, o.name, unit, pid, fifo); err != nil {
		return err
	}
	return workspaceWaitReady(ctx, o.name, unit, pid, ready)
}

// workspaceWaitReady blocks until the bridge reports READY, and gives up as
// soon as the unit is no longer the one this up started.
func workspaceWaitReady(ctx context.Context, name, unit string, pid int, ready string) error {
	for {
		if _, err := os.Stat(ready); err == nil {
			return nil
		}
		st, err := workspaceUnitShow(ctx, unit)
		if err != nil {
			return err
		}
		if st["ActiveState"] != "active" || st["MainPID"] != strconv.Itoa(pid) {
			// The unit's own output is an append: file (workspaceRunUnit), so the journal holds nothing about
			// why the bridge stopped: every start failure carries that file's tail, the bridge's own first
			// error, and names the file for the rest.
			return fmt.Errorf("workspace: container %s failed to start (unit %s: %s/%s status %s): %s",
				name, unit, st["ActiveState"], st["Result"], st["ExecMainStatus"], workspaceLogTail(name, 2000))
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(50 * time.Millisecond):
		}
	}
}

// workspaceUnwind undoes a failed start in the order it was made: the sandbox
// first (stop the unit and wait for it), then the leases, then the folders this
// attempt created, then the record (restored when there was one).
func workspaceUnwind(ctx context.Context, name, unit string, old *workspaceRecord, attempt *workspaceAttempt, cause error) error {
	if attempt.started {
		if _, err := workspaceStopUnit(ctx, unit); err != nil {
			return fmt.Errorf("%w; and the unit could not be confirmed stopped: %v", cause, err)
		}
		_, _, _ = systemdVerb(ctx, "reset-failed", unit)
	}
	for _, folder := range attempt.leased {
		workspaceUnleaseFree(ctx, folder)
	}
	for _, folder := range attempt.created {
		_, _, _ = workspaceCall(ctx, []string{"folder", "-op", "release", "-id", folder})
	}
	path, err := workspaceRecordPath(name)
	if err != nil {
		return cause
	}
	if old == nil {
		_ = os.Remove(path)
	} else if err := saveWorkspaceRecord(old); err != nil {
		return fmt.Errorf("%w; and the previous record could not be restored: %v", cause, err)
	}
	return cause
}

// workspaceUnitEnv is the caller's environment the unit and the bridge inherit:
// only the variables the sandbox needs, and only when they are set.
func workspaceUnitEnv(bwrapBin string) []string {
	var env []string
	for _, k := range []string{"BUILD_SNAPSHOTTER_CONTROL", "PATH", "HOME", "XDG_STATE_HOME", "XDG_RUNTIME_DIR"} {
		if v := os.Getenv(k); v != "" {
			env = append(env, k+"="+v)
		}
	}
	env = append(env, "BWRAP_BIN="+bwrapBin)
	return env
}

// workspaceRunUnit starts the unit as the caller's user manager does
// (systemd-run --user, Type=exec, KillMode=mixed, TimeoutStopSec=30).
var workspaceRunUnit = func(ctx context.Context, unit, logPath string, env, argv []string) (string, int, error) {
	args := []string{"--user", "--quiet", "--collect", "--unit=" + unit,
		"-p", "Type=exec", "-p", "KillMode=mixed", "-p", "TimeoutStopSec=30",
		"-p", "StandardOutput=append:" + logPath, "-p", "StandardError=append:" + logPath}
	for _, kv := range env {
		args = append(args, "-E", kv)
	}
	return workspaceExec(ctx, "systemd-run", append(args, argv...)...)
}

// workspaceReleaseGo hands the bridge its go-ahead through the fifo. The fifo is
// opened without blocking, so a bridge that never opened it is reported as a
// start failure instead of being waited on forever; the read end is opened
// within the first moments of the bridge's start.
func workspaceReleaseGo(ctx context.Context, name, unit string, pid int, fifo string) error {
	for {
		f, err := os.OpenFile(fifo, os.O_WRONLY|syscall.O_NONBLOCK, 0)
		if err == nil {
			_, werr := f.WriteString("go\n")
			return errors.Join(werr, f.Close())
		}
		if !errors.Is(err, syscall.ENXIO) {
			return fmt.Errorf("workspace: container %s: the handshake fifo %s: %w", name, fifo, err)
		}
		st, serr := workspaceUnitShow(ctx, unit)
		if serr != nil {
			return serr
		}
		if st["ActiveState"] != "active" || st["MainPID"] != strconv.Itoa(pid) {
			// The unit's own output is an append: file (workspaceRunUnit), so the journal holds nothing about
			// why the bridge stopped: every start failure carries that file's tail, the bridge's own first
			// error, and names the file for the rest.
			return fmt.Errorf("workspace: container %s failed to start (unit %s: %s/%s status %s): %s",
				name, unit, st["ActiveState"], st["Result"], st["ExecMainStatus"], workspaceLogTail(name, 2000))
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(20 * time.Millisecond):
		}
	}
}

// removeIfExists removes PATH, ignoring an absent one.
func removeIfExists(path string) {
	if err := os.Remove(path); err != nil && !errors.Is(err, os.ErrNotExist) {
		fmt.Fprintf(os.Stderr, "workspace: removing %s: %v\n", path, err)
	}
}

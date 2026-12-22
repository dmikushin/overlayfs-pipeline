package engine

// Agent working folders (design/one-folder.md, slices S1 and S2).
//
// A folder is one fuse-overlayfs mount of the fork made by the SERVICE:
// lowers are the committed landing snapshots of the published line up to the
// folder's base, the upper is private to the service (0700), and the mount is
// presented to the folder's owner (the client's uid, from SO_PEERCRED) with
// allow_other and squash_to_uid/gid. The owner never sees the lower or upper
// paths; it binds the folder's parent directory into its sandbox.
//
//	<folders>/<id>/               parent: 0700 service, ACL u:<owner>:x; a sandbox binds it
//	<folders>/<id>/<basename>     mountpoint; basename = basename(path) of the project file
//	<root>/folders/<id>/          service store: upper, work, trash, lock, sent.git, scratch
//	<state>/folders/<id>.json     the folder's record
//
// The request supervisor runs every client request in a mount and user
// namespace of its own, where neither fusermount3 nor an ACL naming another
// uid works, and whose processes die with the request. So every filesystem
// step runs in a unit of the service user's systemd user manager (linger):
// the mount in <service>-folder@<id>.service (Type=forking: started once the
// fork has mounted and daemonized), outside the service's cgroup, so a
// restart of the service does not kill folders (A3); preparation, rechain and
// removal in <service>-folder-job@<id>.<attempt>.service, run to completion
// with its output piped back (`folder-job`).

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"os/signal"
	"os/user"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

var (
	folderID  = regexp.MustCompile(`^[a-z0-9][a-z0-9-]{0,47}$`)
	folderOps = regexp.MustCompile(`^(create|release|ls|rechain|status|undelete|lease|unlease)$`)
	// folderServiceOps: the service's own (the daemon's passes, an operator), never a client's.
	folderServiceOps = regexp.MustCompile(`^(recover|shadow|tick)$`)
)

// folderRecord is <state>/folders/<id>.json.
//
// The generic fields are every folder's. Git is the git kind's record
// (folder_git.go, OVERLAY-DESIGN O1): the commit the folder stands on, its
// repository, its shadow and restore state. nil for a folder of any other
// kind, and nil in a record written before the kinds existed, which is
// refused when it is read (loadFolder).
type folderRecord struct {
	ID       string `json:"id"`
	Project  string `json:"project"`
	OwnerUID int    `json:"owner_uid"`
	OwnerGID int    `json:"owner_gid"`
	// Kind is the kind of the folder's base: "" and "git" are the git kind
	// (every folder made before the kinds is git's).
	Kind string `json:"kind,omitempty"`
	// Generation is the snapshot of the base's nearest first-parent ancestor
	// that has one, whose chain is Lowers (top first), pinned by the view
	// snapshot View.
	Generation      string   `json:"generation"`
	Lowers          []string `json:"lowers"`
	View            string   `json:"view"`
	Views           int      `json:"views"`
	Mount           string   `json:"mount"`
	Parent          string   `json:"parent"`
	PathInContainer string   `json:"path_in_container"`
	Store           string   `json:"store"`
	MaxUpperBytes   uint64   `json:"max_upper_bytes"`
	TrashMaxBytes   uint64   `json:"trash_max_bytes"`
	Created         string   `json:"created"`
	// BuildDirs: the project's build paths inside the tree as of create or
	// restore (project.folderWorkRules: folder.build_dirs plus the cache
	// gits inside the tree): the fork's trash_exclude prefixes (C4), the
	// only places a rechain deletes ignored files (C2 as corrected), and
	// where ignored files are not work for the shadow and the reaper (A5).
	// IgnoredWork: folder.ignored_work, globs of ignored files that are work
	// even there.
	BuildDirs   []string `json:"build_dirs,omitempty"`
	IgnoredWork []string `json:"ignored_work,omitempty"`
	// Pending is the operation a job unit runs next (folder-job reads it).
	Pending *folderPending `json:"pending,omitempty"`
	// Lost: why the folder could not be rebuilt after a store loss;
	// Restored: what its last rebuild kept and lost.
	Lost     *folderLost     `json:"lost,omitempty"`
	Restored *folderRestored `json:"restored,omitempty"`
	// Snapshot: the overlay kind's last copy of the upper (overlay_snapshot.go).
	// SnapshotError: why the last attempt to take a newer one failed.
	Snapshot      *overlaySnapshot      `json:"snapshot,omitempty"`
	SnapshotError *overlaySnapshotError `json:"snapshot_error,omitempty"`
	// Lease: the sandbox holding the folder (folder_lease.go, amendment
	// S5); release and the reaper leave a live lease's folder alone.
	Lease *folderLease `json:"lease,omitempty"`
	// Git: the git kind's fields (folder_git.go).
	Git *folderGit `json:"git"`
}

// folderGit is the git kind's part of a folder record (OVERLAY-DESIGN O1).
type folderGit struct {
	// Base is the commit the folder stands on; GenCommit the ancestor
	// Generation is the snapshot of.
	Base      string `json:"base"`
	GenCommit string `json:"gen_commit"`
	// Head is HEAD as the engine last set it (create, rechain).
	Head         string   `json:"head"`
	Materialized []string `json:"materialized,omitempty"`
	Conflicts    []string `json:"conflicts,omitempty"`
	SentObjects  string   `json:"sent_objects,omitempty"`
	// The folder's own repository (folder_repo.go), its git mount and that
	// mount's parent (a sandbox binds the parent at dir(Repo)), the engine's
	// empty hooks directory, and the canonical repository.
	Repo       string `json:"repo"`
	RepoParent string `json:"repo_parent"`
	RepoMount  string `json:"repo_mount"`
	EmptyHooks string `json:"empty_hooks"`
	Canonical  string `json:"canonical"`
	Rechains   int    `json:"rechains"`
	// Cleaned: what the last rechain deleted, so the removal is shown by
	// ls/status and never silent.
	Cleaned *folderCleaned `json:"cleaned,omitempty"`
	// Shadow: the last shadow taken or confirmed current.
	Shadow *folderShadow `json:"shadow,omitempty"`
	// ShadowRefused: the last shadow would have made the shadow repository
	// exceed its cap; it was refused and the folder is not reapable until a
	// shadow fits (ruling F5).
	ShadowRefused *folderShadowRefused `json:"shadow_refused,omitempty"`
	// Waiting: the last shadow needs objects the service does not have
	// (ruling F8: they are never read from the client's object store); the
	// folder waits for its next request, whose pack delivers them.
	// WaitingRechain: a rechain that needs such objects, performed inside
	// the folder's next request after its pack import.
	Waiting        *folderWaiting `json:"waiting,omitempty"`
	WaitingRechain *folderWaiting `json:"waiting_rechain,omitempty"`
}

// gitOrNil is the git part of a record that may predate the split; a caller
// that has not loaded the record through loadFolder sees nil.
func (r *folderRecord) gitOrNil() *folderGit {
	if r.Git == nil {
		return &folderGit{}
	}
	return r.Git
}

// folderWaiting: a job deferred to the folder's next request (ruling F8).
type folderWaiting struct {
	At     string `json:"at"`
	Reason string `json:"reason"`
	// Stamp: folderStamp when the job found objects missing; the pass
	// retries only once it moves (a change, or a delivered pack).
	Stamp int64 `json:"stamp,omitempty"`
	// Base: the rechain's new base.
	Base string `json:"base,omitempty"`
}

// folderCleaned: the ignored build outputs one rechain deleted from the
// upper (folder_rechain_go.go's deleted_build_outputs and its byte count).
type folderCleaned struct {
	Base  string `json:"base"`
	Files int    `json:"files"`
	Bytes uint64 `json:"bytes"`
}

type folderPending struct {
	Op        string   `json:"op"` // prepare, rechain, settle, remove, undelete, shadow, snapshot, restore
	Paths     []string `json:"paths,omitempty"`
	Base      string   `json:"base,omitempty"`
	OldBase   string   `json:"old_base,omitempty"`
	NewLowers []string `json:"new_lowers,omitempty"`
	// Dir: the snapshot an overlay folder's snapshot job makes, or its restore
	// job reads.
	Dir string `json:"dir,omitempty"`
}

func (r *folderRecord) upper() string   { return filepath.Join(r.Store, "upper") }
func (r *folderRecord) work() string    { return filepath.Join(r.Store, "work") }
func (r *folderRecord) trash() string   { return filepath.Join(r.Store, "trash") }
func (r *folderRecord) lock() string    { return filepath.Join(r.Store, "lock") }
func (r *folderRecord) scratch() string { return filepath.Join(r.Store, "scratch") }

func (c *Config) foldersDir() string {
	if c.Folders != "" {
		return c.Folders
	}
	// Not under /run/<name>: that is the unit's RuntimeDirectory, which
	// systemd removes at every stop of the service; a folder unmounted at
	// that moment (in a rechain, or a daemon restarted by its unit) then
	// lost its mountpoint (measured: "fusermount3: bad mount point
	// /run/overlayfs-pipeline-exp/folders/kill2/proj: No such file or
	// directory"). The unit creates /run/<name>-folders (ExecStartPre).
	return "/run/" + c.serviceName() + "-folders"
}
func (c *Config) folderStateDir() string { return filepath.Join(c.State, "folders") }
func (c *Config) folderStore(id string) string {
	return filepath.Join(c.Root, "folders", id)
}
func folderRecordPath(cfg *Config, id string) string {
	return filepath.Join(cfg.folderStateDir(), id+".json")
}

// serviceName names the instance: the directory of its control socket,
// /run/<name>/control.sock, as the unit's RuntimeDirectory makes it.
func (c *Config) serviceName() string { return filepath.Base(filepath.Dir(c.Control)) }
func (c *Config) folderUnit(id string) string {
	return c.serviceName() + "-folder@" + id + ".service"
}
func (c *Config) folderGitUnit(id string) string {
	return c.serviceName() + "-folder-git@" + id + ".service"
}

// folderJobUnit names one job attempt of folder ID. The attempt is part of
// the name: `systemd-run --wait --collect` returns when the unit is inactive,
// but the user manager unloads it later, so a fixed name made the folder's
// next job fail with "Unit ... was already loaded" whenever it started before
// that unload (folder_remove_kill_points: 5 of 8 concurrent copies). The
// separator is '.', which a folder id never contains; --collect unloads every
// attempt, so the names do not accumulate.
func (c *Config) folderJobUnit(id string) string {
	return c.serviceName() + "-folder-job@" + id + "." + newID()[:6] + ".service"
}

// fuseBinary: the configured fork binary, else fuse-overlayfs next to this
// binary (the release's).
func (c *Config) fuseBinary() (string, error) {
	if c.FuseOverlayfs != "" {
		return c.FuseOverlayfs, nil
	}
	self, err := os.Executable()
	if err != nil {
		return "", err
	}
	path := filepath.Join(filepath.Dir(self), "bin", "fuse-overlayfs")
	if _, err := os.Stat(path); err != nil {
		return "", fmt.Errorf("folder: the fork's fuse-overlayfs is neither configured (fuse_overlayfs) nor installed in the release as bin/fuse-overlayfs: %w", err)
	}
	return path, nil
}

func loadFolder(cfg *Config, id string) (*folderRecord, error) {
	data, err := os.ReadFile(folderRecordPath(cfg, id))
	if errors.Is(err, os.ErrNotExist) {
		return nil, usageError{fmt.Errorf("folder %s does not exist", id)}
	}
	if err != nil {
		return nil, err
	}
	var r folderRecord
	if err := json.Unmarshal(data, &r); err != nil {
		return nil, fmt.Errorf("folder %s: parse its record: %w", id, err)
	}
	// A record written before the kinds held the git fields under Git has no
	// "git" object (it carries "base" at the top), and no folder of this
	// release writes one: it is refused, naming its file, rather than read as
	// a folder without state (ruling R6: no migration; the store starts empty
	// with this format).
	if r.Git == nil && (r.Kind == "" || r.Kind == "git") {
		return nil, fmt.Errorf("folder %s: its record %s predates this release's format (no \"git\" object) and is not migrated; release the folder and create it again", id, folderRecordPath(cfg, id))
	}
	return &r, nil
}

func saveFolder(cfg *Config, r *folderRecord) error {
	if err := os.MkdirAll(cfg.folderStateDir(), 0700); err != nil {
		return err
	}
	data, err := json.MarshalIndent(r, "", " ")
	if err != nil {
		return err
	}
	return writeAtomic(folderRecordPath(cfg, r.ID), append(data, '\n'))
}

// userManager runs systemctl or systemd-run against the service user's own
// systemd user manager (provision: loginctl enable-linger <service>).
func userManager(name string, args ...string) *exec.Cmd {
	cmd := sessionCommand(name, append([]string{"--user"}, args...)...)
	run := fmt.Sprintf("/run/user/%d", os.Geteuid())
	cmd.Env = append(scrubEnv(os.Environ()), "XDG_RUNTIME_DIR="+run, "DBUS_SESSION_BUS_ADDRESS=unix:path="+run+"/bus")
	cmd.Dir = "/"
	return cmd
}

// hostCtl runs ARGV (systemctl or systemd-run, --user) in a job unit of the
// service's user manager and waits for it. From inside a request's PID
// namespace systemctl and a non-waiting systemd-run connect to the manager's
// private socket, whose authentication fails ("Failed to connect to user
// scope bus via local transport: No data available", measured); systemd-run
// --wait goes through the user bus and works, so every other call is made
// from such a job, in the host's namespaces.
func hostCtl(unit string, argv ...string) *exec.Cmd {
	run := fmt.Sprintf("/run/user/%d", os.Geteuid())
	return userManager("systemd-run", append([]string{"--wait", "--pipe", "--quiet", "--collect", "--unit=" + unit,
		"-E", "XDG_RUNTIME_DIR=" + run, "-E", "DBUS_SESSION_BUS_ADDRESS=unix:path=" + run + "/bus"}, argv...)...)
}

func (c *Config) folderCtlUnit(id string) string {
	return c.serviceName() + "-folder-ctl@" + id + "-" + newID()[:6] + ".service"
}

// ---------------------------------------------------------------- client

// folderClientArgv turns `folder create|release|ls|rechain ...` into the
// request the daemon checks (requestSchemas["folder"]).
func folderClient(ctx context.Context, args []string) error {
	if len(args) == 0 || !folderOps.MatchString(args[0]) {
		return usageError{errors.New("usage: folder create --project P [--name N] [--base REV] [--json] | folder release ID | folder ls [--json] | folder status ID | folder rechain ID [--base REV] [--json] | folder lease ID [--pid PID] [--label L] [--json] | folder unlease ID [--pid PID]")}
	}
	op := args[0]
	flags := flag.NewFlagSet("folder "+op, flag.ContinueOnError)
	project := flags.String("project", "", "project name (create)")
	name := flags.String("name", "", "folder id (create; default: a generated one)")
	base := flags.String("base", "", "base commit: a revision of the repository in the current directory (create, rechain)")
	asJSON := flags.Bool("json", false, "print one JSON object")
	holder := flags.Int("pid", os.Getppid(), "holder process (lease, unlease; default: the caller's parent)")
	label := flags.String("label", "", "holder label (lease)")
	positional := []string{}
	rest := args[1:]
	for len(rest) > 0 {
		if err := flags.Parse(rest); err != nil {
			return usageError{err}
		}
		rest = flags.Args()
		if len(rest) > 0 {
			positional = append(positional, rest[0])
			rest = rest[1:]
		}
	}
	argv := []string{"folder", "-op", op}
	switch op {
	case "create":
		if *project == "" || len(positional) != 0 {
			return usageError{errors.New("folder create --project P [--name N] [--base REV] [--json]")}
		}
		// The id is chosen here, so the daemon books the folder's cap in its
		// ledger under the id `folder release` names.
		if *name == "" {
			*name = *project + "-" + newID()[:8]
		}
		argv = append(argv, "-project", *project, "-id", *name)
	case "release", "rechain", "status", "lease", "unlease":
		if len(positional) != 1 {
			return usageError{fmt.Errorf("folder %s takes one folder id", op)}
		}
		argv = append(argv, "-id", positional[0])
		if op == "lease" || op == "unlease" {
			argv = append(argv, "-pid", strconv.Itoa(*holder))
			if *label != "" {
				argv = append(argv, "-label", *label)
			}
		}
	case "ls":
		if len(positional) != 0 {
			return usageError{errors.New("folder ls takes no arguments")}
		}
	}
	if *base == "" || op == "release" || op == "lease" || op == "unlease" || op == "ls" || op == "status" {
		if *asJSON {
			argv = append(argv, "-json")
		}
		return relay(ctx, argv)
	}
	if op == "rechain" {
		// A rechain follows the published line: the base is a commit of it,
		// named by its full id (the service checks it).
		commit, err := gitOutput("", "rev-parse", "--verify", *base+"^{commit}")
		if err != nil {
			if !oidPattern.MatchString(*base) {
				return err
			}
			commit = *base
		}
		argv = append(argv, "-base", commit)
		if *asJSON {
			argv = append(argv, "-json")
		}
		return relay(ctx, argv)
	}
	// create --base REV: the commit and what it needs beyond the published
	// line go as a pack (as exec -commit sends them); the service keeps them
	// in the folder's own object store.
	commit, objects, modules, err := candidateStreams(ctx, *project, *base)
	if err != nil {
		return err
	}
	modules.Close()
	defer objects.Close()
	argv = append(argv, "-base", commit, "-objects-fd", "3")
	if *asJSON {
		argv = append(argv, "-json")
	}
	return relay(ctx, argv, objects)
}

// ---------------------------------------------------------------- service

// folderCommand is `folder -config C -op OP ...`, run as the service (by the
// daemon for a client, or by an operator).
func folderCommand(ctx context.Context, args []string) (err error) {
	flags := flag.NewFlagSet("folder", flag.ContinueOnError)
	configPath := configFlag(flags)
	op := flags.String("op", "", "create, release, ls or rechain")
	project := flags.String("project", "", "project (create)")
	id := flags.String("id", "", "folder id")
	base := flags.String("base", "", "full commit id")
	asJSON := flags.Bool("json", false, "print one JSON object")
	objectsFD := flags.Int("objects-fd", -1, "descriptor carrying a pack with the base's objects (create)")
	holder := flags.Int("pid", 0, "holder process (lease, unlease)")
	label := flags.String("label", "", "holder label (lease)")
	if err := flags.Parse(args); err != nil {
		return usageError{err}
	}
	// recover: the operator's and the daemon's (recoveryPass), never a client's.
	if !(folderOps.MatchString(*op) || folderServiceOps.MatchString(*op) && os.Getenv(peerUIDEnv) == "") || flags.NArg() != 0 && *op != "undelete" {
		return usageError{errors.New("folder -op create|release|ls|rechain|status|undelete|recover|shadow|tick [-project P] [-id ID] [-base OID] [-objects-fd 3] [-json] [PATH... (undelete)]")}
	}
	if (*op == "status" || *op == "lease" || *op == "unlease" || *op == "undelete") && *id == "" {
		return usageError{fmt.Errorf("folder -op %s needs -id", *op)}
	}
	cfg, err := loadConfig(*configPath)
	if err != nil {
		return err
	}
	if *op != "recover" && *op != "tick" {
		cfg.folderJobWait = cfg.lockTimeout()
	}
	audit := setupLogging(cfg, "folder")
	defer func() {
		if err != nil {
			logger.Error(err.Error(), "exit", exitCode(err))
		}
		audit.Close()
	}()
	_, uid, _ := caller()
	switch *op {
	case "create":
		var objects *os.File
		if *objectsFD >= 0 {
			objects = os.NewFile(uintptr(*objectsFD), "objects")
		}
		return folderCreate(ctx, cfg, uid, *project, *id, *base, objects, *asJSON)
	case "release":
		return folderRelease(ctx, cfg, uid, *id)
	case "lease":
		return folderLeaseCommand(cfg, uid, *id, *holder, *label, *asJSON)
	case "unlease":
		return folderUnleaseCommand(cfg, uid, *id, *holder)
	case "rechain":
		return folderRechain(ctx, cfg, uid, *id, *base, *asJSON)
	case "recover":
		return folderRecover(ctx, cfg, *id)
	case "shadow":
		return folderShadowCommand(ctx, cfg, *id, *asJSON)
	case "tick":
		return folderTick(ctx, cfg, *id, *asJSON)
	case "status":
		return folderStatus(cfg, uid, *id)
	case "undelete":
		return folderUndeleteCommand(ctx, cfg, uid, *id, flags.Args())
	}
	// -id is the agent channel's (folder_agent.go: `folder -op ls -id <id>`):
	// one folder's agent lists that folder, never its owner's others.
	return folderList(cfg, uid, *id, *asJSON)
}

// operator: the service itself (a direct call with -config) may act on any
// folder; a client only on its own.
func folderAllowed(r *folderRecord, uid int) error {
	if uid == os.Geteuid() || uid == r.OwnerUID {
		return nil
	}
	return usageError{fmt.Errorf("folder %s belongs to uid %d, not to the caller (uid %d)", r.ID, r.OwnerUID, uid)}
}

func lockFolder(cfg *Config, id string) (*os.File, error) {
	return lockFolderWithin(cfg, id, cfg.lockTimeout())
}

// projectFolders names the project's folders: those with a record and those
// whose create (or adopt) is in flight — its journal <id>.create, the record
// as planned, exists before the record does, so a down -purge checking only
// records would delete the project under a running create.
func projectFolders(cfg *Config, name string) []string {
	var ids []string
	seen := map[string]bool{}
	files, _ := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.json"))
	for _, f := range files {
		id := strings.TrimSuffix(filepath.Base(f), ".json")
		if r, err := loadFolder(cfg, id); err == nil && r.Project == name {
			ids, seen[id] = append(ids, id), true
		}
	}
	creates, _ := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.create"))
	for _, f := range creates {
		id := strings.TrimSuffix(filepath.Base(f), ".create")
		var r folderRecord
		if data, err := os.ReadFile(f); err == nil && json.Unmarshal(data, &r) == nil && r.Project == name && !seen[id] {
			ids = append(ids, id+" (being created)")
		}
	}
	return ids
}

func folderLockPath(cfg *Config, id string) string {
	return filepath.Join(cfg.lockDir(), "folder-"+id)
}

// folderJobLockPath is deliberately outside the folder- namespace: folder IDs
// may begin with job-, but no folder lock (folder-<id>) can be job-<id>.
func folderJobLockPath(cfg *Config, id string) string {
	return filepath.Join(cfg.lockDir(), "job-"+id)
}

// lockFolderJobWithin takes only the current job-<id> lock (timeout 0: one
// try). It deliberately neither reads nor takes folder-job-<id>: that name is
// indistinguishable from the folder lock of folder job-<id>. Activation needs
// no prior-release job running; legacy files are residue this release leaves.
func lockFolderJobWithin(cfg *Config, id string, timeout time.Duration) (*os.File, error) {
	if err := os.MkdirAll(cfg.lockDir(), 0700); err != nil {
		return nil, err
	}
	return lockVerified(folderJobLockPath(cfg, id), unix.LOCK_EX, timeout, "folder "+id+" job lock", nil)
}

// lockFolderWithin takes the folder's lock state/locks/folder-<id> (timeout
// 0: one try). forgetFolder unlinks the file while holding it when the folder
// is released, reaped or its create undone, so the lock is verified
// (lockVerified): a waiter that locked the unlinked inode takes it again on
// the file now at the path.
func lockFolderWithin(cfg *Config, id string, timeout time.Duration) (*os.File, error) {
	if err := os.MkdirAll(cfg.lockDir(), 0700); err != nil {
		return nil, err
	}
	return lockVerified(folderLockPath(cfg, id), unix.LOCK_EX, timeout, "folder "+id+" lock", nil)
}

// forgetFolder removes what is named only by the folder's id and outlives its
// store: the agent request list (a new folder of the same id must not inherit
// its request ids, agentRequestKnown) and, last, the folder lock, which the
// caller holds (see lockFolderWithin). Called at the end of removeFolder
// (release, reap, recoverRemove) and of undoCreate.
func forgetFolder(cfg *Config, id string) error {
	// No previous-release folder-job-<id> name appears here. It can be a
	// residue, or the ordinary folder lock of folder job-<id>.
	for _, p := range []string{agentRequestsPath(cfg, id), folderJobLockPath(cfg, id), folderLockPath(cfg, id)} {
		if err := os.Remove(p); err != nil && !errors.Is(err, os.ErrNotExist) {
			return fmt.Errorf("folder %s: remove %s: %w", id, p, err)
		}
	}
	return nil
}

// chainLowers resolves the committed snapshot NAME (or its flat- checkpoint)
// and pins its chain with the view snapshot KEY: the lowers, top first.
// A view a folder record names is a sweep root by name (gc.go planSweep,
// folderViews), and the view's ancestors are protected with it.
func chainLowers(ctx context.Context, cfg *Config, sn Snapshotter, name, key string) ([]string, error) {
	maint, err := lockMaintenance(cfg, unix.LOCK_SH)
	if err != nil {
		return nil, err
	}
	defer maint.Close()
	source, _, err := snapshotDepth(ctx, sn, name)
	if err != nil {
		return nil, err
	}
	mounts, err := sn.View(ctx, key, source)
	if err != nil {
		return nil, fmt.Errorf("folder: view of %s: %w", source, err)
	}
	lowers, err := mountLowers(mounts)
	if err != nil {
		_ = sn.Remove(ctx, key)
		return nil, err
	}
	return lowers, nil
}

// mountLowers reads the layer directories (top first) of a read-only view.
func mountLowers(mounts []Mount) ([]string, error) {
	if len(mounts) != 1 {
		return nil, fmt.Errorf("folder: a view has %d mounts, expected 1", len(mounts))
	}
	m := mounts[0]
	if m.Type == "bind" {
		return []string{m.Source}, nil
	}
	for _, opt := range m.Options {
		if v, ok := strings.CutPrefix(opt, "lowerdir="); ok {
			return strings.Split(v, ":"), nil
		}
	}
	return nil, fmt.Errorf("folder: a view mount of type %s names no lowerdir (%v)", m.Type, m.Options)
}

// nearestGeneration is the snapshot of the nearest first-parent ancestor of
// COMMIT (itself first) in the project's current epoch, the rule verify
// uses; repo is a repository that has COMMIT.
func nearestGeneration(ctx context.Context, p *project, repo, commit string, records map[string]Info) (string, string, error) {
	out, err := sessionCommandContext(ctx, "git", "-C", repo, "rev-list", "--first-parent", "--max-count=256", commit, "--").Output()
	if err != nil {
		return "", "", fmt.Errorf("folder: list the first-parent history of %s: %w", commit, err)
	}
	for _, oid := range strings.Fields(string(out)) {
		name := p.prefix(p.state.Epoch) + oid
		for _, candidate := range []string{name, "flat-" + name} {
			if info, ok := records[candidate]; ok && info.Kind == KindCommitted {
				return name, oid, nil
			}
		}
	}
	return "", "", fmt.Errorf("folder: no snapshot %s<oid> for %s or any of its 256 nearest first-parent ancestors", p.prefix(p.state.Epoch), commit)
}

func (p *project) folderCaps(cfg *Config) (maxUpper, trashMax uint64) {
	maxUpper = reservationFactor * cfg.defaultWorktreeReservation()
	trashMax = 1 << 30
	if f := p.file.Folder; f != nil {
		if f.MaxUpperBytes != "" {
			maxUpper, _ = parseSize(f.MaxUpperBytes)
		}
		if f.TrashMaxBytes != "" {
			trashMax, _ = parseSize(f.TrashMaxBytes)
		}
	}
	return maxUpper, trashMax
}

func folderCreate(ctx context.Context, cfg *Config, uid int, name, id, base string, objects *os.File, asJSON bool) (err error) {
	if objects != nil {
		defer objects.Close()
	}
	p, err := loadProject(cfg, name)
	if err != nil {
		return err
	}
	if p.file.Path == "" {
		return usageError{fmt.Errorf("project %s declares no path: a folder stands on its source snapshots", name)}
	}
	if id == "" {
		id = name + "-" + newID()[:8]
	}
	if !folderID.MatchString(id) {
		return usageError{fmt.Errorf("folder id %q must match %s", id, folderID)}
	}
	if err := checkLinger(); err != nil {
		return err
	}
	lock, err := lockFolder(cfg, id)
	if err != nil {
		return err
	}
	defer lock.Close()
	if _, err := os.Stat(folderRecordPath(cfg, id)); err == nil {
		return usageError{fmt.Errorf("folder %s exists", id)}
	}
	gid := uid
	if u, err := user.LookupId(strconv.Itoa(uid)); err == nil {
		gid, _ = strconv.Atoi(u.Gid)
	}
	maxUpper, trashMax := p.folderCaps(cfg)
	// The record's kind is the base kind's, and its part of the record is the
	// kind's: a git folder carries the repository it builds, an overlay folder
	// carries none (its base has no repository at all). Written here, before
	// anything of the folder is.
	kind, err := folderKindForBase(p.state.Kind)
	if err != nil {
		return err
	}
	r := &folderRecord{ID: id, Project: name, OwnerUID: uid, OwnerGID: gid, Store: cfg.folderStore(id), Kind: kind.Kind(),
		Parent: filepath.Join(cfg.foldersDir(), id), PathInContainer: p.file.Path,
		MaxUpperBytes: maxUpper, TrashMaxBytes: trashMax, Created: time.Now().UTC().Format(time.RFC3339)}
	if kind.Kind() == (gitFolder{}).Kind() {
		r.Git = &folderGit{}
	}
	r.Mount = filepath.Join(r.Parent, filepath.Base(p.file.Path))
	if r.BuildDirs, r.IgnoredWork, err = p.folderWorkRules(); err != nil {
		return err
	}
	if r.Git != nil {
		r.Git.Repo, r.Git.EmptyHooks, r.Git.Canonical = cfg.folderRepo(name, id), cfg.folderEmptyHooks(name), p.repo
		r.Git.RepoParent = filepath.Join(cfg.foldersDir(), id+".repo")
		r.Git.RepoMount = filepath.Join(r.Git.RepoParent, id+".git")
	}
	r.Views = 1
	r.View = fmt.Sprintf("folder-%s-%d", id, r.Views)
	// The create's journal (the record as planned) exists before anything of
	// the folder does: a create killed at any later point is undone by
	// folderRecover (recoveryPass) from it, so no half-built store, view or
	// repository remains.
	if err := os.MkdirAll(cfg.folderStateDir(), 0700); err != nil {
		return err
	}
	if err := saveCreateJournal(cfg, r); err != nil {
		return err
	}
	killPoint("folder-create-journaled")
	testPause("folder-create-journaled")
	if err := os.MkdirAll(filepath.Dir(r.Store), 0700); err != nil {
		return err
	}
	if err := os.Mkdir(r.Store, 0700); err != nil {
		os.Remove(folderCreatePath(cfg, id))
		return fmt.Errorf("folder %s: create its store %s: %w", id, r.Store, err)
	}
	sn, closeSn, err := dial(cfg)
	if err != nil {
		os.RemoveAll(r.Store)
		os.Remove(folderCreatePath(cfg, id))
		return err
	}
	defer closeSn()
	created := false
	defer func() {
		if err != nil && !created {
			if rerr := undoCreate(context.Background(), cfg, sn, r); rerr != nil {
				err = fmt.Errorf("%w; undoing the create: %v (the next recovery pass retries)", err, rerr)
			}
		}
	}()
	bk, err := kindOf(p)
	if err != nil {
		return err
	}
	if bk.Kind() == overlayKindName {
		// An overlay base has no repository and no published line: the folder
		// pins the base's current version (the base kind's Generation, the
		// version key) and the layers of that version. Nothing of the git base
		// resolution below runs for it -- that path is where the defect this
		// fixes came from: create walked refs/heads/published in a repository
		// that does not exist.
		if base != "" {
			return usageError{fmt.Errorf("folder: project %s is an overlay base: its folders pin the base's current version, and --base names a commit, which it has none of", name)}
		}
		gen, e := pinOverlayFolder(ctx, cfg, sn, r, base)
		if e != nil {
			return e
		}
		killPoint("folder-create-view")
		var report map[string]any
		if e := folderJob(ctx, cfg, r, r.Pending, &report); e != nil {
			return e
		}
		r.Pending = nil
		if e := saveFolder(cfg, r); e != nil {
			return e
		}
		killPoint("folder-create-prepared")
		if e := startFolderMount(cfg, r); e != nil {
			return e
		}
		killPoint("folder-create-mounted")
		if e := os.Remove(folderCreatePath(cfg, id)); e != nil {
			return e
		}
		created = true
		logger.Info("folder created", "folder", id, "project", name, "owner_uid", uid, "base", gen, "generation", r.Generation, "lowers", len(r.Lowers), "kind", kind.Kind())
		return printFolder(cfg, r, asJSON)
	}
	repo := p.repo
	if base == "" {
		if base, err = gitOutput(p.repo, "rev-parse", "--verify", publishedRef+"^{commit}"); err != nil {
			return fmt.Errorf("folder: project %s has no published line: %w", name, err)
		}
	} else if objects != nil {
		// The client's commits go into a repository of the folder's own
		// (borrowing the canonical objects), never into the canonical one.
		r.Git.SentObjects = filepath.Join(r.Store, "sent.git")
		if err := initBorrowing(r.Git.SentObjects, filepath.Join(p.repo, "objects")); err != nil {
			return err
		}
		if err := receiveObjects(r.Git.SentObjects, objects); err != nil {
			return err
		}
		objects = nil
		repo = r.Git.SentObjects
	}
	if _, err := gitOutput(repo, "cat-file", "-e", base+"^{commit}"); err != nil {
		return usageError{fmt.Errorf("folder: base %s is not a commit the service has (send it with --base from your repository)", base)}
	}
	records, err := walkRecords(ctx, sn)
	if err != nil {
		return err
	}
	r.Git.Base = base
	if r.Generation, r.Git.GenCommit, err = nearestGeneration(ctx, p, repo, base, records); err != nil {
		return err
	}
	if r.Lowers, err = chainLowers(ctx, cfg, sn, r.Generation, r.View); err != nil {
		return err
	}
	killPoint("folder-create-view")
	r.Git.Head = r.Git.GenCommit
	r.Pending = &folderPending{Op: "prepare", Base: base}
	if err := saveFolder(cfg, r); err != nil {
		return err
	}
	var report map[string]any
	if err := folderJob(ctx, cfg, r, r.Pending, &report); err != nil {
		return err
	}
	if r.Git.GenCommit != base {
		r.Git.Head = base
		r.Git.Materialized = jsonStrings(report["written"])
		r.Git.Materialized = append(r.Git.Materialized, jsonStrings(report["deleted"])...)
	}
	r.Pending = nil
	if err := saveFolder(cfg, r); err != nil {
		return err
	}
	killPoint("folder-create-prepared")
	if err := startFolderMount(cfg, r); err != nil {
		return err
	}
	killPoint("folder-create-mounted")
	if err := os.Remove(folderCreatePath(cfg, id)); err != nil {
		return err
	}
	created = true
	logger.Info("folder created", "folder", id, "project", name, "owner_uid", uid, "base", base, "generation", r.Generation, "lowers", len(r.Lowers))
	return printFolder(cfg, r, asJSON)
}

// pinOverlayFolder orders generation selection and durable pin publication
// against updates and reclamation, without holding the base through mounting.
func pinOverlayFolder(ctx context.Context, cfg *Config, sn Snapshotter, r *folderRecord, base string) (string, error) {
	lock, err := upLockWithin(cfg, r.Project, "pinning an overlay version", cfg.lockTimeout())
	if err != nil {
		return "", err
	}
	defer lock.Close()
	p, err := loadProject(cfg, r.Project)
	if err != nil {
		return "", err
	}
	if p.state.Kind != overlayKindName || p.state.Down || p.file.Path != r.PathInContainer {
		return "", refusal{fmt.Errorf("folder %s: overlay base %s changed during create; retry", r.ID, r.Project)}
	}
	gen, err := overlayCreateBase(ctx, cfg, sn, p, r, base)
	if err != nil {
		return "", err
	}
	if err := saveCreateJournal(cfg, r); err != nil {
		return "", err
	}
	r.Pending = &folderPending{Op: "prepare", Base: gen}
	return gen, saveFolder(cfg, r)
}

// overlayCreateBase: what a folder of an OVERLAY base takes from its base at
// create -- the base's current version (the base kind's Generation, the version
// key) and the layers of that version, pinned in the record. It is the kind's
// answer in place of the git published line, which an overlay base does not have
// (the defect it fixes: create walked refs/heads/published in a repository that
// does not exist).
func overlayCreateBase(ctx context.Context, cfg *Config, sn Snapshotter, p *project, r *folderRecord, base string) (string, error) {
	if base != "" {
		return "", usageError{fmt.Errorf("folder: project %s is an overlay base: its folders pin the base's current version, and --base names a commit, which it has none of", p.name)}
	}
	records, err := walkRecords(ctx, sn)
	if err != nil {
		return "", err
	}
	bk, err := kindOf(p)
	if err != nil {
		return "", err
	}
	gen, err := bk.Generation(ctx, p, records)
	if err != nil {
		return "", err
	}
	if gen == "" {
		return "", usageError{fmt.Errorf("folder: project %s has no version yet; up it with a tar first", p.name)}
	}
	r.Generation = gen
	if r.Lowers, err = chainLowers(ctx, cfg, sn, gen, r.View); err != nil {
		return "", err
	}
	r.Pending = &folderPending{Op: "prepare", Base: gen}
	return gen, nil
}

func folderCreatePath(cfg *Config, id string) string {
	return filepath.Join(cfg.folderStateDir(), id+".create")
}

func saveCreateJournal(cfg *Config, r *folderRecord) error {
	data, err := json.Marshal(r)
	if err != nil {
		return err
	}
	return writeAtomic(folderCreatePath(cfg, r.ID), append(data, '\n'))
}

// undoCreate removes everything a create made, each step idempotent: the
// mounts, the store, the repository (and its .tmp), the directories, the
// view, the record, and last the journal.
func undoCreate(ctx context.Context, cfg *Config, sn Snapshotter, r *folderRecord) error {
	if err := stopFolderMount(cfg, r); err != nil {
		return err
	}
	if err := folderJob(ctx, cfg, r, &folderPending{Op: "remove"}, nil); err != nil {
		return err
	}
	if err := sn.Remove(ctx, r.View); err != nil && !isNotFound(err) {
		return fmt.Errorf("remove view %s: %w", r.View, err)
	}
	if err := os.Remove(folderRecordPath(cfg, r.ID)); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	if err := forgetFolder(cfg, r.ID); err != nil {
		return err
	}
	return os.Remove(folderCreatePath(cfg, r.ID))
}

// recoverCreate undoes a create its journal says was interrupted.
func recoverCreate(ctx context.Context, cfg *Config, id string) error {
	data, err := os.ReadFile(folderCreatePath(cfg, id))
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	var r folderRecord
	if err := json.Unmarshal(data, &r); err != nil {
		return fmt.Errorf("folder %s: parse its create journal: %w", id, err)
	}
	sn, closeSn, err := dial(cfg)
	if err != nil {
		return err
	}
	defer closeSn()
	if err := undoCreate(ctx, cfg, sn, &r); err != nil {
		return err
	}
	logger.Info("folder create recovered: undone", "folder", id)
	return nil
}

// lingerDir: systemd-logind's record of users whose manager runs without a
// login session.
const lingerDir = "/var/lib/systemd/linger"

// checkLinger refuses a folder when the service user's systemd user manager
// is not lingering: its folder units would be stopped with the manager when
// the user's last session ends (or never started without one).
func checkLinger() error {
	u, err := user.LookupId(strconv.Itoa(os.Geteuid()))
	if err != nil {
		return fmt.Errorf("folder: look up the service user (uid %d): %w", os.Geteuid(), err)
	}
	if _, err := os.Stat(filepath.Join(lingerDir, u.Username)); err != nil {
		return fmt.Errorf("folder: the service user %s does not linger (%v): its systemd user manager, which runs the folder units, stops with its last session; the operator runs `loginctl enable-linger %s` (deploy/provision.sh does)", u.Username, err, u.Username)
	}
	return nil
}

func jsonStrings(v any) []string {
	var out []string
	if list, ok := v.([]any); ok {
		for _, x := range list {
			if s, ok := x.(string); ok {
				out = append(out, s)
			}
		}
	}
	return out
}

// folderJob runs `folder-job` for R's pending operation in the job unit and
// waits for it; its JSON report (stdout) goes into REPORT.
//
// A job of the folder still running (started by a daemon that was stopped or
// died since; its unit outlives it) holds the folder's job lock. A round
// (recover, tick) does not wait: the job is not started and the operation
// stays pending — its journal, or the next tick — for the next round, as the
// round defers a folder whose lock is busy (folderRecover); a round at the
// daemon's start must not hold its readiness. A request waits for it as long
// as it waits for the folder lock (cfg.folderJobWait), then answers the
// refusal. The record's pending operation is not rewritten under the running
// job.
func folderJob(ctx context.Context, cfg *Config, r *folderRecord, pending *folderPending, report *map[string]any) error {
	if ctx.Err() != nil {
		// Stopped before the job started (a rollback or recovery step after
		// a cancelled job): no new job; the journal stays for the next round.
		return refusal{fmt.Errorf("folder %s: the %s job not started: cancelled: %w; the operation stays pending for the next round", r.ID, pending.Op, context.Cause(ctx))}
	}
	probe, err := lockFolderJobWithin(cfg, r.ID, cfg.folderJobWait)
	if err != nil {
		return fmt.Errorf("folder %s: %s job deferred (pending, the next round retries): a previous job of the folder still runs: %w", r.ID, pending.Op, err)
	}
	probe.Close()
	r.Pending = pending
	if err := saveFolder(cfg, r); err != nil {
		return err
	}
	self, err := engineBin()
	if err != nil {
		return err
	}
	unit := cfg.folderJobUnit(r.ID)
	args := []string{"--wait", "--pipe", "--quiet", "--collect",
		"--unit=" + unit, "-p", "Description=overlayfs-pipeline folder " + r.ID + " " + pending.Op}
	// Test builds only: the kill hooks reach the job (journal-points,
	// family folder-rechain); a release names none.
	for _, name := range []string{"KILL_AT", "KILL_ONCE"} {
		if v := testHook(name); v != "" {
			args = append(args, "-E", testHookPrefix+name+"="+v)
		}
	}
	cmd := userManager("systemd-run", append(args, self, "folder-job", "-config", cfg.path, "-id", r.ID)...)
	var stdout, stderr bytes.Buffer
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	if err := cmd.Start(); err != nil {
		return fmt.Errorf("folder %s: the %s job (unit %s) did not start: %w", r.ID, pending.Op, unit, err)
	}
	done := make(chan error, 1)
	go func() { done <- cmd.Wait() }()
	waited := false
	select {
	case err = <-done:
		waited = true
	case <-ctx.Done():
	}
	if ctx.Err() != nil {
		// This process was stopped (the daemon stopping, the client gone).
		// The job's unit is the user manager's and would outlive it, holding
		// the folder's job lock, so it is stopped here: the job cancels
		// within folderJobCancelBound (cancelFolderJobOnSignal), the stop
		// returns when the unit is inactive. systemd-run may have ended
		// first: in the daemon's cgroup it gets the same SIGTERM, and a
		// systemd-run --wait ended by SIGTERM leaves its unit running
		// (measured on systemd 261).
		out, serr := hostCtl(cfg.folderCtlUnit(r.ID), "/usr/bin/systemctl", "--user", "stop", unit).CombinedOutput()
		if !waited {
			<-done
		}
		stopped := "stopped"
		if serr != nil && !strings.Contains(string(out), "not loaded") {
			stopped = fmt.Sprintf("not stopped: %v: %s", serr, strings.TrimSpace(string(out)))
		}
		return refusal{fmt.Errorf("folder %s: the %s job (unit %s) cancelled: %w; its unit %s; the operation stays pending and the next round replays it", r.ID, pending.Op, unit, context.Cause(ctx), stopped)}
	}
	if err != nil {
		var exit *exec.ExitError
		if errors.As(err, &exit) && (exit.ExitCode() == 128+int(syscall.SIGTERM) || exit.ExitCode() == 128+int(syscall.SIGINT)) {
			// The job's own exit on SIGTERM/SIGINT (its unit stopped,
			// cancelFolderJobOnSignal): a cancellation, not a failure of
			// the folder.
			return refusal{fmt.Errorf("folder %s: the %s job (unit %s) cancelled by a signal (exit %d): %s; the operation stays pending and the next round replays it", r.ID, pending.Op, unit, exit.ExitCode(), strings.TrimSpace(stderr.String()))}
		}
		return fmt.Errorf("folder %s: the %s job (unit %s) failed: %w: %s", r.ID, pending.Op, unit, err, strings.TrimSpace(stderr.String()))
	}
	if report != nil {
		if err := json.Unmarshal(stdout.Bytes(), report); err != nil {
			return fmt.Errorf("folder %s: the %s job printed no report: %w: %q", r.ID, pending.Op, err, stdout.String())
		}
	}
	return nil
}

// startFolderMount starts the folder's two mount units: the tree
// (<service>-folder@<id>) and its repository (<service>-folder-git@<id>).
func startFolderMount(cfg *Config, r *folderRecord) error {
	self, err := engineBin()
	if err != nil {
		return err
	}
	type mountUnit struct{ unit, mountpoint, what string }
	// The tree's unit always; the repository's only for a folder that has one
	// (a folder created before S3, and every overlay folder, has none).
	units := []mountUnit{{cfg.folderUnit(r.ID), r.Mount, "tree"}}
	if r.Git != nil && r.Git.Repo != "" {
		units = append([]mountUnit{{cfg.folderGitUnit(r.ID), r.Git.RepoMount, "repository"}}, units...)
	}
	for _, u := range units {
		if folderUnitStateOf(cfg, r.ID, u.unit) == "active" {
			continue
		}
		args := []string{"/usr/bin/systemd-run", "--user", "--quiet", "--collect", "--unit=" + u.unit,
			"-p", "Description=overlayfs-pipeline folder " + r.ID + " (" + r.Project + ") " + u.what,
			// The fork daemonizes once it has mounted: the unit is started
			// exactly when the folder is usable.
			"-p", "Type=forking", "-p", "Restart=on-failure", "-p", "RestartSec=1",
			// SIGTERM ends the daemon without an unmount; the mountpoint is
			// detached after it.
			"-p", "ExecStopPost=-/usr/bin/fusermount3 -u -z " + u.mountpoint,
			self, "folder-mount", "-config", cfg.path, "-id", r.ID}
		if u.what == "repository" {
			args = append(args, "-git")
		}
		if out, err := hostCtl(cfg.folderCtlUnit(r.ID), args...).CombinedOutput(); err != nil {
			return fmt.Errorf("folder %s: start unit %s: %w: %s", r.ID, u.unit, err, strings.TrimSpace(string(out)))
		}
	}
	return nil
}

func stopFolderMount(cfg *Config, r *folderRecord) error {
	for _, unit := range []string{cfg.folderUnit(r.ID), cfg.folderGitUnit(r.ID)} {
		out, err := hostCtl(cfg.folderCtlUnit(r.ID), "/usr/bin/systemctl", "--user", "stop", unit).CombinedOutput()
		if err != nil && !strings.Contains(string(out), "not loaded") {
			return fmt.Errorf("folder %s: stop unit %s: %w: %s", r.ID, unit, err, strings.TrimSpace(string(out)))
		}
	}
	return nil
}

func folderUnitState(cfg *Config, id string) string {
	return folderUnitStateOf(cfg, id, cfg.folderUnit(id))
}

func folderUnitStateOf(cfg *Config, id, unit string) string {
	out, _ := hostCtl(cfg.folderCtlUnit(id), "/usr/bin/systemctl", "--user", "is-active", unit).Output()
	return strings.TrimSpace(string(out))
}

func folderRelease(ctx context.Context, cfg *Config, uid int, id string) error {
	lock, err := lockFolder(cfg, id)
	if err != nil {
		return err
	}
	defer lock.Close()
	r, err := loadFolder(cfg, id)
	if err != nil {
		return err
	}
	if _, err := folderKindOf(r); err != nil {
		return err
	}
	if err := folderAllowed(r, uid); err != nil {
		return err
	}
	if l := liveLease(cfg, r); l != nil {
		return usageError{fmt.Errorf("folder release %s refused: it is leased by %s; the holder releases it, or the lease frees when the holder exits or stops renewing", id, l.holder())}
	}
	if err := stopFolderMount(cfg, r); err != nil {
		return err
	}
	// S5: the upper goes only after the shadow holds the folder's final
	// state (taken on the stopped upper); a lost folder has nothing to take.
	shadow := ""
	// A folder with no git part (an overlay base's) has no repository to shadow: the record's
	// Git is nil, not empty (the same read as the agent channel's sync and the folder pass; the
	// kind sweep of 7ea5363 left this one out and the release panicked for it).
	if r.Lost == nil && r.Git != nil && r.Git.Repo != "" && folderLostReason(r) == "" {
		if _, err := takeFolderShadow(ctx, cfg, r); err != nil {
			if merr := startFolderMount(cfg, r); merr != nil {
				err = fmt.Errorf("%w; and the folder could not be mounted again: %v", err, merr)
			}
			return fmt.Errorf("folder release %s refused: its shadow could not be taken, so its upper stays: %w", id, err)
		}
		if r.Git.Waiting != nil {
			// Ruling F8: the state names objects the client never delivered;
			// the release goes on (the shadow repository goes with the folder).
			logger.Warn("folder release: no final shadow, it waits for objects the client never delivered", "folder", id, "reason", r.Git.Waiting.Reason)
		} else {
			shadow = r.Git.Shadow.Commit
		}
	}
	if err := removeFolder(ctx, cfg, r); err != nil {
		return err
	}
	logger.Info("folder released", "folder", id, "project", r.Project, "owner_uid", r.OwnerUID, "shadow", shadow)
	fmt.Fprintf(os.Stdout, "released %s\n", id)
	return nil
}

func folderRechain(ctx context.Context, cfg *Config, uid int, id, base string, asJSON bool) (err error) {
	lock, err := lockFolder(cfg, id)
	if err != nil {
		return err
	}
	defer lock.Close()
	r, err := loadFolder(cfg, id)
	if err != nil {
		return err
	}
	if _, err := folderKindOf(r); err != nil {
		return err
	}
	if err := folderAllowed(r, uid); err != nil {
		return err
	}
	p, err := loadProject(cfg, r.Project)
	if err != nil {
		return err
	}
	sn, closeSn, err := dial(cfg)
	if err != nil {
		return err
	}
	defer closeSn()
	records, err := walkRecords(ctx, sn)
	if err != nil {
		return err
	}
	if base == "" {
		k, err := kindOf(p)
		if err != nil {
			return err
		}
		gen, err := k.Generation(ctx, p, records)
		if err != nil {
			return err
		}
		if gen == "" {
			return fmt.Errorf("folder: project %s has no generation on its published line", p.name)
		}
		base = strings.TrimPrefix(gen, p.prefix(p.state.Epoch))
	}
	// A rechain follows the published line forward: the new base is on it,
	// descends from the folder's base, and has a snapshot of its own.
	if err := sessionCommand("git", "-C", p.repo, "merge-base", "--is-ancestor", base, publishedRef).Run(); err != nil {
		return usageError{fmt.Errorf("folder rechain: %s is not on the published line of %s", base, p.name)}
	}
	if err := sessionCommand("git", "-C", p.repo, "merge-base", "--is-ancestor", r.Git.Base, base).Run(); err != nil && r.Git.SentObjects == "" {
		return usageError{fmt.Errorf("folder rechain: %s does not descend from the folder's base %s", base, r.Git.Base)}
	}
	gen := p.prefix(p.state.Epoch) + base
	if info, ok := records[gen]; !ok || info.Kind != KindCommitted {
		if info, ok := records["flat-"+gen]; !ok || info.Kind != KindCommitted {
			return usageError{fmt.Errorf("folder rechain: %s has no snapshot %s", base, gen)}
		}
	}
	if base == r.Git.Base {
		return printFolder(cfg, r, asJSON)
	}
	// R4: the journal names the new view before it exists, so a kill at any
	// later step is finished or undone by folderRecover (recoveryPass).
	j := &folderJournal{Base: base, OldBase: r.Git.Base, Generation: gen, View: fmt.Sprintf("folder-%s-%d", id, r.Views+1),
		OldView: r.View, Started: time.Now().UTC().Format(time.RFC3339)}
	if err := saveJournal(cfg, id, j); err != nil {
		return err
	}
	killPoint("folder-journaled")
	if j.Lowers, err = chainLowers(ctx, cfg, sn, gen, j.View); err != nil {
		_ = os.Remove(folderJournalPath(cfg, id))
		return err
	}
	if err := saveJournal(cfg, id, j); err != nil {
		return err
	}
	killPoint("folder-view")
	if err := stopFolderMount(cfg, r); err != nil {
		return rollBackRechain(ctx, cfg, sn, r, j, err)
	}
	killPoint("folder-stopped")
	report, err := runRechainJob(ctx, cfg, r, j)
	if why, _ := report["waiting"].(string); err == nil && why != "" {
		// Ruling F8: the rechain needs objects the service does not have.
		// Nothing changed in the upper (the job stopped before its plan):
		// the folder goes back to its chain and the rechain is performed
		// inside its next request, after that request's pack import.
		if err := rollBackRechain(ctx, cfg, sn, r, j, nil); err != nil {
			return err
		}
		r.Git.WaitingRechain = &folderWaiting{At: time.Now().UTC().Format(time.RFC3339), Reason: why, Base: base}
		if err := saveFolder(cfg, r); err != nil {
			return err
		}
		logger.Warn("folder rechain deferred to the folder's next request", "folder", id, "base", base, "reason", why)
		if asJSON {
			out := folderView(cfg, r)
			out["rechain"] = report
			return json.NewEncoder(os.Stdout).Encode(out)
		}
		return printFolder(cfg, r, false)
	}
	if err != nil {
		if _, perr := os.Stat(filepath.Join(r.planDir(), "plan.json")); perr == nil {
			// The upper may be half written: only finishing is safe; the
			// next recovery pass retries it.
			return fmt.Errorf("%w; the rechain's plan exists, so the next recovery pass finishes it", err)
		}
		return rollBackRechain(ctx, cfg, sn, r, j, err)
	}
	r.Git.WaitingRechain = nil
	if err := finishRechain(ctx, cfg, sn, r, j, report); err != nil {
		return err
	}
	logger.Info("folder rechained", "folder", id, "base", base, "head", r.Git.Head, "conflicts", len(r.Git.Conflicts),
		"written", len(jsonStrings(report["written"])), "deleted_build_outputs", len(jsonStrings(report["deleted_build_outputs"])),
		"dropped_same", len(jsonStrings(report["dropped_same_as_new_lower"])))
	if asJSON {
		out := folderView(cfg, r)
		out["rechain"] = report
		return json.NewEncoder(os.Stdout).Encode(out)
	}
	return printFolder(cfg, r, false)
}

// folderJournal is <state>/folders/<id>.rechain: a rechain in progress.
// Before the job's plan exists (<store>/rechain-plan/plan.json) nothing in
// the upper has changed and a recovery rolls back (drops the new view,
// mounts the old chain); from the plan on the job is idempotent and a
// recovery rolls forward (reruns it, records the new chain, drops the old
// view, mounts).
type folderJournal struct {
	Base       string   `json:"base"`
	OldBase    string   `json:"old_base"`
	Generation string   `json:"generation"`
	View       string   `json:"view"`
	OldView    string   `json:"old_view"`
	Lowers     []string `json:"lowers,omitempty"`
	Started    string   `json:"started"`
}

func folderJournalPath(cfg *Config, id string) string {
	return filepath.Join(cfg.folderStateDir(), id+".rechain")
}
func (r *folderRecord) planDir() string { return filepath.Join(r.Store, "rechain-plan") }

func saveJournal(cfg *Config, id string, j *folderJournal) error {
	data, err := json.Marshal(j)
	if err != nil {
		return err
	}
	return writeAtomic(folderJournalPath(cfg, id), append(data, '\n'))
}

func loadJournal(cfg *Config, id string) (*folderJournal, error) {
	data, err := os.ReadFile(folderJournalPath(cfg, id))
	if err != nil {
		return nil, err
	}
	var j folderJournal
	if err := json.Unmarshal(data, &j); err != nil {
		return nil, fmt.Errorf("folder %s: parse its rechain journal: %w", id, err)
	}
	return &j, nil
}

func runRechainJob(ctx context.Context, cfg *Config, r *folderRecord, j *folderJournal) (map[string]any, error) {
	var report map[string]any
	err := folderJob(ctx, cfg, r, &folderPending{Op: "rechain", Base: j.Base, OldBase: j.OldBase, NewLowers: j.Lowers}, &report)
	return report, err
}

// finishRechain records the new chain, drops the old view and mounts; each
// step is idempotent (a recovery of a journal whose record already names
// the new view resumes after the record).
func finishRechain(ctx context.Context, cfg *Config, sn Snapshotter, r *folderRecord, j *folderJournal, report map[string]any) error {
	if r.View != j.View {
		r.Views++
		r.View, r.Lowers, r.Git.Base, r.Generation, r.Git.GenCommit = j.View, j.Lowers, j.Base, j.Generation, j.Base
		r.Git.Head, _ = report["head"].(string)
		r.Git.Conflicts = jsonStrings(report["conflicts"])
		bytes, _ := report["deleted_build_bytes"].(float64)
		r.Git.Cleaned = &folderCleaned{Base: j.Base, Files: len(jsonStrings(report["deleted_build_outputs"])), Bytes: uint64(bytes)}
		r.Git.Rechains++
		r.Pending = nil
		if err := saveFolder(cfg, r); err != nil {
			return err
		}
	}
	killPoint("folder-recorded")
	if err := sn.Remove(ctx, j.OldView); err != nil && !isNotFound(err) {
		logger.Warn("folder: old view not removed", "folder", r.ID, "view", j.OldView, "error", err)
	}
	killPoint("folder-old-view-removed")
	if err := startFolderMount(cfg, r); err != nil {
		return err
	}
	if err := os.RemoveAll(r.planDir()); err != nil {
		return err
	}
	return os.Remove(folderJournalPath(cfg, r.ID))
}

// rollBackRechain undoes a rechain whose plan does not exist: the upper is
// untouched, so the folder comes back on its old chain.
func rollBackRechain(ctx context.Context, cfg *Config, sn Snapshotter, r *folderRecord, j *folderJournal, cause error) error {
	if err := folderJob(ctx, cfg, r, &folderPending{Op: "settle"}, nil); err != nil {
		return fmt.Errorf("%w; rolling back: %v", cause, err)
	}
	if err := sn.Remove(ctx, j.View); err != nil && !isNotFound(err) {
		return fmt.Errorf("%w; rolling back: remove view %s: %v", cause, j.View, err)
	}
	r.Pending = nil
	if err := saveFolder(cfg, r); err != nil {
		return err
	}
	if err := startFolderMount(cfg, r); err != nil {
		return fmt.Errorf("%w; and the folder could not be mounted again: %v", cause, err)
	}
	if err := os.Remove(folderJournalPath(cfg, r.ID)); err != nil {
		return err
	}
	return cause // nil: a rechain deferred to the next request (ruling F8)
}

// folderRecover ends every rechain a kill interrupted (ID "": all), rolled
// back before its plan exists, rolled forward from it. A folder whose lock is
// held (a rechain still running) is left to the next pass.
func folderRecover(ctx context.Context, cfg *Config, id string) error {
	ids := []string{id}
	creates, err := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.create"))
	if err != nil {
		return err
	}
	var errs []error
	for _, f := range creates {
		cid := strings.TrimSuffix(filepath.Base(f), ".create")
		if id != "" && cid != id {
			continue
		}
		lock, err := lockFolderWithin(cfg, cid, 0)
		if err != nil {
			logger.Info("folder create recovery deferred: the folder is busy", "folder", cid, "error", err)
			continue
		}
		if err := recoverCreate(ctx, cfg, cid); err != nil {
			errs = append(errs, fmt.Errorf("folder %s: %w", cid, err))
		}
		lock.Close()
	}
	// Removals (release, reap) and restores after a store loss, journaled.
	for _, kind := range []string{"remove", "restore"} {
		journals, err := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*."+kind))
		if err != nil {
			return err
		}
		for _, f := range journals {
			jid := strings.TrimSuffix(filepath.Base(f), "."+kind)
			if id != "" && jid != id {
				continue
			}
			lock, err := lockFolderWithin(cfg, jid, 0)
			if err != nil {
				logger.Info("folder "+kind+" recovery deferred: the folder is busy", "folder", jid, "error", err)
				continue
			}
			if kind == "remove" {
				err = recoverRemove(ctx, cfg, jid)
			} else {
				err = recoverRestore(ctx, cfg, jid)
			}
			if err != nil {
				errs = append(errs, fmt.Errorf("folder %s: %w", jid, err))
			}
			lock.Close()
		}
	}
	if id == "" {
		files, err := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.rechain"))
		if err != nil {
			return err
		}
		ids = nil
		for _, f := range files {
			ids = append(ids, strings.TrimSuffix(filepath.Base(f), ".rechain"))
		}
	}
	for _, id := range ids {
		if err := recoverOne(ctx, cfg, id); err != nil {
			errs = append(errs, fmt.Errorf("folder %s: %w", id, err))
		}
	}
	return errors.Join(errs...)
}

func recoverOne(ctx context.Context, cfg *Config, id string) error {
	lock, err := lockFolderWithin(cfg, id, 0)
	if err != nil {
		logger.Info("folder recovery deferred: the folder is busy", "folder", id, "error", err)
		return nil
	}
	defer lock.Close()
	j, err := loadJournal(cfg, id)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	r, err := loadFolder(cfg, id)
	if err != nil {
		return err
	}
	sn, closeSn, err := dial(cfg)
	if err != nil {
		return err
	}
	defer closeSn()
	switch {
	case r.View == j.View:
		logger.Info("folder rechain recovered: rolled forward from the record", "folder", id, "base", j.Base)
		return finishRechain(ctx, cfg, sn, r, j, nil)
	case len(j.Lowers) > 0 && fileExists(filepath.Join(r.planDir(), "plan.json")):
		if err := stopFolderMount(cfg, r); err != nil {
			return err
		}
		report, err := runRechainJob(ctx, cfg, r, j)
		if err != nil {
			return err
		}
		logger.Info("folder rechain recovered: rolled forward from its plan", "folder", id, "base", j.Base)
		return finishRechain(ctx, cfg, sn, r, j, report)
	}
	cause := fmt.Errorf("folder %s: rechain onto %s interrupted before its plan", id, j.Base)
	if err := rollBackRechain(ctx, cfg, sn, r, j, cause); err != cause {
		return err
	}
	logger.Info("folder rechain recovered: rolled back", "folder", id, "base", j.Base)
	return nil
}

// roundCancel: a round (`folder -op recover|tick`) cancelled with the
// daemon gets SIGTERM, not exec.CommandContext's SIGKILL, so it stops the job
// unit it waits for (folderJob) instead of leaving it running past the
// daemon with the folder's job lock held (task #111: the next daemon's rounds
// deferred those folders). SIGKILL only after the job's own bound and the
// stop's.
func roundCancel(cmd *exec.Cmd) {
	cmd.Cancel = func() error { return cmd.Process.Signal(syscall.SIGTERM) }
	cmd.WaitDelay = folderJobCancelBound + 10*time.Second
}

func fileExists(path string) bool {
	_, err := os.Stat(path)
	return err == nil
}

// recoverFolders is recoveryPass's step for folders: `folder -op recover`
// as a child, so a hung job cannot stop the pass's other steps for long.
func recoverFolders(ctx context.Context, cfg *Config) {
	files, _ := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.rechain"))
	creates, _ := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.create"))
	removes, _ := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.remove"))
	restores, _ := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.restore"))
	if len(files)+len(creates)+len(removes)+len(restores) == 0 {
		return
	}
	self, err := engineBin()
	if err != nil {
		return
	}
	cmd := sessionCommandContext(ctx, self, "folder", "-config", cfg.path, "-op", "recover")
	roundCancel(cmd)
	out, err := cmd.CombinedOutput()
	if err != nil {
		logger.Warn("folder recovery failed; retried next pass", "error", err, "output", strings.TrimSpace(string(out)))
	}
}

func folderView(cfg *Config, r *folderRecord) map[string]any {
	// A record without its kind's part (written before a kind held fields of
	// its own, or one of another kind) shows the zero values below.
	if r.Git == nil {
		r2 := *r
		r2.Git = &folderGit{}
		r = &r2
	}
	view := map[string]any{
		"id": r.ID, "project": r.Project, "owner_uid": r.OwnerUID,
		"mount": r.Mount, "parent": r.Parent, "path_in_container": r.PathInContainer,
		// The sandbox binds the parent at the build path's directory, so
		// the folder appears at path_in_container.
		"bind": map[string]string{"source": r.Parent, "target": filepath.Dir(r.PathInContainer)},
		"base": r.Git.Base, "head": r.Git.Head, "generation": r.Generation, "materialized": r.Git.Materialized,
		"conflicts": r.Git.Conflicts, "rechains": r.Git.Rechains, "unit": cfg.folderUnit(r.ID), "state": folderUnitState(cfg, r.ID),
		"caps":   map[string]uint64{"max_upper_bytes": r.MaxUpperBytes, "trash_max_bytes": r.TrashMaxBytes},
		"limits": map[string]any{"lockfile": true, "git_refs": "HEAD"},
		// S3: the folder's repository (the sandbox binds repo_bind's source
		// at its target, the canonical repository read-only at /git-store),
		// and its agent channel.
		"repo":         r.Git.Repo,
		"repo_bind":    map[string]string{"source": r.Git.RepoParent, "target": filepath.Dir(r.Git.Repo)},
		"repo_mount":   r.Git.RepoMount,
		"git_store":    map[string]string{"source": r.Git.Canonical, "target": gitStore},
		"agent_socket": agentSocketPath(r),
		"created":      r.Created,
		// What the last rechain deleted (ignored files under build_dirs).
		"build_dirs": r.BuildDirs,
		"cleaned":    r.Git.Cleaned,
		// S5: the shadow, what a restore after a store loss kept and lost,
		// or why the folder is lost; the cap, the upper's bytes (charged)
		// and what the ledger books beyond them.
		"shadow":   r.Git.Shadow,
		"restored": r.Restored,
		"lost":     r.Lost,
		"space":    folderSpace(r),
		// Ruling F8: jobs waiting for the folder's next request.
		"waiting":         r.Git.Waiting,
		"waiting_rechain": r.Git.WaitingRechain,
		// S5: the lease (holder, liveness).
		"lease": leaseView(cfg, r),
	}
	if r.Kind == overlayKindName {
		// The snapshot (null: none yet), why the last attempt failed, and the
		// work the upper holds now.
		view["snapshot"], view["snapshot_error"], view["changes"] = r.Snapshot, r.SnapshotError, overlayChangesOf(r)
	}
	return view
}

func printFolder(cfg *Config, r *folderRecord, asJSON bool) error {
	if r.Git == nil {
		// A record of a kind with no git part (overlay): the text form prints the
		// zero values, as folderView does for its JSON form.
		r2 := *r
		r2.Git = &folderGit{}
		r = &r2
	}
	if r.Git == nil {
		r2 := *r
		r2.Git = &folderGit{}
		r = &r2
	}
	if asJSON {
		return json.NewEncoder(os.Stdout).Encode(folderView(cfg, r))
	}
	fmt.Fprintf(os.Stdout, "%s\t%s\t%s\tbase=%s\thead=%s\tconflicts=%d\t%s\n", r.ID, r.Project, r.Mount, r.Git.Base, r.Git.Head, len(r.Git.Conflicts), folderUnitState(cfg, r.ID))
	if r.Lost != nil {
		fmt.Fprintf(os.Stdout, "\tlost\t%s: %s (store: %s)\n", r.Lost.At, r.Lost.Reason, r.Lost.Store)
	}
	if x := r.Restored; x != nil && r.Kind == overlayKindName {
		fmt.Fprintf(os.Stdout, "\trestored\t%s onto %s: %s\n", x.At, x.Base, strings.Join(x.Kept, "; "))
		for _, l := range x.Lost {
			fmt.Fprintf(os.Stdout, "\tlost\t%s\n", l)
		}
	} else if x != nil {
		fmt.Fprintf(os.Stdout, "\trestored\t%s from shadow %s of %s onto %s\n", x.At, x.Shadow, x.ShadowTaken, x.Base)
		for _, l := range x.Lost {
			fmt.Fprintf(os.Stdout, "\tlost\t%s\n", l)
		}
	}
	if r.Kind == overlayKindName {
		if r.Snapshot == nil {
			fmt.Fprintf(os.Stdout, "\tsnapshot\tno snapshot yet\n")
		} else {
			note := ""
			if !r.Snapshot.MappedFlushed {
				note = " (stores into shared mappings may be missing)"
			}
			fmt.Fprintf(os.Stdout, "\tsnapshot\t%s%s\n", r.Snapshot.Taken, note)
		}
		if x := r.SnapshotError; x != nil {
			fmt.Fprintf(os.Stdout, "\tsnapshot failed\t%s: %s\n", x.At, x.Reason)
		}
	}
	for _, c := range r.Git.Conflicts {
		fmt.Fprintf(os.Stdout, "\tconflict\t%s\n", c)
	}
	if w := r.Git.Waiting; w != nil {
		fmt.Fprintf(os.Stdout, "\twaiting\tshadow since %s: %s\n", w.At, w.Reason)
	}
	if w := r.Git.WaitingRechain; w != nil {
		fmt.Fprintf(os.Stdout, "\twaiting\trechain onto %s since %s: %s\n", w.Base, w.At, w.Reason)
	}
	if l := r.Lease; l != nil {
		if why := leaseLive(l, mustLeaseIdle(cfg, r)); why != "" {
			fmt.Fprintf(os.Stdout, "\tlease\tfree: %s: %s\n", l.holder(), why)
		} else {
			fmt.Fprintf(os.Stdout, "\tleased\t%s (not reaped, not released)\n", l.holder())
		}
	}
	if r.Git.Cleaned != nil {
		fmt.Fprintf(os.Stdout, "\tcleaned\tfiles=%d\tbytes=%d\tbuild_dirs=%s\trechain=%s\n", r.Git.Cleaned.Files, r.Git.Cleaned.Bytes, strings.Join(r.BuildDirs, ":"), r.Git.Cleaned.Base)
	}
	return nil
}

func folderList(cfg *Config, uid int, only string, asJSON bool) error {
	files, err := filepath.Glob(filepath.Join(cfg.folderStateDir(), "*.json"))
	if err != nil {
		return err
	}
	slices.Sort(files)
	var all []map[string]any
	for _, file := range files {
		r, err := loadFolder(cfg, strings.TrimSuffix(filepath.Base(file), ".json"))
		if err != nil {
			return err
		}
		if folderAllowed(r, uid) != nil || only != "" && r.ID != only {
			continue
		}
		if asJSON {
			all = append(all, folderView(cfg, r))
		} else if err := printFolder(cfg, r, false); err != nil {
			return err
		}
	}
	if asJSON {
		return json.NewEncoder(os.Stdout).Encode(map[string]any{"folders": all})
	}
	return nil
}

// ---------------------------------------------------------------- units

// folderUnitCommand: `folder-mount` and `folder-job`, run by the service
// user's manager in the host's namespaces.
func folderUnitCommand(command string, args []string) error {
	flags := flag.NewFlagSet(command, flag.ContinueOnError)
	configPath := configFlag(flags)
	id := flags.String("id", "", "folder id")
	gitMount := flags.Bool("git", false, "folder-mount: the folder's repository, not its tree")
	if err := flags.Parse(args); err != nil {
		return usageError{err}
	}
	if !folderID.MatchString(*id) {
		return usageError{fmt.Errorf("%s: -id %q must match %s", command, *id, folderID)}
	}
	cfg, err := loadConfig(*configPath)
	if err != nil {
		return err
	}
	if command == "folder-job" {
		cancelFolderJobOnSignal(cfg, *id)
		// Before the record is read: a job that waited out another reads
		// the record that job left. Held until this process ends.
		lock, err := lockFolderJobWithin(cfg, *id, 0)
		if err != nil {
			return fmt.Errorf("folder-job: %w", err)
		}
		defer lock.Close()
	}
	r, err := loadFolder(cfg, *id)
	if err != nil {
		return err
	}
	fov, err := cfg.fuseBinary()
	if err != nil {
		return err
	}
	if command == "folder-mount" {
		if *gitMount {
			return folderGitMount(r, fov)
		}
		return folderMount(r, fov)
	}
	if r.Pending == nil {
		return fmt.Errorf("folder-job: folder %s has no pending operation", r.ID)
	}
	defer jobTrace(cfg, r.ID, r.Pending.Op)()
	jobGate(cfg, r.Pending.Op)
	switch r.Pending.Op {
	case "prepare":
		return folderPrepare(cfg, r, fov)
	case "rechain":
		p, err := loadProject(cfg, r.Project)
		if err != nil {
			return err
		}
		if r.Git != nil && r.Git.Repo != "" {
			if err := sanitizeFolderRepo(r.Git.Repo, r.Git.EmptyHooks); err != nil {
				return err
			}
		}
		return runRechainScript(r, fov, "rechain", filepath.Join(p.repo, "objects"), r.Lowers, r.Pending.NewLowers, r.Pending.Base)
	case "undelete":
		return folderUndelete(r)
	case "shadow":
		return folderShadowJob(r, fov)
	case "snapshot":
		return overlaySnapshotJob(r, fov, cfg.MinFreeBytes, os.Stdout)
	case "restore":
		if r.Kind == overlayKindName {
			return overlayRestoreJob(r, fov)
		}
		return folderRestoreJob(cfg, r, fov)
	case "settle":
		// A rollback: the private mounts and scratch of a killed job go.
		for _, m := range []string{"view", "mnt"} {
			_ = sessionCommand("fusermount3", "-u", "-z", filepath.Join(r.scratch(), m)).Run()
		}
		for _, dir := range []string{r.scratch(), r.planDir() + ".tmp", r.planDir()} {
			if err := os.RemoveAll(dir); err != nil {
				return err
			}
		}
		return nil
	case "remove":
		return folderRemove(r)
	}
	return fmt.Errorf("folder-job: unknown operation %q", r.Pending.Op)
}

// The bound of a cancelled folder job (cancelFolderJobOnSignal): its
// children get folderJobGrace to end on SIGTERM, then SIGKILL and
// folderJobKillWait to be gone; the job exits after at most their sum.
const (
	folderJobGrace       = 3 * time.Second
	folderJobKillWait    = 2 * time.Second
	folderJobCancelBound = folderJobGrace + folderJobKillWait
)

// cancelFolderJobOnSignal makes SIGTERM (its unit stopped: the daemon's
// request or round cancelled it, an operator's systemctl stop) and SIGINT
// (an operator's Ctrl-C on a foreground folder-job) end the folder job of
// folder ID within folderJobCancelBound. main's signal.NotifyContext catches
// both signals, and the job's path never read that context, so before this a
// stop of the unit waited out its TimeoutStopSec (90 s) for the SIGKILL
// (task #111).
//
// The job is not wound down: its main goroutine is left where the signal
// found it and the process exits, so the journal and the record are left
// exactly as a SIGKILL at that moment leaves them, and the next round's replay
// (folderRecover, the tick) finishes or undoes the operation as after a kill.
// Before the exit the job's children (the fork's mount daemons, git, the
// rechain and adopt scripts) are ended: SIGTERM, folderJobGrace, SIGKILL,
// folderJobKillWait. The job's process exits with 128+signal, which folderJob
// reports as a cancellation; the exit releases the job lock (a flock of this
// process only, O_CLOEXEC). A child still there after the SIGKILL (in
// uninterruptible sleep, e.g. on a hung FUSE mount) is named on stderr and
// left; it dies when its I/O returns, as after a SIGKILL of the whole unit,
// and its unit stays deactivating until then.
func cancelFolderJobOnSignal(cfg *Config, id string) {
	signals := make(chan os.Signal, 1)
	signal.Notify(signals, syscall.SIGTERM, syscall.SIGINT)
	go func() {
		sig := (<-signals).(syscall.Signal)
		left := endFolderJobChildren(cfg, id)
		if len(left) > 0 {
			fmt.Fprintf(os.Stderr, "folder-job %s: cancelled by %s; children still alive after SIGKILL (left to the kernel): %v\n", id, unix.SignalName(sig), left)
		} else {
			fmt.Fprintf(os.Stderr, "folder-job %s: cancelled by %s\n", id, unix.SignalName(sig))
		}
		os.Exit(128 + int(sig))
	}()
}

// endFolderJobChildren ends every other process of the job: SIGTERM, up to
// folderJobGrace for them to go, SIGKILL, up to folderJobKillWait. Each poll
// lists the processes again, so a child the job's main goroutine starts
// meanwhile is signalled too. Returns the pids still alive at the end.
func endFolderJobChildren(cfg *Config, id string) []int {
	sig := syscall.SIGTERM
	deadline := time.Now().Add(folderJobGrace)
	for {
		pids := folderJobChildren(cfg, id)
		if len(pids) == 0 {
			return nil
		}
		if time.Now().After(deadline) {
			if sig == syscall.SIGKILL {
				return pids
			}
			sig, deadline = syscall.SIGKILL, time.Now().Add(folderJobKillWait)
		}
		for _, pid := range pids {
			_ = syscall.Kill(pid, sig)
		}
		time.Sleep(50 * time.Millisecond)
	}
}

// folderJobChildren lists the job's other processes: in its own unit (the
// cgroup <service>-folder-job@<id>.<attempt>.service) every process of that
// cgroup, which includes the fork's daemons that detached from the job;
// elsewhere (a folder-job run by hand) this process's descendants by parent
// pid, so a foreground run never signals its terminal's session.
func folderJobChildren(cfg *Config, id string) []int {
	self := os.Getpid()
	if data, err := os.ReadFile("/proc/self/cgroup"); err == nil {
		path := strings.TrimSpace(strings.TrimPrefix(string(data), "0::"))
		unit := filepath.Base(path)
		if strings.HasPrefix(unit, cfg.serviceName()+"-folder-job@"+id+".") && strings.HasSuffix(unit, ".service") {
			procs, err := os.ReadFile(filepath.Join("/sys/fs/cgroup", path, "cgroup.procs"))
			if err == nil {
				var pids []int
				for _, f := range strings.Fields(string(procs)) {
					if pid, err := strconv.Atoi(f); err == nil && pid != self {
						pids = append(pids, pid)
					}
				}
				return pids
			}
		}
	}
	parent := map[int]int{}
	entries, _ := os.ReadDir("/proc")
	for _, e := range entries {
		pid, err := strconv.Atoi(e.Name())
		if err != nil {
			continue
		}
		stat, err := os.ReadFile("/proc/" + e.Name() + "/stat")
		if err != nil {
			continue
		}
		// pid (comm) state ppid ...: comm may hold spaces and parentheses.
		i := bytes.LastIndexByte(stat, ')')
		if i < 0 {
			continue
		}
		f := strings.Fields(string(stat[i+1:]))
		if len(f) < 2 || f[0] == "Z" {
			continue
		}
		if ppid, err := strconv.Atoi(f[1]); err == nil {
			parent[pid] = ppid
		}
	}
	var pids []int
	for pid := range parent {
		for p := parent[pid]; p > 1; p = parent[p] {
			if p == self {
				pids = append(pids, pid)
				break
			}
		}
	}
	return pids
}

// emptyDir removes everything below DIR. The fork at 0b11d53a8dab leaves
// every removed directory in the workdir as work/N and restarts N at each
// mount, so a mkdir after a remount fails with EEXIST (design D4); a workdir
// holds nothing between mounts.
func emptyDir(dir string) error {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return err
	}
	for _, e := range entries {
		if err := os.RemoveAll(filepath.Join(dir, e.Name())); err != nil {
			return err
		}
	}
	return nil
}

func folderMountOptions(r *folderRecord) string {
	return folderMountOptionsWith(r, folderClassifierOptions(r))
}

// folderMountOptionsWith is folderMountOptions with the kind's classifier
// options already resolved (the mount path asks the kind once).
func folderMountOptionsWith(r *folderRecord, classifier string) string {
	return strings.Join([]string{
		"lowerdir=" + strings.Join(r.Lowers, ":"), "upperdir=" + r.upper(), "workdir=" + r.work(),
		"allow_other", "squash_to_uid=" + strconv.Itoa(r.OwnerUID), "squash_to_gid=" + strconv.Itoa(r.OwnerGID),
		"lockfile=" + r.lock(), "trash=" + r.trash(), "trash_max=" + strconv.FormatUint(r.TrashMaxBytes, 10),
		"max_upper_bytes=" + strconv.FormatUint(r.MaxUpperBytes, 10),
	}, ",") + classifier + trashExclude(r.BuildDirs) + controlOption(r)
}

// folderClassifierOptions: the git directory and refs the fork's trash
// classifier uses (ruling F3): the folder's shadow repository, a service-owned
// directory no sandbox binds, and the folder's HEAD as of its last shadow
// (shadowHeadRef). The classifier never reads the root `.git` the client
// writes. Before the first shadow the ref is absent: every entry is precious.
func folderClassifierOptions(r *folderRecord) string {
	if r.Git == nil || r.Git.Repo == "" {
		// No repository: the classifier must not read the tree as git's, or an
		// entry below a `.git` the client planted in its upper looks tracked and
		// is evicted from the trash (ruling R4; the fork's matrix, pinned by
		// TestTrashClassifierClasses: without a git_dir every entry is in-git, a
		// nonexistent git_dir makes it precious). The path is inside the store,
		// which the service owns alone, so the client cannot create a repository
		// there to flip the classification back.
		return ",git_dir=" + filepath.Join(r.Store, "no-git") + ",git_refs=HEAD"
	}
	return ",git_dir=" + r.shadowRepo() + ",git_refs=" + shadowHeadRef + r.ID
}

// trashExclude: the fork's trash_exclude option for the build directories
// (C4: removals below them make no trash entry), "" without any.
func trashExclude(paths []string) string {
	if len(paths) == 0 {
		return ""
	}
	return ",trash_exclude=" + strings.Join(paths, ":")
}

// folderDirs creates (idempotently) the folder's parent, 0700 with an ACL
// for its owner alone (S4), and its mountpoint, below the folders directory
// the service's unit creates; a mount after /run was emptied recreates them.
func folderDirs(r *folderRecord) error {
	root := filepath.Dir(r.Parent)
	if _, err := os.Stat(root); err != nil {
		return fmt.Errorf("folder: the folders directory %s is missing (the service's unit creates it at start): %w", root, err)
	}
	if err := os.Mkdir(r.Parent, 0700); err != nil && !errors.Is(err, os.ErrExist) {
		return err
	}
	if out, err := sessionCommand("setfacl", "-m", fmt.Sprintf("u:%d:x", r.OwnerUID), r.Parent).CombinedOutput(); err != nil {
		return fmt.Errorf("folder: setfacl on %s: %w: %s", r.Parent, err, out)
	}
	if err := os.Mkdir(r.Mount, 0755); err != nil && !errors.Is(err, os.ErrExist) {
		return err
	}
	// A folder without a repository (the overlay kind) has one mount point,
	// the tree's: no repository parent and nothing of it to make.
	if r.Git == nil || r.Git.RepoParent == "" {
		return nil
	}
	// The repository's mount has a parent of its own, outside the tree's
	// parent: a sandbox binds it at dir(Repo), and nothing else of it.
	if err := os.Mkdir(r.Git.RepoParent, 0700); err != nil && !errors.Is(err, os.ErrExist) {
		return err
	}
	if out, err := sessionCommand("setfacl", "-m", fmt.Sprintf("u:%d:x", r.OwnerUID), r.Git.RepoParent).CombinedOutput(); err != nil {
		return fmt.Errorf("folder: setfacl on %s: %w: %s", r.Git.RepoParent, err, out)
	}
	if err := os.Mkdir(r.Git.RepoMount, 0755); err != nil && !errors.Is(err, os.ErrExist) {
		return err
	}
	return nil
}

func folderMount(r *folderRecord, fov string) error {
	if r.Pending != nil && r.Pending.Op != "shadow" && r.Pending.Op != "snapshot" {
		return fmt.Errorf("folder-mount: folder %s has an unfinished %s; not mounting", r.ID, r.Pending.Op)
	}
	if err := folderDirs(r); err != nil {
		return err
	}
	if err := emptyDir(r.work()); err != nil {
		return err
	}
	k, err := folderKindOf(r)
	if err != nil {
		return err
	}
	// The fork's trash classifier options come from the kind: for a git
	// folder, git runs on its shadow repository (whose alternates name the
	// canonical objects) with a clean environment of its own (no global or
	// system config, hooks, fsmonitor or lazy fetch). FOLDER_MOUNT_OPTIONS=
	// (test builds only) prints them and exits, so a test can see what every
	// kind puts on the fork's command line without a mount.
	if testHook("FOLDER_MOUNT_OPTIONS") != "" {
		fmt.Fprintln(os.Stderr, folderMountOptionsWith(r, k.ClassifierOptions(r)))
		return nil
	}
	return unix.Exec(fov, []string{fov, "-o", folderMountOptionsWith(r, k.ClassifierOptions(r)), r.Mount}, scrubEnv(os.Environ()))
}

// folderGitMount mounts the folder's repository for its owner: the fork
// with the repository as its upper over an empty lower, squashed to the
// owner, with everything git reads as configuration or as a pointer
// elsewhere protected, in the repository and in every submodule's
// (folderGitProtect: config, commondir, hooks, alternates, grafts,
// worktrees; they cannot be created, written, removed or renamed through
// the mount). The config and alternates are rewritten from the engine's
// template first (D2: alternates name /git-store, where the sandbox binds
// the canonical repository).
func folderGitMount(r *folderRecord, fov string) error {
	if r.Pending != nil && r.Pending.Op != "undelete" && r.Pending.Op != "shadow" {
		return fmt.Errorf("folder-mount: folder %s has an unfinished %s; not mounting", r.ID, r.Pending.Op)
	}
	if err := folderDirs(r); err != nil {
		return err
	}
	if err := sanitizeFolderRepo(r.Git.Repo, r.Git.EmptyHooks); err != nil {
		return err
	}
	if err := emptyDir(r.repoWork()); err != nil {
		return err
	}
	opts := strings.Join([]string{
		"lowerdir=" + r.repoLower(), "upperdir=" + r.Git.Repo, "workdir=" + r.repoWork(),
		"allow_other", "squash_to_uid=" + strconv.Itoa(r.OwnerUID), "squash_to_gid=" + strconv.Itoa(r.OwnerGID),
		"lockfile=" + r.repoLock(), "protect=" + strings.Join(folderGitProtect, ":"), "max_upper_bytes=" + strconv.FormatUint(r.MaxUpperBytes, 10),
	}, ",")
	return unix.Exec(fov, []string{fov, "-o", opts, r.Git.RepoMount}, os.Environ())
}

// folderPrepare creates the folder's directories (the parent with an ACL for
// the owner alone, S4) and, for a base off the published line, materializes
// the difference to it into the upper.
func folderPrepare(cfg *Config, r *folderRecord, fov string) error {
	k, err := folderKindOf(r)
	if err != nil {
		return err
	}
	return k.Prepare(cfg, r, fov)
}

// folderPrepareDirs makes the folder's store directories and its mount
// points: every kind's prepare starts here.
func folderPrepareDirs(cfg *Config, r *folderRecord) error {
	for _, dir := range []string{r.upper(), r.work(), r.trash()} {
		if err := os.Mkdir(dir, 0700); err != nil && !errors.Is(err, os.ErrExist) {
			return err
		}
		if err := os.Chmod(dir, 0700); err != nil {
			return err
		}
	}
	if err := folderDirs(r); err != nil {
		return err
	}
	return nil
}

// gitPrepare: the git kind's prepare - the repository on the base's
// generation commit, then the difference to the base materialized into the
// upper when the folder stands off the published line.
func gitPrepare(cfg *Config, r *folderRecord, fov string) error {
	if err := folderPrepareDirs(cfg, r); err != nil {
		return err
	}
	// The repository stands on the base's generation commit; a materialize
	// below moves HEAD and the index to the base.
	if err := buildFolderRepo(r, r.Git.GenCommit); err != nil {
		return err
	}
	if r.Git.GenCommit == r.Pending.Base {
		return json.NewEncoder(os.Stdout).Encode(map[string]any{"mode": "prepare", "written": []string{}})
	}
	p, err := loadProject(cfg, r.Project)
	if err != nil {
		return err
	}
	if err := runRechainScript(r, fov, "materialize", filepath.Join(p.repo, "objects"), r.Lowers, r.Lowers, r.Pending.Base); err != nil {
		return err
	}
	return os.RemoveAll(r.planDir())
}

func runRechainScript(r *folderRecord, fov, mode, store string, oldLowers, newLowers []string, base string) error {
	if mode == "restore" {
		return runRestoreGo(r, fov, r.Pending.OldBase, os.Stdout)
	}
	if mode == "shadow" {
		// No caller reaches this arm (folderShadowJob runs the shadow with its
		// own two values); it passes the same pair so a future caller cannot
		// reintroduce the one-value defect: the caller's BASE is the folder's
		// base, and the published tip is read here as takeFolderShadow reads it.
		published, err := gitOutput(r.Git.Canonical, "rev-parse", "--verify", "-q", publishedRef+"^{commit}")
		if err != nil {
			published = ""
		}
		return runShadowGo(r, fov, store, base, published, os.Stdout)
	}
	return runRechainGo(r, fov, mode, store, oldLowers, newLowers, base, os.Stdout)
}

// keepPlanObjects copies the objects of the job's plan into the folder's
// shadow repository (under its objects lock, as keepClientPack).
func keepPlanObjects(r *folderRecord) error {
	src := filepath.Join(r.planDir(), "objects")
	if !fileExists(src) {
		return nil
	}
	if err := ensureShadowRepo(r); err != nil {
		return err
	}
	lock, err := lockShadowObjects(r.shadowRepo())
	if err != nil {
		return err
	}
	defer lock.Close()
	return copyObjects(src, filepath.Join(r.shadowRepo(), "objects"))
}

// killOnceClaim: killPoint's once-only rule (KILL_ONCE) for a point another
// process acts on: true when this caller may pass the point on.
func killOnceClaim(point string) bool {
	dir := testHook("KILL_ONCE")
	if dir == "" {
		return true
	}
	f, err := os.OpenFile(filepath.Join(dir, point+".killed"), os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
	if err != nil {
		return false
	}
	f.Close()
	return true
}

func folderRemove(r *folderRecord) error {
	// A mount left behind (a daemon killed without its unit) is detached first.
	_ = sessionCommand("fusermount3", "-u", "-z", r.Mount).Run()
	_ = sessionCommand("fusermount3", "-u", "-z", filepath.Join(r.scratch(), "view")).Run()
	_ = sessionCommand("fusermount3", "-u", "-z", filepath.Join(r.scratch(), "mnt")).Run()
	_ = sessionCommand("fusermount3", "-u", "-z", filepath.Join(r.scratch()+"-shadow", "view")).Run()
	// folderGitState's view (folder_shadow.go: <store>/scratch-gitstate), left by a killed shadow job.
	_ = sessionCommand("fusermount3", "-u", "-z", filepath.Join(r.scratch()+"-gitstate", "view")).Run()
	if r.Git != nil && r.Git.RepoMount != "" {
		_ = sessionCommand("fusermount3", "-u", "-z", r.Git.RepoMount).Run()
	}
	// The upper has the client's modes: a directory of mode 000 included.
	if err := removeTree(r.Store); err != nil {
		return fmt.Errorf("folder-job: remove %s: %w", r.Store, err)
	}
	killPoint("folder-remove-job-store")
	if r.Git != nil && r.Git.Repo != "" {
		for _, dir := range []string{r.Git.Repo + ".tmp", r.Git.Repo, r.repoWork()} {
			if err := os.RemoveAll(dir); err != nil {
				return fmt.Errorf("folder-job: remove %s: %w", dir, err)
			}
		}
	}
	// The agent channel's socket (the daemon closes its listener at its next sync).
	if err := os.Remove(agentSocketPath(r)); err != nil && !errors.Is(err, os.ErrNotExist) {
		return fmt.Errorf("folder-job: remove %s: %w", agentSocketPath(r), err)
	}
	// The mount points; an overlay folder has the tree's only.
	mounts := []string{r.Mount, r.Parent}
	if r.Git != nil {
		mounts = append(mounts, r.Git.RepoMount, r.Git.RepoParent)
	}
	for _, dir := range mounts {
		if dir == "" {
			continue
		}
		if err := os.Remove(dir); err != nil && !errors.Is(err, os.ErrNotExist) {
			return fmt.Errorf("folder-job: remove %s: %w", dir, err)
		}
	}
	return nil
}

package engine

// Workspace containers over named git bases of the service: the container's
// record, the cache registry, `ps` and `down`. The record files and the `ps` rows are the ones the Python
// client wrote and printed before S5 removed it: cmd/workspace/testdata records
// its records, its `ps` rows, its folder id recipe and its registry document,
// and the tests compare this code against them.

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strings"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// workspaceName: container and cache names (a unit name part).
var workspaceName = regexp.MustCompile(`^[a-z0-9][a-z0-9-]{0,47}$`)

const workspaceUnitPrefix = "overlayfs-workspace-"

// workspaceAttachment is one base of the container: the folder (the service's
// folder, folder.go) of a git (`gits:`) or an overlay (`overlays:`) is bound at
// TARGET. Kind says which; empty in a record of a release before overhead
// attachments existed, and then git - every attachment was one.
type workspaceAttachment struct {
	Kind   string `json:"kind,omitempty"`
	Git    string `json:"git"`
	Target string `json:"target"`
	Folder string `json:"folder"`
}

// workspaceAttachmentKinds: the two kinds a container attaches, and the YAML
// key each is named by.
const (
	attachmentGit     = "git"
	attachmentOverlay = "overlay"
)

// BaseName is the name of the base the attachment attaches: the project record's
// name, which both kinds use (the field is called Git for the records written
// before the overlay kind existed).
func (a workspaceAttachment) BaseName() string { return a.Git }

// attachmentKind is the attachment's kind ("git" when the record predates kinds).
func (a workspaceAttachment) kind() string {
	if a.Kind == "" {
		return attachmentGit
	}
	return a.Kind
}

// workspaceCache is one named cache socket, bound at TARGET.
type workspaceCache struct {
	Cache  string `json:"cache"`
	Target string `json:"target"`
	Socket string `json:"socket"`
}

// workspaceRecord is <state>/<name>.json with exactly the keys
// the Python client wrote: a record that still carries the dropped `file`
// and `folders` keys is read (the decoder ignores unknown keys), and a missing
// key reads as its zero (SPEC §5: old records stay readable, never migrated).
type workspaceRecord struct {
	Name        string                `json:"name"`
	UID         int                   `json:"uid"`
	Unit        string                `json:"unit"`
	Native      json.RawMessage       `json:"native,omitempty"`
	Attachments []workspaceAttachment `json:"attachments"`
	Caches      []workspaceCache      `json:"caches"`
	// ControlSocket: the service socket this container's up reached; the bridge it starts asks the
	// service through it. Empty in a record of an earlier release: the default then.
	ControlSocket string `json:"control_socket,omitempty"`
}

// workspaceCacheRecord is <state>/../caches/<name>.json: what `cache create`
// records, the resolved socket and its inode.
type workspaceCacheRecord struct {
	Name   string    `json:"name"`
	Socket string    `json:"socket"`
	Inode  [2]uint64 `json:"inode"`
}

// workspaceStateHome: $XDG_STATE_HOME, else ~/.local/state.
func workspaceStateHome() (string, error) {
	if base := os.Getenv("XDG_STATE_HOME"); base != "" {
		return base, nil
	}
	home, err := os.UserHomeDir()
	if err != nil {
		return "", fmt.Errorf("workspace: the state directory: %w", err)
	}
	return filepath.Join(home, ".local", "state"), nil
}

// workspaceStateDir is the container records' directory (0700), made if absent.
func workspaceStateDir() (string, error) {
	base, err := workspaceStateHome()
	if err != nil {
		return "", err
	}
	d := filepath.Join(base, "overlayfs-pipeline", "workspaces")
	return d, os.MkdirAll(d, 0700)
}

func workspaceRecordPath(name string) (string, error) {
	dir, err := workspaceStateDir()
	if err != nil {
		return "", err
	}
	return filepath.Join(dir, name+".json"), nil
}

func workspaceCachePath(name string) (string, error) {
	base, err := workspaceStateHome()
	if err != nil {
		return "", err
	}
	d := filepath.Join(base, "overlayfs-pipeline", "caches")
	if err := os.MkdirAll(d, 0700); err != nil {
		return "", err
	}
	return filepath.Join(d, name+".json"), nil
}

func workspaceUnit(name string) string { return workspaceUnitPrefix + name + ".service" }

// loadWorkspaceRecord reads NAME's record; nil when there is none.
func loadWorkspaceRecord(name string) (*workspaceRecord, error) {
	path, err := workspaceRecordPath(name)
	if err != nil {
		return nil, err
	}
	data, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	var r workspaceRecord
	if err := json.Unmarshal(data, &r); err != nil {
		return nil, fmt.Errorf("workspace: container %s: parse its record %s: %w", name, path, err)
	}
	return &r, nil
}

// saveWorkspaceRecord writes the record as the Python client did: one space
// of indent and a final newline (json.dump(indent=1)), synced and renamed into
// place (writeAtomic, ops.go).
func saveWorkspaceRecord(r *workspaceRecord) error {
	path, err := workspaceRecordPath(r.Name)
	if err != nil {
		return err
	}
	// The record's own directory is not one the service's sweepAtomicTemps
	// covers, so a killed save's temporary is reclaimed here, before the
	// next write of any record.
	workspaceSweepTemps(filepath.Dir(path))
	var buf bytes.Buffer
	enc := json.NewEncoder(&buf)
	enc.SetIndent("", " ")
	enc.SetEscapeHTML(false)
	if err := enc.Encode(r); err != nil {
		return err
	}
	return writeAtomic(path, buf.Bytes())
}

// workspaceSweepTemps removes in DIR what a kill of saveWorkspaceRecord
// between os.CreateTemp and its rename leaves: ".<name>.json-<digits>", as
// writeAtomic (ops.go) names its temporary. Only a temporary older than
// atomicTempAge goes, though a save is short: W3's bridge process saves no
// record, but the age keeps the sweep away from any save that runs at the
// same time (a `workspace up` of another name does not hold this one's lock).
func workspaceSweepTemps(dir string) {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return
	}
	for _, e := range entries {
		n := e.Name()
		if !e.Type().IsRegular() || !strings.HasPrefix(n, ".") || strings.HasSuffix(n, ".lock") || !atomicTempName(n) {
			continue
		}
		// "." + NAME + ".json" + "-" + <digits>: the temporary of a record.
		if i := strings.LastIndexByte(n, '-'); !strings.HasSuffix(n[:i], ".json") {
			continue
		}
		if info, err := e.Info(); err != nil || time.Since(info.ModTime()) < atomicTempAge {
			continue
		}
		_ = os.Remove(filepath.Join(dir, n))
	}
}

// workspaceLock is the container's record lock (flock on NAME.lock): an up and
// a down of one name never interleave.
type workspaceLock struct{ file *os.File }

func lockWorkspace(name string) (*workspaceLock, error) {
	dir, err := workspaceStateDir()
	if err != nil {
		return nil, err
	}
	f, err := os.OpenFile(filepath.Join(dir, name+".lock"), os.O_RDWR|os.O_CREATE|syscall.O_CLOEXEC, 0600)
	if err != nil {
		return nil, err
	}
	if err := unix.Flock(int(f.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
		f.Close()
		return nil, fmt.Errorf("workspace: container %s: another workspace up/down holds its lock", name)
	}
	return &workspaceLock{file: f}, nil
}

func (l *workspaceLock) Close() error { return l.file.Close() }

// workspaceFolderID is the folder of container NAME's git base GIT: the exact
// bytes of the Python client's folder_id (folder-id.golden pins one), because
// the id names a folder the next up must reattach.
func workspaceFolderID(uid int, name, git string) string {
	sum := sha256.Sum256([]byte(fmt.Sprintf("%d\x00%s\x00%s", uid, name, git)))
	return "w" + hex.EncodeToString(sum[:])[:20]
}

// workspaceControlSockets: the configured storage control socket and the
// default (defaultControl, daemon.go); a cache must never be either.
func workspaceControlSockets() []string {
	var out []string
	for _, p := range []string{os.Getenv(controlEnv), defaultControl} {
		if p != "" {
			out = append(out, p)
		}
	}
	return out
}

// workspaceStatSocket stats SOCK as a Unix socket and refuses a control socket
// (by resolved path, or by device and inode: a symlink, bind mount or hard
// link is another path to the same socket).
func workspaceStatSocket(sock, where string) (unix.Stat_t, error) {
	var st unix.Stat_t
	if err := unix.Stat(sock, &st); err != nil {
		return st, fmt.Errorf("workspace: %s: socket %s is unavailable: %w", where, sock, err)
	}
	if st.Mode&unix.S_IFMT != unix.S_IFSOCK {
		return st, fmt.Errorf("workspace: %s: %s is not a Unix socket", where, sock)
	}
	real, err := filepath.EvalSymlinks(sock)
	if err != nil {
		real, _ = filepath.Abs(sock)
	}
	for _, control := range workspaceControlSockets() {
		same := false
		if resolved, err := filepath.EvalSymlinks(control); err == nil && resolved == real {
			same = true
		}
		if !same {
			var c unix.Stat_t
			same = unix.Stat(control, &c) == nil && c.Dev == st.Dev && c.Ino == st.Ino
		}
		if same {
			return st, fmt.Errorf("workspace: %s: %s is the storage service's control socket %s; a cache must be a separate service's socket", where, sock, control)
		}
	}
	return st, nil
}

// workspaceCacheSocket is the socket recorded for cache NAME: it must still be
// the inode `cache create` recorded, at a path that resolves to itself, and no
// control socket.
func workspaceCacheSocket(name, where string) (string, error) {
	path, err := workspaceCachePath(name)
	if err != nil {
		return "", err
	}
	data, err := os.ReadFile(path)
	if errors.Is(err, os.ErrNotExist) {
		return "", fmt.Errorf("workspace: %s: cache %s does not exist (workspace cache create)", where, name)
	}
	if err != nil {
		return "", err
	}
	var rec workspaceCacheRecord
	if err := json.Unmarshal(data, &rec); err != nil {
		return "", fmt.Errorf("workspace: %s: cache %s: parse %s: %w", where, name, path, err)
	}
	st, err := workspaceStatSocket(rec.Socket, where+": cache "+name)
	if err != nil {
		return "", err
	}
	resolved, rerr := filepath.EvalSymlinks(rec.Socket)
	if rerr != nil {
		resolved = rec.Socket
	}
	if resolved != rec.Socket || st.Dev != rec.Inode[0] || st.Ino != rec.Inode[1] {
		return "", fmt.Errorf("workspace: %s: cache %s: %s is no longer the socket recorded by cache create; create the cache again", where, name, rec.Socket)
	}
	return rec.Socket, nil
}

// workspaceCacheCreate records SOCK under NAME, O_EXCL 0600.
func workspaceCacheCreate(name, sock string) error {
	if !workspaceName.MatchString(name) {
		return fmt.Errorf("workspace: cache name %q must match %s", name, workspaceName)
	}
	path, err := workspaceCachePath(name)
	if err != nil {
		return err
	}
	st, err := workspaceStatSocket(sock, "cache create")
	if err != nil {
		return err
	}
	resolved, err := filepath.EvalSymlinks(sock)
	if err != nil {
		return err
	}
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL|syscall.O_CLOEXEC, 0600)
	if errors.Is(err, os.ErrExist) {
		return fmt.Errorf("workspace: cache %s already exists (%s)", name, path)
	}
	if err != nil {
		return err
	}
	data, err := json.Marshal(workspaceCacheRecord{Name: name, Socket: resolved, Inode: [2]uint64{st.Dev, st.Ino}})
	if err == nil {
		_, err = f.Write(append(data, '\n'))
	}
	if err := errors.Join(err, f.Close()); err != nil {
		return err
	}
	fmt.Fprintf(os.Stdout, "cache %s -> %s\n", name, resolved)
	return nil
}

// workspaceCacheRm forgets NAME; the service and its socket are the
// operator's, and a container naming the cache fails its next up until it is
// created again.
func workspaceCacheRm(name string) error {
	path, err := workspaceCachePath(name)
	if err != nil {
		return err
	}
	if err := os.Remove(path); err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return fmt.Errorf("workspace: cache %s does not exist", name)
		}
		return err
	}
	fmt.Fprintf(os.Stdout, "cache %s removed\n", name)
	return nil
}

// workspacePs prints the header and one row per record, as the Python client
// does: the unit's ActiveState when systemd has the unit loaded, else down;
// the caches column is "-" when the container names none.
func workspacePs(ctx context.Context) error {
	dir, err := workspaceStateDir()
	if err != nil {
		return err
	}
	entries, err := os.ReadDir(dir)
	if err != nil {
		return err
	}
	var names []string
	for _, e := range entries {
		if strings.HasSuffix(e.Name(), ".json") {
			names = append(names, strings.TrimSuffix(e.Name(), ".json"))
		}
	}
	slices.Sort(names)
	var out strings.Builder
	out.WriteString("NAME\tSTATE\tGITS\tCACHES\n")
	for _, name := range names {
		rec, err := loadWorkspaceRecord(name)
		if err != nil {
			return err
		}
		st, err := workspaceUnitShow(ctx, rec.Unit)
		if err != nil {
			return err
		}
		state := "down"
		if st["LoadState"] == "loaded" {
			state = st["ActiveState"]
		}
		var gits, caches []string
		for _, a := range rec.Attachments {
			gits = append(gits, a.BaseName()+":"+a.Target+"="+a.Folder)
		}
		for _, c := range rec.Caches {
			caches = append(caches, c.Cache+":"+c.Target)
		}
		if len(caches) == 0 {
			caches = []string{"-"}
		}
		out.WriteString(rec.Name + "\t" + state + "\t" + strings.Join(gits, ",") + "\t" + strings.Join(caches, ",") + "\n")
	}
	_, err = io.WriteString(os.Stdout, out.String())
	return err
}

// workspaceDown stops NAME's unit and returns once it has exited, then drops
// the leases still held on its folders; the uppers are kept.
func workspaceDown(ctx context.Context, name string) error {
	lock, err := lockWorkspace(name)
	if err != nil {
		return err
	}
	defer lock.Close()
	rec, err := loadWorkspaceRecord(name)
	if err != nil {
		return err
	}
	if rec == nil {
		return fmt.Errorf("workspace: container %s does not exist", name)
	}
	st, err := workspaceStopUnit(ctx, rec.Unit)
	if err != nil {
		return err
	}
	// A unit that failed stays failed: reset it so the next up starts clean.
	_, _, _ = systemdVerb(ctx, "reset-failed", rec.Unit)
	folders, err := workspaceFolders(ctx)
	if err != nil {
		return err
	}
	for _, a := range rec.Attachments {
		if f := folders[a.Folder]; f != nil && f.Lease != nil {
			workspaceUnleaseFree(ctx, a.Folder)
		}
	}
	state := st["ActiveState"]
	if state == "" {
		state = "gone"
	}
	var uppers []string
	for _, a := range rec.Attachments {
		uppers = append(uppers, a.Folder)
	}
	fmt.Fprintf(os.Stdout, "container %s is down (unit %s %s); uppers kept: %s\n", name, rec.Unit, state, strings.Join(uppers, " "))
	return nil
}

// workspaceFolderLease is the `lease` field of a folder view (leaseView,
// folder_lease.go, prints the holder's pid and whether it is live).
type workspaceFolderLease struct {
	PID  int  `json:"pid"`
	Live bool `json:"live"`
}

// workspaceFolderView is what this code reads of a `folder ls --json` entry.
type workspaceFolderView struct {
	ID      string                `json:"id"`
	Project string                `json:"project"`
	Mount   string                `json:"mount"`
	Lease   *workspaceFolderLease `json:"lease"`
	// Shadow is the folder's last shadow (folderShadow, folder_shadow.go): the
	// service's own record of whether the upper holds work. `rm` refuses to
	// delete a folder this does not prove clean.
	Shadow *workspaceFolderShadow `json:"shadow"`
	// Changes is an overlay folder's work, read from its upper at this request;
	// nil for a git folder.
	Changes *overlayChanges `json:"changes"`
}

// workspaceFolderShadow is what `rm` reads of the shadow: whether the index
// and working tree equal HEAD (untracked files included), and the git and
// ignored files that count as work beyond them.
type workspaceFolderShadow struct {
	Clean       bool     `json:"clean"`
	GitWork     []string `json:"git_work,omitempty"`
	IgnoredWork []string `json:"ignored_work,omitempty"`
}

// workspaceService runs `folder ARGS` through the daemon (call, daemon.go) and
// decodes its one JSON object.
func workspaceService(ctx context.Context, args ...string) (json.RawMessage, error) {
	argv := append([]string{"-op"}, args...)
	argv = append([]string{"folder"}, argv...)
	out, code, err := workspaceCall(ctx, argv)
	if err != nil {
		return nil, fmt.Errorf("workspace: `folder %s`: %w", strings.Join(args, " "), err)
	}
	if code != 0 {
		return nil, fmt.Errorf("workspace: `folder %s` failed (exit %d): %s", strings.Join(args, " "), code, strings.TrimSpace(out))
	}
	if !json.Valid([]byte(out)) {
		return nil, fmt.Errorf("workspace: `folder %s` printed no JSON: %q", strings.Join(args, " "), out)
	}
	return json.RawMessage(out), nil
}

// workspaceFolders: the folders the caller sees, by id.
func workspaceFolders(ctx context.Context) (map[string]*workspaceFolderView, error) {
	raw, err := workspaceService(ctx, "ls", "-json")
	if err != nil {
		return nil, err
	}
	var list struct {
		Folders []*workspaceFolderView `json:"folders"`
	}
	if err := json.Unmarshal(raw, &list); err != nil {
		return nil, err
	}
	byID := map[string]*workspaceFolderView{}
	for _, f := range list.Folders {
		byID[f.ID] = f
	}
	return byID, nil
}

// workspaceUnleaseFree drops a lease whose holder has gone (the service
// refuses to drop a live lease of another pid); a refusal is ignored.
func workspaceUnleaseFree(ctx context.Context, folder string) {
	_, _, _ = workspaceCall(ctx, []string{"folder", "-op", "unlease", "-id", folder, "-pid", fmt.Sprint(os.Getpid())})
}

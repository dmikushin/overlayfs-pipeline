package engine

// `folder adopt-worktree`: the client half of the migration of an old-mode
// worktree (a FUSE mount the client made over the service's worktree layer
// chain, the retired worktree client) into an agent folder (design/one-folder.md A6, C5, D1,
// ruling F6). The service half is folder_adopt.go (`folder adopt`); this file
// packages the two tars it takes and retires the old worktree once the
// service reports the folder adopted. It replaces the retired worktree client's
// Client.adopt / adopt_locked / adopt_git_state / adopt_upper_tar /
// settle_adopt / adopt_finish and keeps their on-disk contract, so either
// client settles what the other left:
//
//	<uppers>/.NAME.lock           the per-worktree lock (flock, inode-checked)
//	<uppers>/NAME.adopting.json   the journal {name, folder, worktree, pid, time}
//	<uppers>/.adopt-NAME/         the work directory (state.tar, upper.tar)
//	<uppers>/.adopted/NAME        the parked upper directory (never deleted here)
//	<uppers>/.adopted/NAME.json   the marker {name, folder, parked, time}
//
// One deliberate difference: the retired worktree client detached the old mount BEFORE it
// wrote the upper tar, so an interrupted adopt had to mount the old worktree
// again (Client.recover: the fork's options, the service's trash and upper
// caps, its lock file -- the worktree mode's surface). Here the old mount
// stays until the service has adopted the folder; consistency is checked
// instead: the upper's fingerprint before the git state is read must equal
// the fingerprint after the upper tar is written (a write in between refuses
// the adopt, nothing adopted), and the fingerprint after the detach is
// compared again (a write between the tar and the detach is kept in the parked
// upper and named in the marker as changed_after_send). So a rollback is only
// "drop the journal and the work directory": the old worktree was never
// touched. Every refusal that needs a user to act happens before the journal.

import (
	"archive/tar"
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// adoptWorktree is one old-mode worktree as its client recorded it.
type adoptWorktree struct {
	project, name, path, uppers, repo string
	meta                              map[string]any
}

func (w *adoptWorktree) upperDir() string    { return filepath.Join(w.uppers, w.name) }
func (w *adoptWorktree) upper() string       { return filepath.Join(w.upperDir(), "upper") }
func (w *adoptWorktree) journal() string     { return filepath.Join(w.uppers, w.name+".adopting.json") }
func (w *adoptWorktree) workDir() string     { return filepath.Join(w.uppers, ".adopt-"+w.name) }
func (w *adoptWorktree) adoptedRoot() string { return filepath.Join(w.uppers, ".adopted") }
func (w *adoptWorktree) marker() string      { return filepath.Join(w.adoptedRoot(), w.name+".json") }
func (w *adoptWorktree) base() string        { s, _ := w.meta["base"].(string); return s }

var worktreeNameRule = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$`)

// adoptWorktreeCommand: `folder adopt-worktree [--project P] [--folder ID]
// [--branch REF]... [--settle] PATH`. PATH is the old worktree's mount point.
// --settle only ends an adopt an earlier run left (rolled back or finished),
// as the retired worktree client's settle pass did; it starts none.
func adoptWorktreeCommand(ctx context.Context, args []string) error {
	flags := flag.NewFlagSet("folder adopt-worktree", flag.ContinueOnError)
	project := flags.String("project", os.Getenv("OVERLAYFS_PIPELINE_PROJECT"), "project (default $OVERLAYFS_PIPELINE_PROJECT)")
	fid := flags.String("folder", "", "folder id (default: from the worktree's name)")
	settle := flags.Bool("settle", false, "only end an interrupted adopt of PATH; start none")
	var branches []string
	flags.Func("branch", "a branch of the repository to carry into the folder (repeatable)", func(v string) error {
		branches = append(branches, v)
		return nil
	})
	if err := flags.Parse(args); err != nil {
		return usageError{err}
	}
	if *project == "" || flags.NArg() != 1 {
		return usageError{errors.New("folder adopt-worktree [--project P] [--folder ID] [--branch REF]... [--settle] WORKTREE-PATH")}
	}
	w, err := findAdoptWorktree(*project, flags.Arg(0))
	if err != nil {
		return err
	}
	lock, err := lockWorktreeName(w, 60*time.Second)
	if err != nil {
		return err
	}
	defer lock.Close()
	sweepAdoptTemps(w)
	out := map[string]any{"name": w.name, "worktree": w.path}
	if j, err := readAdoptJournal(w); err != nil {
		return err
	} else if j != nil {
		res, err := settleWorktreeAdopt(ctx, w, j)
		if err != nil {
			return err
		}
		out["settled"] = res
		if strings.HasPrefix(res, "pending") {
			if *settle {
				return json.NewEncoder(os.Stdout).Encode(out)
			}
			return refusal{fmt.Errorf("folder adopt-worktree: the adopt of %s into folder %s is still pending at the service (%s); run again after its recovery pass", w.name, j.Folder, res)}
		}
	}
	if *settle {
		return json.NewEncoder(os.Stdout).Encode(out)
	}
	if mark, err := readAdoptMarker(w); err != nil {
		return err
	} else if mark != nil {
		return refusal{fmt.Errorf("folder adopt-worktree: worktree %s was adopted into folder %s at %s (its upper is parked at %s); it is not adopted again", w.name, mark.Folder, mark.Time, mark.Parked)}
	}
	id := *fid
	if id == "" {
		if id, err = adoptFolderID(w.name); err != nil {
			return err
		}
	}
	if !folderID.MatchString(id) {
		return usageError{fmt.Errorf("folder id %q must match %s", id, folderID)}
	}
	res, err := adoptWorktreeLocked(ctx, w, id, branches)
	if err != nil {
		return err
	}
	return json.NewEncoder(os.Stdout).Encode(res)
}

// sweepAdoptTemps removes the temporaries a killed writeAtomic of the
// journal or the marker left (writeAtomic names them .<file>-<random>
// beside the file); the name's lock is held, so none is being written.
func sweepAdoptTemps(w *adoptWorktree) {
	for _, pattern := range []string{filepath.Join(w.uppers, "."+w.name+".adopting.json-*"), filepath.Join(w.adoptedRoot(), "."+w.name+".json-*")} {
		left, _ := filepath.Glob(pattern)
		for _, p := range left {
			os.Remove(p)
		}
	}
}

// findAdoptWorktree resolves PATH to the worktree its client recorded: the
// uppers are <dir of PATH>/.overlayfs-pipeline-wt-<uid>/<project> (the retired worktree client
// Client.uppers: the worktree root is the directory of every worktree path) or
// $OVERLAYFS_PIPELINE_WT_UPPERS; the name is the upper whose meta.json records
// PATH as its worktree.
func findAdoptWorktree(project, path string) (*adoptWorktree, error) {
	abs, err := filepath.Abs(path)
	if err != nil {
		return nil, err
	}
	abs = filepath.Clean(abs)
	uppers := os.Getenv("OVERLAYFS_PIPELINE_WT_UPPERS")
	if uppers == "" {
		uppers = filepath.Join(filepath.Dir(abs), fmt.Sprintf(".overlayfs-pipeline-wt-%d", os.Getuid()), project)
	}
	st, err := os.Lstat(uppers)
	if err != nil {
		return nil, usageError{fmt.Errorf("folder adopt-worktree: %s is no old-mode worktree of project %s: its uppers %s: %w", abs, project, uppers, err)}
	}
	if !st.IsDir() || st.Mode().Perm()&0o077 != 0 || int(st.Sys().(*syscall.Stat_t).Uid) != os.Getuid() {
		return nil, usageError{fmt.Errorf("folder adopt-worktree: %s must be a 0700 directory of uid %d (it is %v, uid %d)", uppers, os.Getuid(), st.Mode(), st.Sys().(*syscall.Stat_t).Uid)}
	}
	entries, err := os.ReadDir(uppers)
	if err != nil {
		return nil, err
	}
	w := &adoptWorktree{project: project, path: abs, uppers: uppers}
	for _, e := range entries {
		if !e.IsDir() || !worktreeNameRule.MatchString(e.Name()) {
			continue
		}
		var meta map[string]any
		if ok, _ := readJSONFile(filepath.Join(uppers, e.Name(), "meta.json"), &meta); ok && meta["name"] == e.Name() && meta["worktree"] == abs {
			w.name, w.meta = e.Name(), meta
			break
		}
	}
	if w.name == "" {
		// Killed after its upper was parked: the journal names the worktree,
		// the parked upper keeps its meta.json.
		journals, _ := filepath.Glob(filepath.Join(uppers, "*.adopting.json"))
		for _, p := range journals {
			var j adoptJournal
			if ok, _ := readJSONFile(p, &j); ok && j.Worktree == abs && worktreeNameRule.MatchString(j.Name) {
				w.name = j.Name
				var mk adoptMarker
				if ok, _ := readJSONFile(w.marker(), &mk); ok {
					readJSONFile(filepath.Join(mk.Parked, "meta.json"), &w.meta)
				}
				break
			}
		}
	}
	if w.name != "" {
		w.repo, _ = w.meta["repo"].(string)
		if w.repo == "" {
			// The predecessor tool (wt) recorded no repository in meta.json;
			// the worktree's own .git pointer, kept in its upper, names it.
			upper := w.upperDir()
			var mk adoptMarker
			if ok, _ := readJSONFile(w.marker(), &mk); ok && mk.Parked != "" {
				upper = mk.Parked
			}
			if w.repo, err = repoOfGitPointer(filepath.Join(upper, "upper", ".git")); err != nil {
				return nil, fmt.Errorf("folder adopt-worktree: no meta.json of worktree %s records its repository, and its .git pointer names none: %w", w.name, err)
			}
		}
		return w, nil
	}
	// A worktree adopted already has no meta.json any more: its marker names it.
	markers, _ := filepath.Glob(filepath.Join(uppers, ".adopted", "*.json"))
	for _, m := range markers {
		var mk adoptMarker
		if ok, _ := readJSONFile(m, &mk); ok && (mk.Worktree == abs || mk.Worktree == "" && filepath.Base(m) == mk.Name+".json" && worktreePathFromParked(mk.Parked) == abs) {
			return nil, refusal{fmt.Errorf("folder adopt-worktree: worktree %s was adopted into folder %s at %s (its upper is parked at %s); it is not adopted again", mk.Name, mk.Folder, mk.Time, mk.Parked)}
		}
	}
	return nil, usageError{fmt.Errorf("folder adopt-worktree: no upper in %s records the worktree %s", uppers, abs)}
}

// repoOfGitPointer: the repository a worktree's .git file ("gitdir: DIR")
// belongs to. git keeps a linked worktree's admin directory at
// <common>/worktrees/<id>, so the common directory is read from the path
// itself: after an interrupted adopt the admin directory is already gone
// (finishWorktreeAdopt removed it) while the repository is not. The
// repository is the common directory's work tree (<repo>/.git), or the
// common directory itself when it is bare.
func repoOfGitPointer(pointer string) (string, error) {
	data, err := os.ReadFile(pointer)
	if err != nil {
		return "", err
	}
	gitdir, ok := strings.CutPrefix(strings.TrimSpace(string(data)), "gitdir: ")
	if !ok || !filepath.IsAbs(gitdir) {
		return "", fmt.Errorf("%s is not a \"gitdir: ABSOLUTE-PATH\" file", pointer)
	}
	gitdir = filepath.Clean(gitdir)
	if filepath.Base(filepath.Dir(gitdir)) != "worktrees" {
		return "", fmt.Errorf("%s names %s, not a linked worktree's <common>/worktrees/<id>", pointer, gitdir)
	}
	common := filepath.Dir(filepath.Dir(gitdir))
	if st, err := os.Stat(common); err != nil || !st.IsDir() {
		return "", fmt.Errorf("%s names the repository %s, which is not there: %v", pointer, common, err)
	}
	if filepath.Base(common) == ".git" {
		return filepath.Dir(common), nil
	}
	return common, nil
}

// worktreePathFromParked: the worktree a parked upper's meta.json names
// (markers the retired worktree client wrote carry no worktree path).
func worktreePathFromParked(parked string) string {
	var meta map[string]any
	readJSONFile(filepath.Join(parked, "meta.json"), &meta)
	s, _ := meta["worktree"].(string)
	return s
}

// adoptFolderID: the default folder id of worktree NAME (the retired worktree client
// adopt_folder_id): lower case, every other character a '-'.
func adoptFolderID(name string) (string, error) {
	id := strings.Trim(regexp.MustCompile(`[^a-z0-9-]`).ReplaceAllString(strings.ToLower(name), "-"), "-")
	if len(id) > 48 {
		id = id[:48]
	}
	if !folderID.MatchString(id) {
		return "", usageError{fmt.Errorf("worktree name %q gives no folder id; pass --folder ID", name)}
	}
	return id, nil
}

// lockWorktreeName takes <uppers>/.NAME.lock, the lock every state change of
// the worktree holds in the retired worktree client (Client.name_lock): flock, and the lock
// counts only while its inode is the one at the path (the reaper unlinks a
// free lock file).
func lockWorktreeName(w *adoptWorktree, wait time.Duration) (*os.File, error) {
	path := filepath.Join(w.uppers, "."+w.name+".lock")
	deadline := time.Now().Add(wait)
	for {
		f, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE, 0600)
		if err != nil {
			return nil, err
		}
		if err := unix.Flock(int(f.Fd()), unix.LOCK_EX|unix.LOCK_NB); err != nil {
			f.Close()
			if !errors.Is(err, unix.EWOULDBLOCK) {
				return nil, err
			}
			if time.Now().After(deadline) {
				return nil, refusal{fmt.Errorf("folder adopt-worktree: another operation on worktree %s holds %s", w.name, path)}
			}
			time.Sleep(100 * time.Millisecond)
			continue
		}
		var a, b unix.Stat_t
		if unix.Stat(path, &a) == nil && unix.Fstat(int(f.Fd()), &b) == nil && a.Ino == b.Ino {
			return f, nil
		}
		f.Close()
	}
}

type adoptJournal struct {
	Name     string `json:"name"`
	Folder   string `json:"folder"`
	Worktree string `json:"worktree"`
	PID      int    `json:"pid"`
	Time     string `json:"time"`
}

type adoptMarker struct {
	Name     string `json:"name"`
	Folder   string `json:"folder"`
	Parked   string `json:"parked"`
	Time     string `json:"time"`
	Worktree string `json:"worktree,omitempty"`
	// ChangedAfterSend: upper entries written after the upper tar was made
	// (between the tar and the detach). The folder does not have them; the
	// parked upper does.
	ChangedAfterSend []string `json:"changed_after_send,omitempty"`
}

func readJSONFile(path string, v any) (bool, error) {
	data, err := os.ReadFile(path)
	if errors.Is(err, fs.ErrNotExist) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	if err := json.Unmarshal(data, v); err != nil {
		return false, fmt.Errorf("%s is not JSON (%v); inspect it", path, err)
	}
	return true, nil
}

func writeJSONAtomic(path string, v any) error {
	data, err := json.Marshal(v)
	if err != nil {
		return err
	}
	return writeAtomic(path, append(data, '\n'))
}

func readAdoptJournal(w *adoptWorktree) (*adoptJournal, error) {
	var j adoptJournal
	ok, err := readJSONFile(w.journal(), &j)
	if !ok {
		return nil, err
	}
	return &j, nil
}

func readAdoptMarker(w *adoptWorktree) (*adoptMarker, error) {
	var m adoptMarker
	ok, err := readJSONFile(w.marker(), &m)
	if !ok {
		return nil, err
	}
	return &m, nil
}

// ---------------------------------------------------------------- the service

// serviceRequest runs one request of this client through the daemon
// (the same request `workspace folder ...` makes) and returns its exit
// status, its standard output and its standard error.
// The reply and stderr files are O_TMPFILE in TMPDIR: they never have a name,
// so a kill at any point leaves nothing (R4, slice adoptfix: CreateTemp in
// <uppers> left .reply-*/.stderr-* beside the parked uppers when the client
// was killed waiting for adopt-state, and nothing reclaimed them; the same
// fix as 87d450c's spool and emptyClientPack).
func serviceRequest(ctx context.Context, argv []string, extra ...*os.File) (int, []byte, []byte, error) {
	out, err := unnamedReplyFile("reply")
	if err != nil {
		return 0, nil, nil, err
	}
	defer out.Close()
	errf, err := unnamedReplyFile("stderr")
	if err != nil {
		return 0, nil, nil, err
	}
	defer errf.Close()
	devnull, err := os.Open(os.DevNull)
	if err != nil {
		return 0, nil, nil, err
	}
	defer devnull.Close()
	code, err := call(ctx, argv, devnull, out, errf, extra...)
	// The daemon wrote through a duplicate of the descriptor, which shares
	// the file offset: read from the start.
	stdout, _ := readAllFrom0(out)
	stderr, _ := readAllFrom0(errf)
	return code, stdout, stderr, err
}

func unnamedReplyFile(what string) (*os.File, error) {
	dir := os.TempDir()
	fd, err := unix.Open(dir, unix.O_TMPFILE|unix.O_RDWR|unix.O_CLOEXEC, 0600)
	if err != nil {
		return nil, fmt.Errorf("folder adopt-worktree: an unnamed %s file in %s (TMPDIR, O_TMPFILE): %w", what, dir, err)
	}
	return os.NewFile(uintptr(fd), filepath.Join(dir, "adopt-"+what+" (unnamed)")), nil
}

func readAllFrom0(f *os.File) ([]byte, error) {
	if _, err := f.Seek(0, io.SeekStart); err != nil {
		return nil, err
	}
	return io.ReadAll(f)
}

func firstJSONLine(out []byte, v any) error {
	for _, l := range strings.Split(string(out), "\n") {
		if strings.HasPrefix(l, "{") {
			return json.Unmarshal([]byte(l), v)
		}
	}
	return fmt.Errorf("no JSON object in %q", tail(strings.TrimSpace(string(out)), 400))
}

type adoptStateReply struct {
	State   string         `json:"state"`
	Why     string         `json:"why"`
	Adopted *folderAdopted `json:"adopted"`
}

// folderAdoptStateOf: the service's `folder adopt-state ID`.
func folderAdoptStateOf(ctx context.Context, w *adoptWorktree, id string) (*adoptStateReply, error) {
	code, out, errb, err := serviceRequest(ctx, []string{"folder", "-op", "adopt-state", "-id", id})
	if err != nil {
		return nil, err
	}
	if code != 0 {
		return nil, fmt.Errorf("folder adopt-state %s failed (%d): %s", id, code, tail(strings.TrimSpace(string(errb)), 2000))
	}
	var r adoptStateReply
	if err := firstJSONLine(out, &r); err != nil {
		return nil, fmt.Errorf("folder adopt-state %s: %w", id, err)
	}
	return &r, nil
}

// ---------------------------------------------------------------- the adopt

func adoptWorktreeLocked(ctx context.Context, w *adoptWorktree, id string, branches []string) (map[string]any, error) {
	if st := fuseMountState(w.path); st != "mounted" {
		return nil, refusal{fmt.Errorf("folder adopt-worktree: %s is not mounted (%s), and its git state is read through that mount; nothing was adopted. This release has no command that mounts an old-mode worktree again (the worktree mode was removed): the files it changed are kept in its upper %s; copy them into a checkout of the repository with `rsync -a --no-devices %s/ DEST/` (the skipped devices are overlay whiteouts, i.e. deletions), then commit or create a folder from there", w.path, st, w.upper(), w.upper())}
	}
	admin, err := worktreeAdminDir(w)
	if err != nil {
		return nil, err
	}
	if admin == "" {
		return nil, refusal{fmt.Errorf("folder adopt-worktree: %s has no git registration in %s; nothing to adopt from", w.path, w.repo)}
	}
	var busy []string
	for _, f := range []string{"MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD", "BISECT_LOG", "rebase-merge", "rebase-apply"} {
		if _, err := os.Lstat(filepath.Join(admin, f)); err == nil {
			busy = append(busy, f)
		}
	}
	if len(busy) > 0 {
		return nil, refusal{fmt.Errorf("folder adopt-worktree: %s has an operation in progress (%s); finish or abort it before the adopt (the folder carries HEAD, branch, index, stash and submodule HEADs, not an operation's state)", w.path, strings.Join(busy, ", "))}
	}
	if out, err := adoptGit(w.path, nil, nil, "ls-files", "-u"); err != nil {
		return nil, err
	} else if out != "" {
		return nil, refusal{fmt.Errorf("folder adopt-worktree: %s has unmerged paths in its index; resolve them before the adopt", w.path)}
	}
	st, err := folderAdoptStateOf(ctx, w, id)
	if err != nil {
		return nil, err
	}
	if st.State != "absent" {
		return nil, refusal{fmt.Errorf("folder adopt-worktree: folder %s already exists (%s); pass --folder with another id", id, st.State)}
	}
	if held := mountHolders(w.path, w.upperDir()); len(held) > 0 {
		return nil, refusal{fmt.Errorf("folder adopt-worktree: %s is in use by %s; leave it first (nothing was adopted)", w.path, strings.Join(held, ", "))}
	}
	if err := writeJSONAtomic(w.journal(), adoptJournal{Name: w.name, Folder: id, Worktree: w.path, PID: os.Getpid(),
		Time: time.Now().Format("2006-01-02T15:04:05")}); err != nil {
		return nil, err
	}
	killPoint("worktree-adopt-journaled")
	var state *adoptWorktreeState
	var reply map[string]any
	var sent upperFingerprint
	err = func() error {
		work := w.workDir()
		if err := os.RemoveAll(work); err != nil {
			return err
		}
		if err := os.Mkdir(work, 0700); err != nil {
			return err
		}
		before, err := fingerprintUpper(w.upper())
		if err != nil {
			return err
		}
		if state, err = writeAdoptGitState(w, admin, branches, work); err != nil {
			return err
		}
		killPoint("worktree-adopt-state-written")
		if err := writeUpperTar(w.upper(), filepath.Join(work, "upper.tar")); err != nil {
			return err
		}
		if sent, err = fingerprintUpper(w.upper()); err != nil {
			return err
		}
		if changed := before.changed(sent); len(changed) > 0 {
			return refusal{fmt.Errorf("the upper %s changed while its state was packaged (%s); nothing was adopted: run again once nothing writes into %s", w.upper(), strings.Join(firstN(changed, 5), ", "), w.path)}
		}
		killPoint("worktree-adopt-upper-written")
		sf, err := os.Open(filepath.Join(work, "state.tar"))
		if err != nil {
			return err
		}
		defer sf.Close()
		uf, err := os.Open(filepath.Join(work, "upper.tar"))
		if err != nil {
			return err
		}
		defer uf.Close()
		code, out, errb, err := serviceRequest(ctx, []string{"folder", "-op", "adopt", "-project", w.project, "-id", id,
			"-objects-fd", "3", "-upper-fd", "4", "-json"}, sf, uf)
		killPoint("worktree-adopt-sent")
		if err != nil {
			return err
		}
		if code != 0 {
			e := fmt.Errorf("folder adopt %s failed (%d): %s", id, code, tail(strings.TrimSpace(string(errb)), 2000))
			if code == 75 {
				return refusal{e}
			}
			return e
		}
		return firstJSONLine(out, &reply)
	}()
	if err != nil {
		j, jerr := readAdoptJournal(w)
		if jerr != nil {
			return nil, errors.Join(err, jerr)
		}
		res, serr := settleWorktreeAdopt(ctx, w, j)
		if serr != nil {
			return nil, fmt.Errorf("%w (adopt of %s: settling it failed: %v)", err, w.name, serr)
		}
		if res == "finished" {
			return map[string]any{"name": w.name, "folder": id, "result": "adopted (the service finished it)"}, nil
		}
		var r refusal
		if errors.As(err, &r) {
			return nil, refusal{fmt.Errorf("folder adopt-worktree: %w (adopt of %s: %s)", err, w.name, res)}
		}
		return nil, fmt.Errorf("folder adopt-worktree: %w (adopt of %s: %s)", err, w.name, res)
	}
	if err := finishWorktreeAdopt(ctx, w, id, sent); err != nil {
		return nil, fmt.Errorf("folder adopt-worktree: folder %s is adopted, but retiring the old worktree %s failed: %w; run `folder adopt-worktree --settle %s` again", id, w.path, err, w.path)
	}
	var subs []string
	for _, s := range state.Submodules {
		subs = append(subs, s.Path)
	}
	return map[string]any{"name": w.name, "folder": id, "mount": reply["mount"], "path_in_container": reply["path_in_container"],
		"head": state.Head, "branch": state.Branch, "stash": len(state.Stash), "submodules": subs, "adopt": reply["adopt"]}, nil
}

// settleWorktreeAdopt ends an adopt a kill interrupted or one that failed,
// from the service's answer (the retired worktree client settle_adopt): adopted (by this
// worktree) -> the old worktree is retired; pending -> nothing yet; absent or
// another folder -> the journal and the work directory go (the old worktree
// was never detached). Returns "finished", "rolled back" or "pending: <why>".
func settleWorktreeAdopt(ctx context.Context, w *adoptWorktree, j *adoptJournal) (string, error) {
	st, err := folderAdoptStateOf(ctx, w, j.Folder)
	if err != nil {
		return "", err
	}
	if st.State == "pending" {
		return "pending: " + st.Why, nil
	}
	if st.State == "adopted" && st.Adopted != nil && st.Adopted.Worktree == w.name {
		// The fingerprint of what was sent is not known any more after a
		// kill: nothing is compared, the whole parked upper is kept.
		if err := finishWorktreeAdopt(ctx, w, j.Folder, nil); err != nil {
			return "", err
		}
		return "finished", nil
	}
	if err := os.RemoveAll(w.workDir()); err != nil {
		return "", err
	}
	// A kill at worktree-adopt-unregistered left this adopt's git registration
	// in the aside root, and the folder it was meant for is gone (released)
	// or another's: the journal is the only record that sends a run here, so
	// the aside root is emptied before the journal goes (slice adoptrollback).
	// If that fails the journal stays and the next --settle retries it.
	if err := unregisterWorktree(w, ""); err != nil {
		return "", fmt.Errorf("rollback of the adopt of %s: %w; the journal %s stays, run `folder adopt-worktree --settle %s` again", w.name, err, w.journal(), w.path)
	}
	if err := os.Remove(w.journal()); err != nil && !errors.Is(err, fs.ErrNotExist) {
		return "", err
	}
	return "rolled back", nil
}

// unregisterWorktree ends the git registration ADMIN (if any) of the old
// worktree: one rename takes it away whole out of worktrees/ (the retired
// worktree client unregister, R4: git never sees half a registration), then
// the directory is deleted. The aside root <common>/overlayfs-pipeline-unregistered
// holds nothing but registrations already taken out of git, so everything in
// it is emptied, not only this adopt's entry: a kill between the rename and
// the delete (of this or an earlier adopt in the same repository) leaves the
// adopt journal, the next adopt-worktree or --settle reaches this function
// again and removes what the kill left (slice adoptfix; the only sweep was
// the deleted worktree.py's sweep_unregistered). It runs even when the
// registration is gone already, which is exactly the rerun after such a kill.
func unregisterWorktree(w *adoptWorktree, admin string) error {
	if fi, err := os.Stat(w.repo); err != nil || !fi.IsDir() {
		return nil // no repository any more: nothing registered, nothing aside
	}
	common, err := adoptGit(w.repo, nil, nil, "rev-parse", "--path-format=absolute", "--git-common-dir")
	if err != nil {
		if admin == "" {
			return nil
		}
		return err
	}
	aside := filepath.Join(common, "overlayfs-pipeline-unregistered")
	if admin != "" {
		if err := os.MkdirAll(aside, 0755); err != nil {
			return err
		}
		dst := filepath.Join(aside, fmt.Sprintf("%s-%d", filepath.Base(admin), time.Now().UnixNano()))
		if err := os.Rename(admin, dst); err != nil {
			return err
		}
		killPoint("worktree-adopt-unregistered")
	}
	if err := os.RemoveAll(aside); err != nil {
		return fmt.Errorf("remove the unregistered git registrations in %s: %w", aside, err)
	}
	return nil
}

// finishWorktreeAdopt retires the old worktree of an adopted folder, each
// step idempotent, the journal last (the retired worktree client adopt_finish): the mount is
// detached, the git registration ends (the commits only it records are kept
// as lost refs), the upper is parked under <uppers>/.adopted/NAME (never deleted) and the marker names the folder.
// SENT: the upper's fingerprint when its tar was made (nil after a kill).
func finishWorktreeAdopt(ctx context.Context, w *adoptWorktree, id string, sent upperFingerprint) error {
	switch fuseMountState(w.path) {
	case "stale":
		sessionCommand("fusermount3", "-u", "-z", w.path).Run()
	case "mounted":
		if err := detachWorktreeMount(w.path); err != nil {
			return err
		}
	}
	killPoint("worktree-adopt-detached")
	var changed []string
	if sent != nil {
		if now, err := fingerprintUpper(w.upper()); err == nil {
			changed = sent.changed(now)
		}
	}
	admin, err := worktreeAdminDir(w)
	if err != nil {
		return err
	}
	if admin != "" {
		if err := keepWorktreeCommits(w, admin); err != nil {
			return err
		}
	}
	if err := unregisterWorktree(w, admin); err != nil {
		return err
	}
	if err := os.MkdirAll(w.adoptedRoot(), 0700); err != nil {
		return err
	}
	mark, err := readAdoptMarker(w)
	if err != nil {
		return err
	}
	parked := filepath.Join(w.adoptedRoot(), w.name)
	if mark != nil {
		parked = mark.Parked
	}
	if fi, err := os.Stat(w.upperDir()); err == nil && fi.IsDir() {
		if _, err := os.Lstat(parked); err == nil {
			parked = fmt.Sprintf("%s-%d", parked, time.Now().Unix())
		}
		if err := os.Rename(w.upperDir(), parked); err != nil {
			return err
		}
	}
	if mark == nil {
		if err := writeJSONAtomic(w.marker(), adoptMarker{Name: w.name, Folder: id, Parked: parked, Worktree: w.path,
			Time: time.Now().Format("2006-01-02T15:04:05"), ChangedAfterSend: changed}); err != nil {
			return err
		}
	}
	if len(changed) > 0 {
		fmt.Fprintf(os.Stderr, "folder adopt-worktree: %d entries of %s were written after its tar was sent (%s); folder %s does not have them, the parked upper %s does\n",
			len(changed), w.path, strings.Join(firstN(changed, 5), ", "), id, parked)
	}
	killPoint("worktree-adopt-parked")
	if entries, err := os.ReadDir(w.path); err == nil && len(entries) == 0 {
		os.Remove(w.path)
	}
	if err := os.RemoveAll(w.workDir()); err != nil {
		return err
	}
	if err := os.Remove(w.journal()); err != nil && !errors.Is(err, fs.ErrNotExist) {
		return err
	}
	// The name's lock goes last: the name has no upper and no journal any
	// more, and a waiter that locked the unlinked inode sees it replaced
	// (lockWorktreeName checks the inode) and takes a fresh one.
	if err := os.Remove(filepath.Join(w.uppers, "."+w.name+".lock")); err != nil && !errors.Is(err, fs.ErrNotExist) {
		return err
	}
	return nil
}

// ---------------------------------------------------------------- git

// adoptGit runs git in DIR with ENV added and STDIN, returning its trimmed
// standard output; a failure names git's standard error.
func adoptGit(dir string, env []string, stdin []byte, args ...string) (string, error) {
	out, err := adoptGitRaw(dir, env, stdin, args...)
	return strings.TrimSpace(string(out)), err
}

func adoptGitRaw(dir string, env []string, stdin []byte, args ...string) ([]byte, error) {
	cmd := sessionCommand("git", args...)
	cmd.Dir = dir
	cmd.Env = append(os.Environ(), env...)
	if stdin != nil {
		cmd.Stdin = bytes.NewReader(stdin)
	}
	var errb bytes.Buffer
	cmd.Stderr = &errb
	out, err := cmd.Output()
	if err != nil {
		return out, fmt.Errorf("git %s (in %s): %w: %s", strings.Join(args, " "), dir, err, tail(strings.TrimSpace(errb.String()), 1000))
	}
	return out, nil
}

// worktreeAdminDir: the admin directory <common>/worktrees/<id> of the git
// registration of the worktree, or "" when it has none.
func worktreeAdminDir(w *adoptWorktree) (string, error) {
	common, err := adoptGit(w.repo, nil, nil, "rev-parse", "--path-format=absolute", "--git-common-dir")
	if err != nil {
		return "", err
	}
	entries, err := os.ReadDir(filepath.Join(common, "worktrees"))
	if errors.Is(err, fs.ErrNotExist) {
		return "", nil
	}
	if err != nil {
		return "", err
	}
	for _, e := range entries {
		data, err := os.ReadFile(filepath.Join(common, "worktrees", e.Name(), "gitdir"))
		if err == nil && strings.TrimSpace(string(data)) == filepath.Join(w.path, ".git") {
			return filepath.Join(common, "worktrees", e.Name()), nil
		}
	}
	return "", nil
}

// keepWorktreeCommits: before the registration ADMIN goes, every commit it
// alone records (its HEAD, its per-worktree refs, the commits of its reflogs)
// that no ref of the repository reaches gets
// refs/overlayfs-pipeline/lost/<name>/<oid12> (the retired worktree client keep_unsaved_head,
// R3). the retired worktree client measured "reaches" against the canonical repository's
// durable refs, which only the worktree mode's service names; here it is
// every ref of the user's repository, which keeps at least as much.
func keepWorktreeCommits(w *adoptWorktree, admin string) error {
	g := func(args ...string) string {
		out, _ := adoptGit(w.repo, nil, nil, append([]string{"--git-dir", admin}, args...)...)
		return out
	}
	own := []string{"refs/worktree", "refs/bisect", "refs/rewritten"}
	cands := strings.Fields(g("rev-parse", "--verify", "-q", "HEAD"))
	cands = append(cands, strings.Fields(g(append([]string{"for-each-ref", "--format=%(objectname)"}, own...)...))...)
	for _, log := range strings.Fields(g("reflog", "list")) {
		if log != "HEAD" && !strings.HasPrefix(log, "refs/worktree/") && !strings.HasPrefix(log, "refs/bisect/") && !strings.HasPrefix(log, "refs/rewritten/") {
			continue
		}
		logged := strings.Fields(g("reflog", "show", "--format=%H", log, "--"))
		cands = append(cands, logged...)
		if len(logged) > 0 {
			cands = append(cands, strings.Fields(g("rev-parse", "--verify", "-q", fmt.Sprintf("%s@{%d}", log, len(logged))))...)
		}
	}
	part := w.name
	if !worktreeNameRule.MatchString(part) {
		return fmt.Errorf("worktree name %q is not a ref component", part)
	}
	common, err := adoptGit(w.repo, nil, nil, "rev-parse", "--path-format=absolute", "--git-common-dir")
	if err != nil {
		return err
	}
	seen := map[string]bool{}
	for _, c := range cands {
		if seen[c] || !oidPattern.MatchString(c) {
			continue
		}
		seen[c] = true
		if _, err := adoptGit(w.repo, nil, nil, "cat-file", "-e", c+"^{commit}"); err != nil {
			continue
		}
		// Reached by a shared ref of the repository (its common refs, not the
		// worktree's own HEAD): kept already.
		out, err := adoptGit(common, nil, nil, "--git-dir", common, "rev-list", "-n1", c, "--not", "--branches", "--tags", "--remotes",
			"--glob=refs/overlayfs-pipeline/*", "--glob=refs/stash")
		if err != nil || out == "" {
			continue
		}
		if _, err := adoptGit(w.repo, nil, nil, "update-ref", fmt.Sprintf("refs/overlayfs-pipeline/lost/%s/%s", part, c[:12]), c); err != nil {
			return err
		}
	}
	return nil
}

// adoptWorktreeState is state.json (folder_adopt.go adoptState, as written).
type adoptWorktreeState struct {
	Version    int               `json:"version"`
	Worktree   string            `json:"worktree"`
	Base       string            `json:"base"`
	Head       string            `json:"head"`
	Branch     string            `json:"branch"`
	IndexTree  string            `json:"index_tree"`
	WorkTree   string            `json:"work_tree"`
	IndexCommt string            `json:"index_commit"`
	WorkCommit string            `json:"work_commit"`
	Branches   map[string]string `json:"branches"`
	Stash      []adoptStashEntry `json:"stash"`
	Submodules []adoptSubmodule  `json:"submodules"`
}

type adoptStashEntry struct {
	Oid     string `json:"oid"`
	Message string `json:"message"`
}

type adoptSubmodule struct {
	Head string `json:"head"`
	Pack string `json:"pack"`
	Path string `json:"path"`
}

var adoptGitIdentity = []string{"GIT_AUTHOR_NAME=overlayfs-pipeline", "GIT_AUTHOR_EMAIL=overlayfs-pipeline@localhost",
	"GIT_COMMITTER_NAME=overlayfs-pipeline", "GIT_COMMITTER_EMAIL=overlayfs-pipeline@localhost"}

// writeAdoptGitState writes WORK/state.tar for the service: state.json, the
// pack objects.pack (HEAD, the commits of the index I and of the working tree
// W, the stash entries and the branches, without what the old base B has: the
// service's repository has B, since the old worktree's layer chain was made
// from it) and modules/<n>.pack (each initialized submodule's HEAD).
// the retired worktree client excluded the published line's tip instead, fetched from the
// worktree mode's service; B is a commit of that line, so the pack is the
// same or larger, never missing an object.
func writeAdoptGitState(w *adoptWorktree, admin string, branches []string, work string) (*adoptWorktreeState, error) {
	index := filepath.Join(work, "index")
	env := append(append([]string{}, adoptGitIdentity...), "GIT_INDEX_FILE="+index)
	idx, err := adoptGit(w.path, nil, nil, "rev-parse", "--path-format=absolute", "--git-path", "index")
	if err != nil {
		return nil, err
	}
	hadIndex := fileExists(idx)
	if hadIndex {
		data, err := os.ReadFile(idx)
		if err != nil {
			return nil, err
		}
		if err := os.WriteFile(index, data, 0600); err != nil {
			return nil, err
		}
	}
	s := &adoptWorktreeState{Version: 1, Worktree: w.name, Base: w.base(), Branches: map[string]string{}, Stash: []adoptStashEntry{}, Submodules: []adoptSubmodule{}}
	if !oidPattern.MatchString(s.Base) {
		return nil, fmt.Errorf("%s/meta.json records base %q, not an object id", w.upperDir(), s.Base)
	}
	if s.Head, err = adoptGit(w.path, nil, nil, "rev-parse", "--verify", "HEAD^{commit}"); err != nil {
		return nil, err
	}
	s.Branch, _ = adoptGit(w.path, nil, nil, "symbolic-ref", "-q", "HEAD")
	if !hadIndex {
		if _, err := adoptGit(w.path, env, nil, "read-tree", "HEAD"); err != nil {
			return nil, err
		}
	}
	if s.IndexTree, err = adoptGit(w.path, env, nil, "write-tree"); err != nil {
		return nil, err
	}
	if s.IndexCommt, err = adoptGit(w.path, env, nil, "commit-tree", s.IndexTree, "-p", s.Head, "-m", "worktree adopt "+w.name+": index"); err != nil {
		return nil, err
	}
	if _, err := adoptGit(w.path, env, nil, "add", "-A"); err != nil {
		return nil, err
	}
	if s.WorkTree, err = adoptGit(w.path, env, nil, "write-tree"); err != nil {
		return nil, err
	}
	if s.WorkCommit, err = adoptGit(w.path, env, nil, "commit-tree", s.WorkTree, "-p", s.Head, "-m", "worktree adopt "+w.name+": working tree"); err != nil {
		return nil, err
	}
	for _, b := range branches {
		ref := b
		if !strings.HasPrefix(ref, "refs/heads/") {
			ref = "refs/heads/" + b
		}
		if s.Branches[ref], err = adoptGit(w.repo, nil, nil, "rev-parse", "--verify", ref+"^{commit}"); err != nil {
			return nil, err
		}
	}
	if s.Branch != "" {
		s.Branches[s.Branch] = s.Head
	}
	if out, _ := adoptGit(w.repo, nil, nil, "rev-parse", "--verify", "-q", "refs/stash"); out != "" {
		lines, err := adoptGit(w.repo, nil, nil, "reflog", "show", "--format=%H%x00%gs", "refs/stash", "--")
		if err != nil {
			return nil, err
		}
		ls := strings.Split(lines, "\n")
		for i := len(ls) - 1; i >= 0; i-- {
			oid, msg, ok := strings.Cut(ls[i], "\x00")
			if ok {
				s.Stash = append(s.Stash, adoptStashEntry{Oid: oid, Message: msg})
			}
		}
	}
	revs := []string{s.Head, s.IndexCommt, s.WorkCommit}
	for _, e := range s.Stash {
		revs = append(revs, e.Oid)
	}
	for _, oid := range s.Branches {
		revs = append(revs, oid)
	}
	revs = append(revs, "^"+s.Base)
	pack, err := adoptGitRaw(w.repo, nil, []byte(strings.Join(revs, "\n")+"\n"), "pack-objects", "--stdout", "--revs", "--thin", "-q")
	if err != nil {
		return nil, fmt.Errorf("pack-objects of the adopt of %s: %w", w.name, err)
	}
	type member struct{ name, path string }
	members := []member{}
	if err := os.WriteFile(filepath.Join(work, "objects.pack"), pack, 0600); err != nil {
		return nil, err
	}
	members = append(members, member{"objects.pack", filepath.Join(work, "objects.pack")})
	tree, err := adoptGitRaw(w.path, nil, nil, "ls-tree", "-r", "-z", s.WorkTree)
	if err != nil {
		return nil, err
	}
	var gitlinks []string
	for _, l := range strings.Split(string(tree), "\x00") {
		if strings.HasPrefix(l, "160000 ") {
			if _, p, ok := strings.Cut(l, "\t"); ok {
				gitlinks = append(gitlinks, p)
			}
		}
	}
	for i, p := range gitlinks {
		sub := filepath.Join(w.path, p)
		if _, err := os.Lstat(filepath.Join(sub, ".git")); err != nil {
			continue // not initialized in the worktree: the folder shows the lowers' checkout
		}
		shead, _ := adoptGit(sub, nil, nil, "rev-parse", "--verify", "-q", "HEAD^{commit}")
		if shead == "" {
			continue
		}
		in := []string{shead}
		// The base's submodule commit is in the snapshots' modules/<path>: not sent again.
		if at, _ := adoptGit(w.repo, nil, nil, "ls-tree", s.Base, "--", p); len(strings.Fields(at)) >= 3 {
			c := strings.Fields(at)[2]
			if _, err := adoptGit(sub, nil, nil, "cat-file", "-e", c+"^{commit}"); err == nil {
				in = append(in, "^"+c)
			}
		}
		sp, err := adoptGitRaw(sub, nil, []byte(strings.Join(in, "\n")+"\n"), "pack-objects", "--stdout", "--revs", "--thin", "-q")
		if err != nil {
			return nil, fmt.Errorf("pack-objects of submodule %s: %w", p, err)
		}
		name := fmt.Sprintf("modules/%d.pack", i)
		file := filepath.Join(work, fmt.Sprintf("module-%d.pack", i))
		if err := os.WriteFile(file, sp, 0600); err != nil {
			return nil, err
		}
		members = append(members, member{name, file})
		s.Submodules = append(s.Submodules, adoptSubmodule{Path: p, Head: shead, Pack: name})
	}
	data, err := json.Marshal(s)
	if err != nil {
		return nil, err
	}
	if err := os.WriteFile(filepath.Join(work, "state.json"), data, 0600); err != nil {
		return nil, err
	}
	members = append([]member{{"state.json", filepath.Join(work, "state.json")}}, members...)
	f, err := os.OpenFile(filepath.Join(work, "state.tar"), os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0600)
	if err != nil {
		return nil, err
	}
	tw := tar.NewWriter(f)
	for _, m := range members {
		if err := addFileToTar(tw, m.path, m.name); err != nil {
			f.Close()
			return nil, err
		}
	}
	if err := errors.Join(tw.Close(), f.Sync(), f.Close()); err != nil {
		return nil, err
	}
	return s, nil
}

func addFileToTar(tw *tar.Writer, path, name string) error {
	f, err := os.Open(path)
	if err != nil {
		return err
	}
	defer f.Close()
	fi, err := f.Stat()
	if err != nil {
		return err
	}
	if err := tw.WriteHeader(&tar.Header{Name: name, Mode: 0600, Size: fi.Size(), Typeflag: tar.TypeReg, ModTime: fi.ModTime()}); err != nil {
		return err
	}
	_, err = io.Copy(tw, f)
	return err
}

// ---------------------------------------------------------------- the upper

// writeUpperTar writes the raw upper UPPER as a PAX tar at DST (the retired worktree client
// adopt_upper_tar; read by extractUpperTar): entries as they are (no link
// followed), whiteouts as 0/0 character devices, hard links as links, opaque
// directories with their opaque xattr. A socket refuses.
func writeUpperTar(upper, dst string) error {
	f, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0600)
	if err != nil {
		return err
	}
	tw := tar.NewWriter(f)
	links := map[[2]uint64]string{}
	werr := filepath.WalkDir(upper, func(full string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		if full == upper {
			return nil
		}
		rel, _ := filepath.Rel(upper, full)
		fi, err := os.Lstat(full)
		if err != nil {
			return err
		}
		st := fi.Sys().(*syscall.Stat_t)
		if fi.Mode()&fs.ModeSocket != 0 {
			return refusal{fmt.Errorf("%s is a socket, which a tar cannot carry; move it out of the worktree before the adopt", full)}
		}
		target := ""
		if fi.Mode()&fs.ModeSymlink != 0 {
			if target, err = os.Readlink(full); err != nil {
				return err
			}
		}
		h, err := tar.FileInfoHeader(fi, target)
		if err != nil {
			return err
		}
		h.Name = rel
		h.Format = tar.FormatPAX
		h.Uname, h.Gname = "", ""
		if fi.Mode().IsRegular() && st.Nlink > 1 {
			key := [2]uint64{uint64(st.Dev), st.Ino}
			if first, ok := links[key]; ok {
				h.Typeflag, h.Linkname, h.Size = tar.TypeLink, first, 0
			} else {
				links[key] = rel
			}
		}
		if fi.IsDir() {
			h.Name = rel + "/"
			names, _ := xattrNames(full)
			for _, x := range names {
				if strings.HasSuffix(x, "opaque") {
					buf := make([]byte, 256)
					n, err := unix.Lgetxattr(full, x, buf)
					if err != nil {
						return fmt.Errorf("read %s of %s: %w", x, full, err)
					}
					if h.PAXRecords == nil {
						h.PAXRecords = map[string]string{}
					}
					h.PAXRecords["SCHILY.xattr."+x] = string(buf[:n])
				}
			}
		}
		if err := tw.WriteHeader(h); err != nil {
			return err
		}
		if h.Typeflag == tar.TypeReg {
			src, err := os.Open(full)
			if err != nil {
				return err
			}
			_, err = io.Copy(tw, src)
			src.Close()
			return err
		}
		return nil
	})
	if err := errors.Join(werr, tw.Close(), f.Sync(), f.Close()); err != nil {
		return err
	}
	return nil
}

func xattrNames(path string) ([]string, error) {
	sz, err := unix.Llistxattr(path, nil)
	if err != nil || sz == 0 {
		return nil, err
	}
	buf := make([]byte, sz)
	n, err := unix.Llistxattr(path, buf)
	if err != nil {
		return nil, err
	}
	var out []string
	for _, x := range strings.Split(string(buf[:n]), "\x00") {
		if x != "" {
			out = append(out, x)
		}
	}
	return out, nil
}

// upperFingerprint: every entry of an upper with what any write changes
// (mode, size, mtime, ctime, device, xattrs); equal fingerprints mean the
// upper was not written in between (the retired worktree client Client.fingerprint).
type upperFingerprint map[string]string

func fingerprintUpper(upper string) (upperFingerprint, error) {
	out := upperFingerprint{}
	err := filepath.WalkDir(upper, func(full string, d fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		var st unix.Stat_t
		if err := unix.Lstat(full, &st); err != nil {
			return err
		}
		rel, _ := filepath.Rel(upper, full)
		names, _ := xattrNames(full)
		sort.Strings(names)
		var xs []string
		for _, x := range names {
			buf := make([]byte, 4096)
			n, _ := unix.Lgetxattr(full, x, buf)
			if n < 0 {
				n = 0
			}
			xs = append(xs, x+"="+string(buf[:n]))
		}
		out[rel] = fmt.Sprintf("%o %d %d.%d %d.%d %d %q", st.Mode, st.Size, st.Mtim.Sec, st.Mtim.Nsec, st.Ctim.Sec, st.Ctim.Nsec, st.Rdev, xs)
		return nil
	})
	return out, err
}

// changed: the entries that differ between F and NOW (added, removed or changed), sorted.
func (f upperFingerprint) changed(now upperFingerprint) []string {
	var out []string
	for k, v := range f {
		if now[k] != v {
			out = append(out, k)
		}
	}
	for k := range now {
		if _, ok := f[k]; !ok {
			out = append(out, k)
		}
	}
	sort.Strings(out)
	return out
}

// ---------------------------------------------------------------- the mount

// fuseMountState: "mounted", "stale" (its FUSE daemon is gone) or "absent"
// (the retired worktree client Client.mount_state).
func fuseMountState(path string) string {
	data, err := os.ReadFile("/proc/self/mountinfo")
	listed := false
	if err == nil {
		for _, l := range strings.Split(string(data), "\n") {
			if f := strings.Fields(l); len(f) > 4 && unescapeMountinfo(f[4]) == path {
				listed = true
				break
			}
		}
	}
	if !listed {
		return "absent"
	}
	var s unix.Statfs_t
	if err := unix.Statfs(path, &s); errors.Is(err, unix.ENOTCONN) {
		return "stale"
	}
	return "mounted"
}

// fuseDaemonOf: the pid of the fuse-overlayfs process serving MOUNTPOINT and
// the lockfile= option it was started with ("" when none), or 0.
func fuseDaemonOf(mountpoint string) (int, string) {
	entries, _ := os.ReadDir("/proc")
	for _, e := range entries {
		pid, err := strconv.Atoi(e.Name())
		if err != nil {
			continue
		}
		cmdline, err := os.ReadFile(filepath.Join("/proc", e.Name(), "cmdline"))
		if err != nil {
			continue
		}
		mp, _ := fuseOverlayfsArgs(cmdline)
		if mp != mountpoint {
			continue
		}
		lockfile := ""
		args := strings.Split(strings.TrimRight(string(cmdline), "\x00"), "\x00")
		for i := 1; i+1 < len(args); i++ {
			if args[i] == "-o" {
				for _, opt := range strings.Split(args[i+1], ",") {
					if v, ok := strings.CutPrefix(opt, "lockfile="); ok {
						lockfile = v
					}
				}
			}
		}
		return pid, lockfile
	}
	return 0, ""
}

// mountHolders: what uses the mount at WT or holds anything under UPPERDIR, in
// any mount namespace, its FUSE daemon excepted (worktree_holders.py): the
// /proc scan by cwd, root, descriptors and maps, then -- when it named nobody
// -- the fork's busy lock (lockfile.busy, held while any file of the mount is
// open or mapped, by a process of any uid).
func mountHolders(wt, upperDir string) []string {
	daemon, lockfile := fuseDaemonOf(wt)
	own, _ := os.Readlink("/proc/self/ns/mnt")
	rootsOf := map[string][]string{}
	under := func(p string, roots []string) bool {
		p = strings.TrimSuffix(p, " (deleted)")
		for _, r := range roots {
			if p == r || strings.HasPrefix(p, r+"/") {
				return true
			}
		}
		return false
	}
	var found []string
	entries, _ := os.ReadDir("/proc")
	for _, e := range entries {
		pid, err := strconv.Atoi(e.Name())
		if err != nil || pid == daemon || pid == os.Getpid() {
			continue
		}
		base := filepath.Join("/proc", e.Name())
		ns, err := os.Readlink(base + "/ns/mnt")
		if err != nil {
			continue
		}
		if _, ok := rootsOf[ns]; !ok {
			mi, err := os.ReadFile(base + "/mountinfo")
			if err != nil {
				continue
			}
			var r []string
			for _, l := range strings.Split(string(mi), "\n") {
				if f := strings.Fields(l); len(f) > 4 && unescapeMountinfo(f[4]) == wt {
					r = append(r, wt)
				}
			}
			rootsOf[ns] = r
		}
		roots := append(append([]string{}, rootsOf[ns]...), upperDir)
		if ns == own {
			roots = append(roots, wt)
		}
		var links []string
		for _, l := range []string{"cwd", "root"} {
			if t, err := os.Readlink(base + "/" + l); err == nil {
				links = append(links, t)
			}
		}
		fds, err := os.ReadDir(base + "/fd")
		if err != nil {
			continue // another uid's process
		}
		for _, fd := range fds {
			if t, err := os.Readlink(base + "/fd/" + fd.Name()); err == nil {
				links = append(links, t)
			}
		}
		if maps, err := os.ReadFile(base + "/maps"); err == nil {
			for _, l := range strings.Split(string(maps), "\n") {
				if f := strings.SplitN(l, " ", 6); len(f) == 6 {
					links = append(links, strings.TrimSpace(f[5]))
				}
			}
		}
		for _, l := range links {
			if l != "/" && under(l, roots) {
				comm, _ := os.ReadFile(base + "/comm")
				h := fmt.Sprintf("%d:%s", pid, strings.TrimSpace(string(comm)))
				if ns != own {
					h += " (another mount namespace)"
				}
				found = append(found, h)
				break
			}
		}
	}
	if len(found) == 0 && lockfile != "" && forkBusy(lockfile) {
		found = append(found, fmt.Sprintf("a process this scan cannot inspect (another uid, or not dumpable): the daemon holds %s.busy, so a file or directory of the mount is open or mapped", lockfile))
	}
	return found
}

// forkBusy: the fork's daemon holds LOCKFILE.alive and an OFD lock on
// LOCKFILE.busy (queried with F_OFD_GETLK, never taken), probed again for up to
// a second (a handle closed just now is released asynchronously).
func forkBusy(lockfile string) bool {
	alive, err := os.Open(lockfile + ".alive")
	if err != nil {
		return false
	}
	held := unix.Flock(int(alive.Fd()), unix.LOCK_SH|unix.LOCK_NB) != nil
	alive.Close()
	if !held {
		return false
	}
	deadline := time.Now().Add(time.Second)
	for {
		f, err := os.Open(lockfile + ".busy")
		if err != nil {
			return false
		}
		lk := unix.Flock_t{Type: unix.F_WRLCK, Whence: 0}
		err = unix.FcntlFlock(f.Fd(), unix.F_OFD_GETLK, &lk)
		f.Close()
		busy := err == nil && lk.Type != unix.F_UNLCK
		if !busy || time.Now().After(deadline) {
			return busy
		}
		time.Sleep(50 * time.Millisecond)
	}
}

// detachWorktreeMount unmounts WT (never lazily: a user that came after the
// holder check keeps its mount, EBUSY retried 20 x 50 ms for the detached git
// maintenance child of a commit) and waits for its FUSE daemon to exit (a fuse
// daemon unmounts its mountpoint by path when it exits) -- the retired worktree client
// unmount_retrying and detach_and_wait.
func detachWorktreeMount(wt string) error {
	daemon, _ := fuseDaemonOf(wt)
	pidfd := -1
	if daemon > 0 {
		if fd, err := unix.PidfdOpen(daemon, 0); err == nil {
			pidfd = fd
			defer unix.Close(fd)
		}
	}
	var last []byte
	for attempt := 0; attempt < 20; attempt++ {
		out, err := sessionCommand("fusermount3", "-u", wt).CombinedOutput()
		if err == nil {
			last = nil
			break
		}
		last = out
		if !strings.Contains(strings.ToLower(string(out)), "busy") {
			break
		}
		time.Sleep(50 * time.Millisecond)
	}
	if last != nil {
		held := mountHolders(wt, "")
		return refusal{fmt.Errorf("%s is in use by %s (unmount: %s); it stays mounted", wt, strings.Join(held, ", "), strings.TrimSpace(string(last)))}
	}
	if pidfd >= 0 {
		fds := []unix.PollFd{{Fd: int32(pidfd), Events: unix.POLLIN}}
		n, err := unix.Poll(fds, 30000)
		if err != nil || n == 0 {
			return fmt.Errorf("the FUSE daemon %d of %s did not exit within 30 s after the detach; it still serves copies in other mount namespaces", daemon, wt)
		}
	}
	return nil
}

// fuseOverlayfsArgs returns the mountpoint and lowerdir (top first) of a
// fuse-overlayfs command line, or "" when it is not one.
func fuseOverlayfsArgs(cmdline []byte) (string, []string) {
	args := strings.Split(strings.TrimRight(string(cmdline), "\x00"), "\x00")
	if len(args) < 2 || !strings.HasPrefix(filepath.Base(args[0]), "fuse-overlayfs") {
		return "", nil
	}
	var lowers []string
	mp := ""
	for i := 1; i < len(args); i++ {
		if args[i] == "-o" && i+1 < len(args) {
			i++
			for _, opt := range strings.Split(args[i], ",") {
				if v, ok := strings.CutPrefix(opt, "lowerdir="); ok {
					lowers = strings.Split(v, ":")
				}
			}
		} else if !strings.HasPrefix(args[i], "-") {
			mp = args[i]
		}
	}
	return mp, lowers
}

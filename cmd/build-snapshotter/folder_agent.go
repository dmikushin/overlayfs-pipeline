package main

// The per-folder agent channel (design/one-folder.md section 4, S2; slice
// S3): <folders>/<id>/agent.sock, a listener of the daemon itself. It is
// the only way from a folder's sandbox to the engine: the control socket is
// never bound into a sandbox.
//
// The channel is a proxy. It accepts a connection only from the folder's
// owner (SO_PEERCRED), reads one request in the control socket's format
// (stdin, stdout and stderr only), translates it into a control request for
// this folder alone, audits it (both forms, under the request's id), and
// runs it through the daemon's normal path (runRequest: admission, ledger,
// request supervisor) as the folder's owner. It accepts only:
//
//	land OID [ARG...]       OID's objects: the client's pack on descriptor 3, imported into a git view of the request's own
//	measure OID -- CMD...   exec -commit OID, objects as for land
//	status                  folder -op status -id ID
//	ls [-json]              folder -op ls -id ID
//	explain KEY             a commit (its pack on descriptor 3, as for land), or a request this channel forwarded
//	undelete [PATH...]      folder -op undelete -id ID
//	sync                    the client's pack only: the folder's new objects for the shadow and the jobs waiting for them
//
// Only land, measure, explain and sync carry a pack (design/one-folder.md
// amendment N1): status, ls and undelete never wait for the folder's
// history. A pack is incremental: every reply names the folder's head, the
// commits whose objects the service holds, and the client's next pack leaves
// out what they reach. A delivery that would take the folder's shadow
// repository over its cap is refused whole.
//
// Everything else is refused with a message naming the proxy and the folder.

import (
	"context"
	"crypto/sha1"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"slices"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// agentChannelOps: what the proxy forwards.
var agentChannelOps = []string{"land", "measure", "status", "ls", "explain", "undelete", "sync"}

var agentChannelsPtr atomic.Pointer[agentChannels]

type agentChannels struct {
	ctx  context.Context
	cfg  *Config
	self string
	adm  *admission
	mu   sync.Mutex
	open map[string]*net.UnixListener
}

func newAgentChannels(ctx context.Context, cfg *Config, self string, adm *admission) *agentChannels {
	return &agentChannels{ctx: ctx, cfg: cfg, self: self, adm: adm, open: map[string]*net.UnixListener{}}
}

func agentSocketPath(r *folderRecord) string { return filepath.Join(r.Parent, "agent.sock") }

// sync opens the channel of every folder that has a repository of its own
// and closes the channels of folders that are gone. A folder whose parent
// directory does not exist yet (its mount unit creates it) is retried at
// the next sync (every request that creates or releases a folder, and
// every reap interval).
func (a *agentChannels) sync() {
	if a == nil {
		return
	}
	a.mu.Lock()
	defer a.mu.Unlock()
	files, _ := filepath.Glob(filepath.Join(a.cfg.folderStateDir(), "*.json"))
	live := map[string]bool{}
	for _, f := range files {
		id := strings.TrimSuffix(filepath.Base(f), ".json")
		r, err := loadFolder(a.cfg, id)
		if err != nil || r.Repo == "" || fileExists(folderCreatePath(a.cfg, id)) {
			continue
		}
		live[id] = true
		if a.open[id] != nil {
			if _, err := os.Stat(agentSocketPath(r)); err == nil {
				continue
			}
			// The socket file went with its directory (/run emptied): reopen.
			a.open[id].Close()
			delete(a.open, id)
		}
		ln, err := listenAgent(r)
		if err != nil {
			logger.Warn("agent channel not opened; retried at the next sync", "folder", id, "error", err)
			continue
		}
		a.open[id] = ln
		logger.Info("agent channel open", "folder", id, "socket", agentSocketPath(r), "owner_uid", r.OwnerUID)
		go a.serve(id, ln)
	}
	for id, ln := range a.open {
		if !live[id] {
			ln.Close()
			delete(a.open, id)
			logger.Info("agent channel closed: the folder is gone", "folder", id)
		}
	}
}

func (a *agentChannels) closeAll() {
	if a == nil {
		return
	}
	a.mu.Lock()
	defer a.mu.Unlock()
	for id, ln := range a.open {
		ln.Close()
		delete(a.open, id)
	}
}

// listenAgent makes the folder's socket: mode 0600 for the service, plus an
// ACL entry giving the owner (and only the owner) read and write, which
// connect() needs; the parent directory admits only the owner already.
func listenAgent(r *folderRecord) (*net.UnixListener, error) {
	path := agentSocketPath(r)
	if _, err := os.Stat(r.Parent); err != nil {
		return nil, err
	}
	if err := os.Remove(path); err != nil && !errors.Is(err, os.ErrNotExist) {
		return nil, err
	}
	ln, err := net.ListenUnix("unix", &net.UnixAddr{Name: path, Net: "unix"})
	if err != nil {
		return nil, err
	}
	ln.SetUnlinkOnClose(false)
	if err := os.Chmod(path, 0600); err != nil {
		ln.Close()
		return nil, err
	}
	if out, err := sessionCommand("setfacl", "-m", fmt.Sprintf("u:%d:rw", r.OwnerUID), path).CombinedOutput(); err != nil {
		ln.Close()
		return nil, fmt.Errorf("setfacl on %s: %w: %s", path, err, out)
	}
	return ln, nil
}

func (a *agentChannels) serve(id string, ln *net.UnixListener) {
	for {
		conn, err := ln.AcceptUnix()
		if err != nil {
			if !errors.Is(err, net.ErrClosed) {
				logger.Warn("agent channel accept failed; the channel is reopened at the next sync", "folder", id, "error", err)
				a.mu.Lock()
				if a.open[id] == ln {
					delete(a.open, id)
				}
				a.mu.Unlock()
				ln.Close()
			}
			return
		}
		go a.handle(id, conn)
	}
}

// agentRefusal names the proxy and the folder in every refusal.
func agentRefusal(id, format string, args ...any) error {
	return fmt.Errorf("agent channel of folder %s (proxy in daemon pid %d): %s", id, os.Getpid(), fmt.Sprintf(format, args...))
}

func (a *agentChannels) handle(id string, conn *net.UnixConn) {
	defer conn.Close()
	cfg := a.cfg
	request := newID()[:12]
	cred := peerCred(conn)
	log := logger.With("agent_channel", id, "request", request, "daemon_pid", os.Getpid())
	var req controlRequest
	var folder *folderRecord
	reply := func(r controlReply) {
		r.Request = request
		if folder != nil {
			r.FolderHead = folderHead(folder)
		}
		if r.Error != "" {
			log.Warn("agent request refused", "argv", req.Argv, "exit", r.Exit, "error", r.Error)
		}
		data, _ := json.Marshal(r)
		_ = conn.SetWriteDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))
		_, _ = conn.Write(append(data, '\n'))
	}
	if cred == nil {
		reply(controlReply{Exit: exitUsage, Error: agentRefusal(id, "no peer credentials").Error()})
		return
	}
	cmdline := peerCmdline(cred.Pid)
	log = log.With("peer_uid", cred.Uid, "peer_pid", cred.Pid, "peer_cmdline", cmdline)
	r, err := loadFolder(cfg, id)
	if err != nil {
		reply(controlReply{Exit: exitUsage, Error: agentRefusal(id, "%v", err).Error()})
		return
	}
	if int(cred.Uid) != r.OwnerUID {
		reply(controlReply{Exit: exitUsage, Error: agentRefusal(id, "peer uid %d is not the folder's owner (uid %d)", cred.Uid, r.OwnerUID).Error()})
		return
	}
	folder = r
	unread, why := a.adm.connect(cred.Uid)
	if why != "" {
		reply(controlReply{Exit: exitTempfail, Error: agentRefusal(id, "%s", why).Error()})
		return
	}
	defer unread()
	_ = conn.SetReadDeadline(time.Now().Add(time.Duration(cfg.RequestTimeoutSeconds) * time.Second))
	read, files, err := readRequest(conn)
	req = read
	_ = conn.SetReadDeadline(time.Time{})
	defer func() {
		for _, f := range files {
			f.Close()
		}
	}()
	if err != nil {
		reply(controlReply{Exit: exitUsage, Error: agentRefusal(id, "%v", err).Error()})
		return
	}
	// land, measure, explain and sync carry the client's pack on descriptor 3
	// (agentClient makes it inside the sandbox; ruling F8: the engine takes
	// the client's objects only from these deliveries).
	wantFiles := 3
	if agentNeedsPack(req.Argv) {
		wantFiles = 4
	}
	if len(files) != wantFiles {
		what := "stdin, stdout and stderr"
		if wantFiles == 4 {
			what += " and the commit's pack"
		}
		reply(controlReply{Exit: exitUsage, Error: agentRefusal(id, "this request takes %d descriptors (%s), got %d", wantFiles, what, len(files)).Error()})
		return
	}
	var clientPack *os.File
	if wantFiles == 4 {
		clientPack = files[3]
	}
	argv, extra, err := agentTranslate(cfg, r, request, req.Argv, req.Tips, clientPack)
	if err != nil {
		reply(controlReply{Exit: exitUsage, Error: err.Error()})
		return
	}
	files = append(files[:3], extra...)
	if clientPack != nil {
		clientPack.Close()
	}
	if argv == nil {
		// sync: the delivery was the whole request.
		log.Info("agent request forwarded", "argv", req.Argv, "forwarded", argv, "pack", true)
		reply(controlReply{})
		return
	}
	if err := checkRequest(argv, len(files)-3); err != nil {
		reply(controlReply{Exit: exitUsage, Error: agentRefusal(id, "the translated request is invalid: %v", err).Error()})
		return
	}
	if err := recordAgentRequest(cfg, id, request); err != nil {
		reply(controlReply{Exit: exitFailure, Error: agentRefusal(id, "record the request: %v", err).Error()})
		return
	}
	log.Info("agent request forwarded", "argv", req.Argv, "forwarded", argv, "pack", clientPack != nil)
	runRequest(a.ctx, cfg, a.self, conn, cred, cmdline, request, controlRequest{Argv: argv, Quiet: req.Quiet}, files, log, a.adm, unread, reply)
}

func agentRequestsPath(cfg *Config, id string) string {
	return filepath.Join(cfg.folderStateDir(), id+".requests")
}

// recordAgentRequest appends the request id to the folder's list: explain
// through the channel answers only for these.
func recordAgentRequest(cfg *Config, id, request string) error {
	f, err := os.OpenFile(agentRequestsPath(cfg, id), os.O_WRONLY|os.O_APPEND|os.O_CREATE, 0600)
	if err != nil {
		return err
	}
	defer f.Close()
	_, err = f.WriteString(request + "\n")
	return err
}

func agentRequestKnown(cfg *Config, id, request string) bool {
	data, err := os.ReadFile(agentRequestsPath(cfg, id))
	return err == nil && slices.Contains(strings.Split(string(data), "\n"), request)
}

// agentNeedsPack: land, measure, explain and sync carry the client's pack
// (ruling F8, amendment N1): the objects of the commit they name and of the
// folder's refs, reflogs and index the service does not hold yet, which the
// engine's background jobs read only from such deliveries; these requests
// are where a job waiting for them (a shadow, a deferred rechain) resumes.
// status, ls and undelete never carry one: their cost does not grow with the
// folder's history.
func agentNeedsPack(argv []string) bool {
	return len(argv) >= 1 && slices.Contains([]string{"land", "measure", "explain", "sync"}, argv[0])
}

// maxAgentTips bounds the commits a request names as its pack's tips.
const maxAgentTips = 1024

// agentTranslate turns an agent's request into the control request for its
// folder, with the descriptors the proxy adds (for land and measure, a pack
// the engine made from what it imported out of CLIENTPACK).
// A sync returns no control request (nil argv): its delivery is the whole
// request. REQUEST names the delivery; TIPS are the commits the pack
// completes (controlRequest.Tips).
func agentTranslate(cfg *Config, r *folderRecord, request string, argv []string, tips []string, clientPack *os.File) ([]string, []*os.File, error) {
	id := r.ID
	if len(argv) == 0 {
		return nil, nil, agentRefusal(id, "empty request")
	}
	op, args := argv[0], argv[1:]
	if !slices.Contains(agentChannelOps, op) {
		return nil, nil, agentRefusal(id, "%q is not allowed (allowed: %s); the control socket is not reachable from a folder", clipClient(op), strings.Join(agentChannelOps, " "))
	}
	if r.Repo == "" {
		return nil, nil, agentRefusal(id, "the folder has no repository of its own")
	}
	if len(tips) > maxAgentTips {
		return nil, nil, agentRefusal(id, "%s: %d tips, at most %d", op, len(tips), maxAgentTips)
	}
	for _, t := range tips {
		if !oidPattern.MatchString(t) {
			return nil, nil, agentRefusal(id, "%s: tip %q is not a full commit id", op, clipClient(t))
		}
	}
	if !agentNeedsPack(argv) {
		if clientPack != nil || len(tips) > 0 {
			return nil, nil, agentRefusal(id, "%s carries no pack and no tips", op)
		}
		return agentTranslateNoPack(cfg, r, op, args)
	}
	// A request with a pack runs git only on a git view of its own
	// (service-owned, outside every sandbox; ruling F3), removed when the
	// translation is done: never on the folder's repository, which the client
	// writes. The view borrows no object from that repository: the client's
	// objects are its pack, imported with index-pack --strict into the
	// shadow repository (ruling F8: the engine never reads the agent's object
	// store in place), which the view has as an alternate.
	// The view's name carries this process's pid: a view whose process is
	// dead (a kill skipped the deferred removal) is swept here, by the next
	// request of the folder, and by removeFolder.
	if err := sweepRequestViews(r, false); err != nil {
		return nil, nil, agentRefusal(id, "%s: sweep the git views of killed requests: %v", op, err)
	}
	view := filepath.Join(filepath.Dir(r.gitView()), fmt.Sprintf("%s.request-%d-%s.git", r.ID, os.Getpid(), newID()[:12]))
	defer func() { _ = os.RemoveAll(view) }()
	if _, err := buildFolderGitViewAt(r, view); err != nil {
		return nil, nil, agentRefusal(id, "%s: build the request's git view: %v", op, err)
	}
	if clientPack == nil {
		return nil, nil, agentRefusal(id, "%s: no pack on descriptor 3 (`agent %s` makes it inside the sandbox)", op, op)
	}
	// What the pack delivered is the service's from now on (the jobs read
	// objects only from service-owned repositories), and the jobs that
	// waited for it run: a deferred rechain here, after the import and
	// before the request itself.
	if err := deliverClientPack(r, view, request, clientPack, tips); err != nil {
		return nil, nil, agentRefusal(id, "%s: the client's pack: %v", op, err)
	}
	deliveredToWaiting(cfg, r)
	inRepo := func(oid string) error {
		if !oidPattern.MatchString(oid) {
			return agentRefusal(id, "%s: %q is not a full commit id", op, clipClient(oid))
		}
		if _, err := serviceGitOutput(r, view, "cat-file", "-e", oid+"^{commit}"); err != nil {
			return agentRefusal(id, "%s: commit %s is not in this folder's repository", op, oid)
		}
		return nil
	}
	switch op {
	case "land", "measure":
		if len(args) == 0 {
			return nil, nil, agentRefusal(id, "%s needs a full commit id", op)
		}
		oid := args[0]
		if err := inRepo(oid); err != nil {
			return nil, nil, err
		}
		if op == "measure" && (len(args) < 3 || args[1] != "--") {
			return nil, nil, agentRefusal(id, "measure OID -- COMMAND [ARG...]")
		}
		pack, err := folderPack(r, view, oid)
		if err != nil {
			return nil, nil, agentRefusal(id, "%s: pack commit %s from the request's git view: %v", op, oid, err)
		}
		if op == "land" {
			return append([]string{"land", "-project", r.Project, "-objects-fd", "3", oid}, args[1:]...), []*os.File{pack}, nil
		}
		return append([]string{"exec", "-project", r.Project, "-commit", oid, "-objects-fd", "3"}, args[1:]...), []*os.File{pack}, nil
	case "sync":
		if len(args) != 0 {
			return nil, nil, agentRefusal(id, "sync takes no arguments")
		}
		return nil, nil, nil
	case "explain":
		if len(args) != 1 {
			return nil, nil, agentRefusal(id, "explain takes one key")
		}
		key := args[0]
		switch {
		case oidPattern.MatchString(key):
			if err := inRepo(key); err != nil {
				return nil, nil, err
			}
		case requestIDPattern.MatchString(key):
			if !agentRequestKnown(cfg, id, key) {
				return nil, nil, agentRefusal(id, "explain: request %s did not come through this folder's channel", key)
			}
		default:
			return nil, nil, agentRefusal(id, "explain: a commit of this folder's repository or a request of this channel, not %q", clipClient(key))
		}
		return []string{"explain", key}, nil, nil
	}
	return nil, nil, agentRefusal(id, "%q is not allowed", op)
}

// agentTranslateNoPack: the requests without a pack (status, ls, undelete).
func agentTranslateNoPack(cfg *Config, r *folderRecord, op string, args []string) ([]string, []*os.File, error) {
	id := r.ID
	switch op {
	case "status":
		if len(args) != 0 {
			return nil, nil, agentRefusal(id, "status takes no arguments")
		}
		return []string{"folder", "-op", "status", "-id", id}, nil, nil
	case "ls":
		if len(args) > 1 || len(args) == 1 && args[0] != "-json" {
			return nil, nil, agentRefusal(id, "ls takes only -json")
		}
		return append([]string{"folder", "-op", "ls", "-id", id}, args...), nil, nil
	case "undelete":
		if err := folderPaths(args); err != nil {
			return nil, nil, agentRefusal(id, "undelete: %v", err)
		}
		return append([]string{"folder", "-op", "undelete", "-id", id}, args...), nil, nil
	}
	return nil, nil, agentRefusal(id, "%q is not allowed", op)
}

// folderPack prepares OID's objects from the request's git VIEW as a thin
// pack against the published line (what `land` sends), spooled to an
// unlinked file.
func folderPack(r *folderRecord, view, oid string) (*os.File, error) {
	revs := []string{oid}
	if tip, err := gitOutput(r.Canonical, "rev-parse", "--verify", "--quiet", publishedRef+"^{commit}"); err == nil && oidPattern.MatchString(tip) {
		revs = append(revs, "^"+tip)
	}
	rd, w, err := os.Pipe()
	if err != nil {
		return nil, err
	}
	cmd := serviceGit(r, view, "pack-objects", "--stdout", "--revs", "--thin", "-q")
	cmd.Stdin = strings.NewReader(strings.Join(revs, "\n") + "\n")
	cmd.Stdout = w
	var stderr strings.Builder
	cmd.Stderr = &stderr
	if err := cmd.Start(); err != nil {
		rd.Close()
		w.Close()
		return nil, err
	}
	w.Close()
	return prepared(rd, func() error {
		if err := cmd.Wait(); err != nil {
			return fmt.Errorf("%w: %s", err, strings.TrimSpace(stderr.String()))
		}
		return nil
	}, "objects")
}

// folderPaths: undelete's paths, relative, without "." or ".." components.
var folderPathPattern = regexp.MustCompile(`^[^/\x00-\x1f-][^\x00-\x1f]*$`)

func folderPaths(args []string) error {
	if len(args) > 64 {
		return fmt.Errorf("at most 64 paths, got %d", len(args))
	}
	for _, p := range args {
		if len(p) > 1024 || !folderPathPattern.MatchString(p) {
			return fmt.Errorf("path %q must be relative and must not start with '-'", clipClient(p))
		}
		for _, c := range strings.Split(p, "/") {
			if c == "" || c == "." || c == ".." {
				return fmt.Errorf("path %q has an empty, '.' or '..' component", clipClient(p))
			}
		}
	}
	return nil
}

// ---------------------------------------------------------------- service side

func folderStatus(cfg *Config, uid int, id string) error {
	r, err := loadFolder(cfg, id)
	if err != nil {
		return err
	}
	if err := folderAllowed(r, uid); err != nil {
		return err
	}
	out := folderView(cfg, r)
	entries, err := trashEntries(r)
	if err != nil {
		return err
	}
	out["trash"] = entries
	return json.NewEncoder(os.Stdout).Encode(out)
}

type folderTrashEntry struct {
	Stamp string `json:"stamp"`
	Path  string `json:"path"`
	Bytes int64  `json:"bytes"`
}

// trashEntries lists the folder's trash, newest first: <trash>/<ns>-<seq>/<path>.
func trashEntries(r *folderRecord) ([]folderTrashEntry, error) {
	stamps, err := os.ReadDir(r.trash())
	if errors.Is(err, os.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	var out []folderTrashEntry
	for _, s := range stamps {
		if !s.IsDir() {
			continue
		}
		root := filepath.Join(r.trash(), s.Name())
		_ = filepath.WalkDir(root, func(path string, d os.DirEntry, err error) error {
			if err != nil || d.IsDir() {
				return nil
			}
			info, _ := d.Info()
			rel, _ := filepath.Rel(root, path)
			n := int64(0)
			if info != nil {
				n = info.Size()
			}
			out = append(out, folderTrashEntry{Stamp: s.Name(), Path: rel, Bytes: n})
			return nil
		})
	}
	sort.SliceStable(out, func(i, j int) bool { return stampAfter(out[i].Stamp, out[j].Stamp) })
	return out, nil
}

// stampAfter orders trash stamps <ns>-<seq> newest first.
func stampAfter(a, b string) bool {
	an, as, _ := strings.Cut(a, "-")
	bn, bs, _ := strings.Cut(b, "-")
	ai, _ := strconv.ParseUint(an, 10, 64)
	bi, _ := strconv.ParseUint(bn, 10, 64)
	if ai != bi {
		return ai > bi
	}
	x, _ := strconv.ParseUint(as, 10, 64)
	y, _ := strconv.ParseUint(bs, 10, 64)
	return x > y
}

// folderUndeleteCommand restores files removed from the folder: the newest
// kept version of each PATH (every path in the trash when none is given)
// that the folder does not show now. The tree's mount is stopped, the job
// writes into the upper, and the mount is started again.
func folderUndeleteCommand(cfg *Config, uid int, id string, paths []string) error {
	if err := folderPaths(paths); err != nil {
		return usageError{fmt.Errorf("folder undelete: %w", err)}
	}
	lock, err := lockFolder(cfg, id)
	if err != nil {
		return err
	}
	defer lock.Close()
	r, err := loadFolder(cfg, id)
	if err != nil {
		return err
	}
	if err := folderAllowed(r, uid); err != nil {
		return err
	}
	unit := cfg.folderUnit(r.ID)
	out, err := hostCtl(cfg.folderCtlUnit(r.ID), "/usr/bin/systemctl", "--user", "stop", unit).CombinedOutput()
	if err != nil && !strings.Contains(string(out), "not loaded") {
		return fmt.Errorf("folder %s: stop unit %s: %w: %s", r.ID, unit, err, strings.TrimSpace(string(out)))
	}
	var report map[string]any
	jobErr := folderJob(cfg, r, &folderPending{Op: "undelete", Paths: paths}, &report)
	r.Pending = nil
	if err := saveFolder(cfg, r); err != nil {
		return err
	}
	if err := startFolderMount(cfg, r); err != nil {
		return errors.Join(jobErr, err)
	}
	if jobErr != nil {
		return jobErr
	}
	logger.Info("folder undelete", "folder", id, "restored", report["restored"], "not_in_trash", report["not_in_trash"], "exists", report["exists"])
	return json.NewEncoder(os.Stdout).Encode(report)
}

// folderUndelete is the job's step, on the unmounted upper. A whiteout over
// a lower file is replaced; a path the folder shows (in the upper or in a
// lower) is never overwritten.
func folderUndelete(r *folderRecord) error {
	entries, err := trashEntries(r)
	if err != nil {
		return err
	}
	want := map[string]bool{}
	for _, p := range r.Pending.Paths {
		want[p] = true
	}
	restored, exists, seen := []string{}, []string{}, map[string]bool{}
	for _, e := range entries {
		if seen[e.Path] || len(want) > 0 && !want[e.Path] || e.Path == ".git" {
			continue
		}
		seen[e.Path] = true
		// Every operation below runs on the upper and the trash without following a symlink
		// (ruling F1, folder_safepath.go): the agent shapes its upper.
		vis, err := shown(r, e.Path)
		if err != nil {
			return err
		}
		if vis {
			exists = append(exists, e.Path)
			continue
		}
		if err := removeWhiteoutNoFollow(r.upper(), e.Path); err != nil {
			return err
		}
		src := filepath.Join(e.Stamp, e.Path)
		st, err := lstatNoFollow(r.trash(), src)
		if err != nil {
			return err
		}
		if st.Mode&unix.S_IFMT == unix.S_IFLNK {
			target, err := readlinkNoFollow(r.trash(), src)
			if err != nil {
				return err
			}
			if err := symlinkNoFollow(r.upper(), e.Path, target, 0755); err != nil {
				return err
			}
		} else {
			data, err := readFileNoFollow(r.trash(), src)
			if err != nil {
				return err
			}
			if err := writeFileNoFollow(r.upper(), e.Path, filepath.Base(e.Path)+".undelete", data, st.Mode&0o777,
				time.Unix(st.Mtim.Unix()), 0755); err != nil {
				return err
			}
		}
		restored = append(restored, e.Path)
	}
	missing := []string{}
	for p := range want {
		if !seen[p] {
			missing = append(missing, p)
		}
	}
	sort.Strings(missing)
	return json.NewEncoder(os.Stdout).Encode(map[string]any{"restored": restored, "exists": exists, "not_in_trash": missing})
}

// shown: whether the folder shows PATH (upper first, then the lowers top
// first; a whiteout hides what is below).
func shown(r *folderRecord, rel string) (bool, error) {
	parent, base := filepath.Dir(rel), filepath.Base(rel)
	for _, layer := range append([]string{r.upper()}, r.Lowers...) {
		st, err := lstatNoFollow(layer, rel)
		if err == nil {
			return !(st.Mode&unix.S_IFMT == unix.S_IFCHR && st.Rdev == 0), nil
		}
		var refused *refusedPathError
		if errors.As(err, &refused) && layer == r.upper() {
			return false, err // a symlink of the agent on the way: the undelete would pass it
		}
		if _, err := lstatNoFollow(layer, filepath.Join(parent, ".wh."+base)); err == nil {
			return false, nil
		}
	}
	return false, nil
}

func isWhiteout(st os.FileInfo) bool {
	if st.Mode()&os.ModeCharDevice == 0 {
		return false
	}
	sys, ok := st.Sys().(*syscall.Stat_t) // os.Lstat's, not unix.Stat_t
	return ok && sys.Rdev == 0
}

func removeWhiteoutNoFollow(upper, rel string) error {
	if st, err := lstatNoFollow(upper, rel); err == nil && st.Mode&unix.S_IFMT == unix.S_IFCHR && st.Rdev == 0 {
		if err := removeNoFollow(upper, rel); err != nil {
			return err
		}
	}
	return removeNoFollow(upper, filepath.Join(filepath.Dir(rel), ".wh."+filepath.Base(rel)))
}

// ---------------------------------------------------------------- client

// agentClient is `agent OP ...`, run inside a folder's sandbox: one request
// to the folder's agent channel ($BUILD_SNAPSHOTTER_AGENT, default
// /run/agent.sock). A revision of land, measure and explain is resolved in
// the folder's repository (the current directory) first.
func agentClient(ctx context.Context, args []string) error {
	flags := flag.NewFlagSet("agent", flag.ContinueOnError)
	if err := flags.Parse(args); err != nil {
		return usageError{err}
	}
	args = flags.Args()
	if len(args) == 0 {
		return usageError{errors.New("usage: agent land REV [ARG...] | measure REV -- CMD... | sync | status | ls [-json] | explain KEY | undelete [PATH...]")}
	}
	if (args[0] == "land" || args[0] == "measure" || args[0] == "explain") && len(args) > 1 &&
		!oidPattern.MatchString(args[1]) && !requestIDPattern.MatchString(args[1]) {
		oid, err := gitOutput("", "rev-parse", "--verify", args[1]+"^{commit}")
		if err != nil {
			return err
		}
		args = append([]string{args[0], oid}, args[2:]...)
	}
	path := os.Getenv(agentEnv)
	if path == "" {
		path = "/run/agent.sock"
	}
	os.Setenv(controlEnv, path)
	gitDir, gerr := gitOutput("", "rev-parse", "--absolute-git-dir")
	inRepo := gerr == nil && gitDir != ""
	request := controlRequest{Argv: args}
	var extra []*os.File
	if agentNeedsPack(args) {
		var pack *os.File
		var err error
		if !inRepo {
			// Not in a repository (a request from outside the folder): the
			// request still carries a pack, an empty one.
			pack, err = emptyClientPack()
		} else {
			pack, request.Tips, err = clientDelivery(gitDir, args)
		}
		if err != nil {
			return err
		}
		defer pack.Close()
		extra = append(extra, pack)
	}
	reply, err := callRequestReply(ctx, request, os.Stdin, os.Stdout, os.Stderr, extra...)
	if err != nil {
		return err
	}
	if inRepo {
		// The folder's head as the service holds it: the next pack leaves out
		// what it reaches. A failure to record it only makes the next pack
		// larger.
		_ = os.WriteFile(filepath.Join(gitDir, clientHeadFile), []byte(strings.Join(reply.FolderHead, "\n")+"\n"), 0644)
	}
	return statusError(reply.Exit)
}

// clientHeadFile: in the folder's repository, the folder's head the service
// named in its last reply (controlReply.FolderHead).
const clientHeadFile = "overlayfs-pipeline-folder-head"

// clientDelivery makes, inside the sandbox, the pack a request carries and
// the tips it completes: the objects of the commit the request names and of
// the folder's refs, reflogs and staged blobs (ruling F8: the engine's background
// jobs read the folder's git state from these deliveries only), less what
// the folder's head the service last named reaches (amendment N1: a second
// sync in a row sends an empty pack). Only what the folder's repository
// holds itself (--local leaves out what it borrows from the canonical
// objects); the engine imports it with index-pack --strict and never reads
// this repository's objects.
func clientDelivery(gitDir string, args []string) (*os.File, []string, error) {
	var tips []string
	if out, err := gitOutput("", "rev-list", "--no-walk", "--all", "--reflog"); err == nil {
		tips = strings.Fields(out)
	}
	if len(tips) > 1 {
		out, err := gitOutput("", append([]string{"merge-base", "--independent"}, tips...)...)
		if err != nil {
			return nil, nil, err
		}
		tips = strings.Fields(out)
	}
	// The commit the request names goes into the pack as it is (pack-objects
	// stops on one this repository does not hold), and is a tip only when it
	// is not one already.
	if (args[0] == "land" || args[0] == "measure" || args[0] == "explain") && len(args) > 1 && oidPattern.MatchString(args[1]) &&
		!slices.Contains(tips, args[1]) {
		tips = append(tips, args[1])
	}
	if len(tips) > maxAgentTips {
		tips = nil // the service records no head: the next pack is whole again
	}
	revs := append([]string{}, tips...)
	if data, err := os.ReadFile(filepath.Join(gitDir, clientHeadFile)); err == nil {
		// Only the head commits this repository has (it may have dropped
		// some): a missing one would stop pack-objects.
		have := heldCommits(func(a ...string) *exec.Cmd { return sessionCommand("git", a...) }, strings.Fields(string(data)))
		for _, h := range have {
			revs = append(revs, "^"+h)
		}
	}
	revs = append(revs, stagedBlobs()...)
	rd, w, err := os.Pipe()
	if err != nil {
		return nil, nil, err
	}
	cmd := sessionCommand("git", "pack-objects", "--stdout", "--revs", "--local", "-q")
	cmd.Stdin = strings.NewReader(strings.Join(revs, "\n") + "\n")
	cmd.Stdout, cmd.Stderr = w, os.Stderr
	if err := cmd.Start(); err != nil {
		rd.Close()
		w.Close()
		return nil, nil, err
	}
	w.Close()
	pack, err := prepared(rd, cmd.Wait, "objects")
	return pack, tips, err
}

// stagedBlobs: the blobs of the index that differ from HEAD's tree (every
// blob of the index when HEAD is unborn), those the repository has. Named
// one by one rather than with --indexed-objects: a `^head` line excludes
// what the head reaches from the commits' walk but not from the index's
// objects, so --indexed-objects re-sent every indexed blob (measured: a second
// sync in a row delivered 357 bytes); the engine reads the index's blobs only
// (folder_rechain.py recover_index_blobs), never the index's cached trees.
func stagedBlobs() []string {
	var oids []string
	// Quiet: an unborn HEAD is the case below, not an error.
	if out, err := sessionCommand("git", "diff-index", "--cached", "--no-renames", "--no-abbrev", "HEAD").Output(); err == nil {
		for _, l := range strings.Split(string(out), "\n") {
			f := strings.Fields(l)
			if len(f) >= 4 && f[1] != "160000" && strings.Trim(f[3], "0") != "" {
				oids = append(oids, f[3])
			}
		}
	} else if out, err := gitOutput("", "ls-files", "-s"); err == nil {
		for _, l := range strings.Split(out, "\n") {
			if f := strings.Fields(l); len(f) >= 2 && f[0] != "160000" {
				oids = append(oids, f[1])
			}
		}
	}
	if len(oids) == 0 {
		return nil
	}
	// An intent-to-add entry names a blob the repository need not have.
	cmd := sessionCommand("git", "cat-file", "--batch-check=%(objectname) %(objecttype)")
	cmd.Stdin = strings.NewReader(strings.Join(oids, "\n") + "\n")
	out, err := cmd.Output()
	if err != nil {
		return nil
	}
	var have []string
	for _, l := range strings.Split(string(out), "\n") {
		if f := strings.Fields(l); len(f) == 2 && f[1] == "blob" {
			have = append(have, f[0])
		}
	}
	return have
}

const agentEnv = "BUILD_SNAPSHOTTER_AGENT"

// deliveredMarker: a file in the shadow repository a delivered pack touches
// (folderStamp notes it, so a shadow waiting for objects is retried).
const deliveredMarker = "overlayfs-pipeline-delivered"

// deliveryKeep: the content of the .keep file of the newest delivered pack.
const deliveryKeep = "overlayfs-pipeline: the client's newest delivery\n"

// lockShadowObjects takes the shadow repository's objects lock (a request
// adding a delivered pack, the shadow job collecting). removeShadowRepo
// unlinks the file while holding it, so after the (unbounded) flock the
// locked inode is checked to be the one at the path, and the lock is taken
// again on the new file when it is not.
func lockShadowObjects(repo string) (*os.File, error) {
	path := repo + ".objects-lock"
	for {
		f, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR|unix.O_CLOEXEC, 0600)
		if err != nil {
			return nil, err
		}
		if err := unix.Flock(int(f.Fd()), unix.LOCK_EX); err != nil {
			f.Close()
			return nil, err
		}
		var held, current unix.Stat_t
		if unix.Fstat(int(f.Fd()), &held) == nil && unix.Stat(path, &current) == nil && held.Ino == current.Ino {
			return f, nil
		}
		f.Close()
	}
}

// shadowCapError: a delivered pack refused because it would take the
// folder's shadow repository over its cap (amendment N1). Nothing of the
// pack is kept; a sync may send a smaller pack, a land fails with this.
type shadowCapError struct {
	repo                       string
	held, added, received, cap uint64
	whole                      bool
}

func (e *shadowCapError) Error() string {
	got := fmt.Sprintf("%d bytes the shadow does not have yet (of a %d-byte pack)", e.added, e.received)
	if !e.whole {
		got = fmt.Sprintf("a pack of more than %d bytes, larger than the whole cap (the rest was not read)", e.received-1)
	}
	return fmt.Sprintf("refused by the shadow repository's cap: %s holds %d bytes, this delivery brings %s, the cap is %d bytes (the folder's max_upper_bytes); nothing of it was kept",
		e.repo, e.held, got, e.cap)
}

// folderHeadFile: in the shadow repository, the commits of the folder whose
// objects the service holds (the tips of the deliveries), one per line.
const folderHeadFile = "overlayfs-pipeline-folder-head"

// deliverClientPack takes PACK, the objects the client packed inside its
// sandbox, into the folder's shadow repository (service-owned, outside every
// sandbox; ruling F8): it is streamed into a file in that repository, never
// held in memory whole, and only up to the room the repository's cap leaves;
// `git index-pack --strict` checks it there object by object, with VIEW's
// objects (the canonical repository, the objects sent at create, the shadow
// repository) completing every link; then it becomes one of the
// repository's packs. A pack that would take the repository over its cap is
// refused whole (shadowCapError) and the refusal is logged with its numbers.
// TIPS, the commits the pack completes, become the folder's head (those the
// view then holds). The repository's objects lock is held throughout, so
// two deliveries and the shadow's collection never overlap and the cap
// holds against their sum.
func deliverClientPack(r *folderRecord, view, request string, pack *os.File, tips []string) error {
	repo := r.shadowRepo()
	if err := ensureShadowRepo(r); err != nil {
		return err
	}
	lock, err := lockShadowObjects(repo)
	if err != nil {
		return err
	}
	defer lock.Close()
	if err := sweepDeliveryLeftovers(repo); err != nil {
		return err
	}
	if _, err := pack.Seek(0, 0); err != nil && !errors.Is(err, syscall.ESPIPE) {
		return err
	}
	limit := r.shadowCap()
	held := dirBytes(repo)
	// The pack is received into a fresh, empty object directory beside the
	// repository's own (N1b): only the objects the shadow lacks are charged
	// to its cap, so a blob a shadow already recorded is never paid twice.
	// The pack file itself is bounded by the whole cap while it streams in.
	tmpObj := filepath.Join(repo, "incoming-"+request)
	defer os.RemoveAll(tmpObj)
	if err := os.MkdirAll(filepath.Join(tmpObj, "pack"), 0700); err != nil {
		return err
	}
	tmp := filepath.Join(tmpObj, "pack", "incoming.pack")
	tmpBase := strings.TrimSuffix(tmp, ".pack")
	f, err := os.OpenFile(tmp, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0600)
	if err != nil {
		return err
	}
	n, err := io.Copy(f, io.LimitReader(pack, int64(limit)+1))
	if cerr := f.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		return fmt.Errorf("receive the pack into %s: %w", tmp, err)
	}
	refuse := func(added uint64, whole bool) error {
		e := &shadowCapError{repo: repo, held: held, added: added, received: uint64(n), cap: limit, whole: whole}
		logger.Warn("agent channel: delivered pack refused by the shadow repository's cap", "folder", r.ID, "request", request,
			"owner_uid", r.OwnerUID, "repo", repo, "held_bytes", held, "new_bytes", added, "received_bytes", n, "whole", whole, "cap", limit)
		return e
	}
	if uint64(n) > limit {
		return refuse(uint64(n), false)
	}
	empty, err := emptyPackFile(tmp)
	if err != nil {
		return err
	}
	var added uint64
	if !empty {
		// Strict import first: nothing unverified ever enters the shadow.
		cmd := serviceGit(r, view, "index-pack", "--strict", "-o", tmpBase+".idx", tmp)
		var stdout, stderr strings.Builder
		cmd.Stdout, cmd.Stderr = &stdout, &stderr
		if err := cmd.Run(); err != nil {
			return fmt.Errorf("git index-pack --strict: %w: %s", err, strings.TrimSpace(stderr.String()))
		}
		fields := strings.Fields(stdout.String())
		if len(fields) == 0 || !oidPattern.MatchString(fields[len(fields)-1]) {
			return fmt.Errorf("git index-pack --strict printed no pack name: %q", stdout.String())
		}
		fresh, total, err := shadowMissingObjects(r, repo, tmpBase+".idx")
		if err != nil {
			return err
		}
		if len(fresh) > 0 {
			// Every object new: the received pack is kept as indexed.
			name, src := fields[len(fields)-1], tmpBase
			added = dirBytes(filepath.Join(tmpObj, "pack"))
			if len(fresh) < total {
				// Pack exactly the objects the shadow lacks, from the temp
				// directory alone, and charge the files that would be kept.
				if err := os.Rename(tmp, filepath.Join(tmpObj, "pack", "pack-in.pack")); err != nil {
					return err
				}
				for _, ext := range []string{".idx", ".rev"} {
					if fileExists(tmpBase + ext) {
						if err := os.Rename(tmpBase+ext, filepath.Join(tmpObj, "pack", "pack-in"+ext)); err != nil {
							return err
						}
					}
				}
				out := filepath.Join(tmpObj, "out")
				if err := os.MkdirAll(out, 0700); err != nil {
					return err
				}
				po := serviceGit(r, repo, "pack-objects", "-q", filepath.Join(out, "pack"))
				po.Env = append(po.Env, "GIT_OBJECT_DIRECTORY="+tmpObj, "GIT_ALTERNATE_OBJECT_DIRECTORIES=")
				po.Stdin = strings.NewReader(strings.Join(fresh, "\n") + "\n")
				var poOut, poErr strings.Builder
				po.Stdout, po.Stderr = &poOut, &poErr
				if err := po.Run(); err != nil {
					return fmt.Errorf("git pack-objects of %d new objects: %w: %s", len(fresh), err, strings.TrimSpace(poErr.String()))
				}
				name = strings.TrimSpace(poOut.String())
				if !oidPattern.MatchString(name) {
					return fmt.Errorf("git pack-objects printed no pack name: %q", poOut.String())
				}
				added = dirBytes(out)
				src = filepath.Join(out, "pack-"+name)
			}
			if held+added > limit {
				return refuse(added, true)
			}
			dst := filepath.Join(repo, "objects", "pack")
			if err := os.MkdirAll(dst, 0700); err != nil {
				return err
			}
			// The delivery is kept whole (a .keep file: the shadow's collection,
			// repack -a -d, neither repacks nor deletes it) until a shadow
			// records the folder's state (folderShadowJob drops the keeps then):
			// a pack holds only what the service lacked, so a shadow refused for
			// its cap, which collects what no ref reaches, must not drop it
			// (measured: s5_shadow_cap_refused found the stash undelivered after
			// such a collection).
			base := filepath.Join(dst, "pack-"+name)
			if !fileExists(base + ".idx") {
				if err := os.WriteFile(base+".keep", []byte(deliveryKeep), 0600); err != nil {
					return err
				}
				// The index last: git uses a pack once its .idx exists.
				for _, ext := range []string{".pack", ".rev", ".idx"} {
					if fileExists(src + ext) {
						if err := os.Rename(src+ext, base+ext); err != nil {
							return err
						}
					}
				}
			}
		}
		marker := filepath.Join(repo, deliveredMarker)
		if err := os.WriteFile(marker, []byte(time.Now().UTC().Format(time.RFC3339Nano)+"\n"), 0600); err != nil {
			return err
		}
	}
	logger.Info("agent channel: pack delivered", "folder", r.ID, "request", request, "bytes", n, "new_bytes", added, "empty", empty,
		"shadow_bytes", dirBytes(repo), "cap", limit)
	held2 := heldCommits(func(args ...string) *exec.Cmd { return serviceGit(r, view, args...) }, tips)
	return writeAtomic(filepath.Join(repo, folderHeadFile), []byte(strings.Join(held2, "\n")+"\n"))
}

// emptyPackFile: whether the pack file at PATH holds no object (its header's
// count is zero).
func emptyPackFile(path string) (bool, error) {
	f, err := os.Open(path)
	if err != nil {
		return false, err
	}
	defer f.Close()
	hdr := make([]byte, 12)
	if _, err := io.ReadFull(f, hdr); err != nil {
		return false, fmt.Errorf("the pack %s has no header: %w", path, err)
	}
	return string(hdr[:4]) == "PACK" && hdr[8] == 0 && hdr[9] == 0 && hdr[10] == 0 && hdr[11] == 0, nil
}

// heldCommits: those of OIDS that are commits in the repository GIT runs on.
func heldCommits(git func(args ...string) *exec.Cmd, oids []string) []string {
	if len(oids) == 0 {
		return nil
	}
	cmd := git("cat-file", "--batch-check=%(objectname) %(objecttype)")
	cmd.Stdin = strings.NewReader(strings.Join(oids, "\n") + "\n")
	out, err := cmd.Output()
	if err != nil {
		return nil
	}
	var held []string
	for _, l := range strings.Split(string(out), "\n") {
		if f := strings.Fields(l); len(f) == 2 && f[1] == "commit" && oidPattern.MatchString(f[0]) {
			held = append(held, f[0])
		}
	}
	return held
}

// folderHead: the folder's head as the reply names it, the recorded tips the
// shadow repository still holds (its collection drops what no ref reaches).
func folderHead(r *folderRecord) []string {
	repo := r.shadowRepo()
	data, err := os.ReadFile(filepath.Join(repo, folderHeadFile))
	if err != nil {
		return nil
	}
	return heldCommits(func(args ...string) *exec.Cmd { return shadowGit(repo, args...) }, strings.Fields(string(data)))
}

// dropDeliveryKeeps removes the .keep files of delivered packs: a shadow just
// recorded the folder's state, whose refs now reach what they held.
func dropDeliveryKeeps(repo string) error {
	lock, err := lockShadowObjects(repo)
	if err != nil {
		return err
	}
	defer lock.Close()
	keeps, _ := filepath.Glob(filepath.Join(repo, "objects", "pack", "pack-*.keep"))
	for _, k := range keeps {
		if data, err := os.ReadFile(k); err == nil && string(data) == deliveryKeep {
			if err := os.Remove(k); err != nil {
				return err
			}
		}
	}
	return nil
}

// deliveredToWaiting runs, after a pack was delivered, the jobs of folder R
// that waited for objects (ruling F8): a deferred rechain is performed now,
// inside this request (`folder -op rechain`, as the service, which takes the
// folder's lock), and a waiting shadow is retried by the folder pass (the
// delivered marker moved the folder's stamp).
func deliveredToWaiting(cfg *Config, r *folderRecord) {
	if r.WaitingRechain != nil {
		self, err := os.Executable()
		if err == nil {
			cmd := sessionCommand(self, "folder", "-config", cfg.path, "-op", "rechain", "-id", r.ID, "-base", r.WaitingRechain.Base)
			cmd.Env = scrubEnv(os.Environ())
			out, err := cmd.CombinedOutput()
			if err != nil {
				logger.Warn("folder: the deferred rechain failed inside the request; it stays deferred", "folder", r.ID,
					"base", r.WaitingRechain.Base, "error", err, "output", tail(strings.TrimSpace(string(out)), 2000))
			} else {
				logger.Info("folder: the deferred rechain was performed inside the request", "folder", r.ID, "base", r.WaitingRechain.Base)
			}
		}
	}
	if r.Waiting != nil {
		kickFolderPass()
	}
}

// emptyClientPack: a git pack of no objects (header PACK, version 2, count 0, its
// SHA-1), as an unlinked temporary file.
// O_TMPFILE: the file never has a name, so a kill leaves nothing in the
// sandbox's TMPDIR (CreateTemp + Remove left the file when killed between).
func emptyClientPack() (*os.File, error) {
	hdr := []byte{'P', 'A', 'C', 'K', 0, 0, 0, 2, 0, 0, 0, 0}
	sum := sha1.Sum(hdr)
	fd, err := unix.Open(os.TempDir(), unix.O_TMPFILE|unix.O_RDWR|unix.O_CLOEXEC, 0600)
	if err != nil {
		return nil, fmt.Errorf("agent: an unnamed temporary file in %s (O_TMPFILE): %w", os.TempDir(), err)
	}
	f := os.NewFile(uintptr(fd), "empty-pack")
	if _, err := f.Write(append(hdr, sum[:]...)); err != nil {
		f.Close()
		return nil, err
	}
	if _, err := f.Seek(0, 0); err != nil {
		f.Close()
		return nil, err
	}
	return f, nil
}

// shadowMissingObjects: the objects listed in the pack index IDX that the
// shadow repository REPO (with the folder's alternates) does not hold, and
// how many objects the index lists.
func shadowMissingObjects(r *folderRecord, repo, idx string) ([]string, int, error) {
	f, err := os.Open(idx)
	if err != nil {
		return nil, 0, err
	}
	defer f.Close()
	si := serviceGit(r, repo, "show-index")
	si.Stdin = f
	listing, err := si.Output()
	if err != nil {
		return nil, 0, fmt.Errorf("git show-index %s: %w", idx, err)
	}
	var oids []string
	for _, line := range strings.Split(string(listing), "\n") {
		if fl := strings.Fields(line); len(fl) >= 2 {
			oids = append(oids, fl[1])
		}
	}
	if len(oids) == 0 {
		return nil, 0, nil
	}
	bc := serviceGit(r, repo, "cat-file", "--batch-check=%(objectname)")
	bc.Stdin = strings.NewReader(strings.Join(oids, "\n") + "\n")
	var stderr strings.Builder
	bc.Stderr = &stderr
	out, err := bc.Output()
	if err != nil {
		return nil, 0, fmt.Errorf("git cat-file --batch-check in %s: %w: %s", repo, err, strings.TrimSpace(stderr.String()))
	}
	var missing []string
	for _, line := range strings.Split(string(out), "\n") {
		if fl := strings.Fields(line); len(fl) == 2 && fl[1] == "missing" {
			missing = append(missing, fl[0])
		}
	}
	return missing, len(oids), nil
}

// sweepRequestViews removes the folder's request git views
// (<id>.request-<pid>-<rand>.git, agentTranslate) whose process is dead, or
// all of them when ALL (the folder is being removed). A view of the old name
// without a pid is a dead one too.
func sweepRequestViews(r *folderRecord, all bool) error {
	views, err := filepath.Glob(filepath.Join(filepath.Dir(r.gitView()), r.ID+".request-*.git"))
	if err != nil {
		return err
	}
	for _, v := range views {
		rest := strings.TrimPrefix(filepath.Base(v), r.ID+".request-")
		pidText, _, _ := strings.Cut(rest, "-")
		if pid, perr := strconv.Atoi(pidText); !all && perr == nil && processAlive(pid) {
			continue
		}
		if err := os.RemoveAll(v); err != nil {
			return err
		}
	}
	return nil
}

// sweepDeliveryLeftovers removes, with the shadow repository's objects lock
// held (no delivery or collection runs), what a killed deliverClientPack or
// keepPlanObjects left: incoming-<request> directories, a delivery's pack
// files whose .idx never came (its .keep is written first, the .idx last), and
// writeAtomic temporaries (.<name>-<digits>) in the object directories.
func sweepDeliveryLeftovers(repo string) error {
	incoming, _ := filepath.Glob(filepath.Join(repo, "incoming-*"))
	for _, dir := range incoming {
		if err := os.RemoveAll(dir); err != nil {
			return err
		}
	}
	keeps, _ := filepath.Glob(filepath.Join(repo, "objects", "pack", "pack-*.keep"))
	for _, k := range keeps {
		base := strings.TrimSuffix(k, ".keep")
		if data, err := os.ReadFile(k); err != nil || string(data) != deliveryKeep || fileExists(base+".idx") {
			continue
		}
		for _, ext := range []string{".pack", ".rev", ".keep"} {
			if err := os.Remove(base + ext); err != nil && !errors.Is(err, os.ErrNotExist) {
				return err
			}
		}
	}
	// Only the engine's own temporaries: writeAtomic's ".<base>-<digits>"
	// (copyObjects into the shadow, always under this lock). Git writes into
	// the same directories without this lock (the shadow's pack-objects in
	// folder_rechain.py, folder_gitstate.py's commit-tree, hash-object), its
	// temporaries named tmp_obj_*, tmp_pack_*, tmp_idx_*, tmp_rev_* (strace,
	// slices/folder-final-landing): the name, not the lock, keeps a live git
	// write from being swept, so the pattern is exactly writeAtomic's
	// (atomicTempName) and nothing broader (TestSweepSparesGitTemporaries).
	temps, _ := filepath.Glob(filepath.Join(repo, "objects", "*", ".*-*"))
	for _, t := range temps {
		if !atomicTempName(filepath.Base(t)) {
			continue
		}
		if err := os.Remove(t); err != nil && !errors.Is(err, os.ErrNotExist) {
			return err
		}
	}
	return nil
}

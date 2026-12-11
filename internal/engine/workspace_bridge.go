package engine

// The bridge: the unit's main process for one container (W1 workspace-spec
// slice S3). `up` starts it, leases the container's folders on its pid and
// writes "go" into a fifo; the bridge waits for that, re-leases the folders on
// its own pid (the same pid: `up` leased the unit's MainPID) and renews them,
// appends the Workspace mounts to the native document, starts bwrap with that
// document, reports READY to `up` and waits for the sandbox. A stop signal
// terminates the sandbox and is reported as 128 + the signal; the leases are
// dropped when the sandbox has ended.
//
// The handshake keeps the files the Python client used, so a unit or a
// sandbox started by it is found where this code looks: <runtime>/NAME.go
// (fifo), NAME.ready (the start report) and NAME.yml (the document handed to
// bwrap; the .yml suffix is what makes the CLI read it as a document rather
// than run it as a command).

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"

	"golang.org/x/sys/unix"
)

// workspaceBridgeArgs parses the hidden `run-container --up-pid PID [--bwrap BIN] NAME`
// (it was called `bridge` before the engine split; the name says what the
// unit's main process is).
func workspaceBridgeArgs(ctx context.Context, args []string) error {
	fs := flag.NewFlagSet("workspace run-container", flag.ContinueOnError)
	fs.SetOutput(os.Stderr)
	upPid := fs.Int("up-pid", 0, "the pid of the up that started this bridge")
	bwrap := fs.String("bwrap", "", "the bwrap executable (default $BWRAP_BIN, then bin/bwrap of the release, else bwrap)")
	if err := fs.Parse(args); err != nil {
		return usageError{err}
	}
	if fs.NArg() != 1 || *upPid <= 0 {
		return usageError{errors.New("workspace run-container needs --up-pid PID and one container name")}
	}
	return workspaceBridge(ctx, fs.Arg(0), *upPid, workspaceBwrapBin(*bwrap))
}

// workspaceBridge holds the container's folders on its own pid, binds them, and
// runs the sandbox until it ends.
func workspaceBridge(ctx context.Context, name string, upPid int, bwrapBin string) error {
	rec, err := loadWorkspaceRecord(name)
	if err != nil {
		return err
	}
	if rec == nil || rec.UID != os.Getuid() {
		return fmt.Errorf("workspace: bridge %s: no record of this caller", name)
	}
	// The service this container belongs to: the one its up recorded. The unit's environment is the user
	// manager's and may name another (or none), and the default socket need not be this instance's.
	if rec.ControlSocket != "" {
		os.Setenv(controlEnv, rec.ControlSocket)
	}
	if err := workspaceWaitGo(ctx, name, upPid); err != nil {
		return err
	}

	label := "workspace:" + name
	var held []*workspaceLeaseHold
	defer func() {
		for i := len(held) - 1; i >= 0; i-- {
			held[i].release()
		}
	}()
	for _, a := range rec.Attachments {
		h, err := workspaceHoldFolder(ctx, a.Folder, label)
		if err != nil {
			return err
		}
		held = append(held, h)
	}

	dir, err := workspaceRuntimeDir()
	if err != nil {
		return err
	}
	runFile := filepath.Join(dir, name+".yml")
	ready := filepath.Join(dir, name+".ready")
	defer removeIfExists(runFile)

	document, err := workspaceRunDocument(ctx, rec, name)
	if err != nil {
		return err
	}
	if err := os.WriteFile(runFile, append(document, '\n'), 0600); err != nil {
		return fmt.Errorf("workspace: bridge %s: writing %s: %w", name, runFile, err)
	}
	return workspaceRunSandbox(ctx, bwrapBin, runFile, ready)
}

// workspaceWaitGo blocks until `up` has leased the folders on this pid (it
// writes "go" into the fifo), and gives up when `up` is gone.
func workspaceWaitGo(ctx context.Context, name string, upPid int) error {
	dir, err := workspaceRuntimeDir()
	if err != nil {
		return err
	}
	fifo := filepath.Join(dir, name+".go")
	fd, err := unix.Open(fifo, unix.O_RDONLY|unix.O_NONBLOCK|unix.O_CLOEXEC, 0)
	if err != nil {
		return fmt.Errorf("workspace: bridge %s: the handshake fifo %s: %w", name, fifo, err)
	}
	defer unix.Close(fd)
	pidfd, err := unix.PidfdOpen(upPid, 0)
	if err != nil {
		return fmt.Errorf("workspace: bridge %s: workspace up (pid %d) is gone before the start", name, upPid)
	}
	defer unix.Close(pidfd)

	buf := make([]byte, 16)
	var seen []byte
	fds := []unix.PollFd{{Fd: int32(fd), Events: unix.POLLIN}, {Fd: int32(pidfd), Events: unix.POLLIN}}
	for {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		if _, err := unix.Poll(fds, 1000); err != nil && err != unix.EINTR {
			return fmt.Errorf("workspace: bridge %s: waiting for the start: %w", name, err)
		}
		if fds[1].Revents != 0 {
			return fmt.Errorf("workspace: bridge %s: workspace up (pid %d) exited before it released the start", name, upPid)
		}
		if fds[0].Revents&unix.POLLIN != 0 {
			n, rerr := unix.Read(fd, buf)
			if n > 0 {
				seen = append(seen, buf[:n]...)
				if strings.HasPrefix(string(seen), "go\n") {
					return nil
				}
			}
			if rerr != nil && rerr != unix.EAGAIN {
				return fmt.Errorf("workspace: bridge %s: the handshake fifo: %w", name, rerr)
			}
		}
	}
}

// workspaceLeaseHold is one folder leased by this bridge: the lease itself and
// the renewal `up`'s lease (taken on this pid) needs while the sandbox runs.
type workspaceLeaseHold struct {
	ctx    context.Context
	folder string
	label  string
	stop   chan struct{}
	done   chan struct{}
}

// workspaceHoldFolder leases FOLDER on this pid: a folder leased by another
// live holder is refused by the service, and a thread re-leases at a third of
// the lease's idle_seconds while the bridge lives.
func workspaceHoldFolder(ctx context.Context, folder, label string) (*workspaceLeaseHold, error) {
	idle, err := workspaceLeaseNow(ctx, folder, label)
	if err != nil {
		return nil, err
	}
	h := &workspaceLeaseHold{ctx: ctx, folder: folder, label: label, stop: make(chan struct{}), done: make(chan struct{})}
	if idle > 0 {
		every := time.Duration(idle / 3 * float64(time.Second))
		if every < 500*time.Millisecond {
			every = 500 * time.Millisecond
		}
		go func() {
			defer close(h.done)
			ticker := time.NewTicker(every)
			defer ticker.Stop()
			for {
				select {
				case <-h.stop:
					return
				case <-ctx.Done():
					return
				case <-ticker.C:
					if _, err := workspaceLeaseNow(ctx, folder, label); err != nil {
						fmt.Fprintf(os.Stderr, "workspace: folder %s: lease renewal failed: %v\n", folder, err)
					}
				}
			}
		}()
	} else {
		close(h.done)
	}
	return h, nil
}

// workspaceLeaseNow leases (or renews) FOLDER on this pid and returns the
// lease's idle_seconds.
func workspaceLeaseNow(ctx context.Context, folder, label string) (float64, error) {
	raw, err := workspaceService(ctx, "lease", "-id", folder, "-pid", strconv.Itoa(os.Getpid()), "-label", label, "-json")
	if err != nil {
		return 0, fmt.Errorf("workspace: folder %s: lease refused: %w", folder, err)
	}
	var out struct {
		Lease struct {
			Idle float64 `json:"idle_seconds"`
		} `json:"lease"`
	}
	if err := json.Unmarshal(raw, &out); err != nil {
		return 0, fmt.Errorf("workspace: folder %s: the lease reply: %w", folder, err)
	}
	return out.Lease.Idle, nil
}

// release stops the renewal and drops the lease.
func (h *workspaceLeaseHold) release() {
	close(h.stop)
	<-h.done
	if _, _, err := workspaceCall(context.Background(), []string{"folder", "-op", "unlease", "-id", h.folder, "-pid", strconv.Itoa(os.Getpid())}); err != nil {
		fmt.Fprintf(os.Stderr, "workspace: folder %s: unlease: %v\n", h.folder, err)
	}
}

// workspaceRunView is what the bridge reads of a `folder ls --json` entry: the
// mount to bind at the attachment's target, the lease it holds, and the
// repository mounts the folder's gitfile names.
type workspaceRunView struct {
	ID        string                `json:"id"`
	Mount     string                `json:"mount"`
	Lease     *workspaceFolderLease `json:"lease"`
	Repo      string                `json:"repo"`
	RepoMount string                `json:"repo_mount"`
	GitStore  struct {
		Source string `json:"source"`
		Target string `json:"target"`
	} `json:"git_store"`
}

// workspaceRunViews: the caller's folders by id, with the fields the bridge
// binds (workspaceFolderView, workspace.go, carries the subset `down` needs).
func workspaceRunViews(ctx context.Context) (map[string]*workspaceRunView, error) {
	raw, err := workspaceService(ctx, "ls", "-json")
	if err != nil {
		return nil, err
	}
	var list struct {
		Folders []*workspaceRunView `json:"folders"`
	}
	if err := json.Unmarshal(raw, &list); err != nil {
		return nil, err
	}
	byID := map[string]*workspaceRunView{}
	for _, f := range list.Folders {
		byID[f.ID] = f
	}
	return byID, nil
}

// workspaceRunDocument is the recorded native document with the Workspace
// mounts appended: every attachment's folder is bound at its target, the
// worktree that owns the chdir also gets its repository and the read-only
// /git-store objects, and every cache's socket is bound read-only at its
// target. TestWorkspaceRunDocument checks the document it builds.
func workspaceRunDocument(ctx context.Context, rec *workspaceRecord, name string) ([]byte, error) {
	doc := map[string]any{}
	if len(rec.Native) > 0 {
		if err := json.Unmarshal(rec.Native, &doc); err != nil {
			return nil, fmt.Errorf("workspace: bridge %s: the recorded native document: %w", name, err)
		}
	}
	options, _ := doc["options"].([]any)

	views, err := workspaceRunViews(ctx)
	if err != nil {
		return nil, err
	}
	for _, a := range rec.Attachments {
		v := views[a.Folder]
		if v == nil || v.Mount == "" {
			return nil, fmt.Errorf("workspace: bridge %s: %s %s: folder %s has no mount", name, a.kind(), a.BaseName(), a.Folder)
		}
		if v.Lease == nil || v.Lease.PID != os.Getpid() || !v.Lease.Live {
			return nil, fmt.Errorf("workspace: bridge %s: folder %s is not leased by this bridge: %+v", name, a.Folder, v.Lease)
		}
		options = append(options, map[string]any{"bind": []any{v.Mount, a.Target}})
	}

	// The folder's gitfile names its protected repository at an absolute path;
	// its alternates use the single /git-store mount. With several git bases,
	// that mount is supplied for the worktree containing the initial directory.
	// Only a GIT attachment has one: an overlay folder (overlays:) carries no
	// repository, so it is bound as its upper's mount alone, with no git bind.
	if worktree := workspaceGitWorktree(gitAttachments(rec.Attachments), options); worktree != nil {
		v := views[worktree.Folder]
		repo, store := v.Repo, v.GitStore
		objects := store.Target + "/objects"
		if repo == "" || store.Source == "" || store.Target == "" || v.RepoMount == "" {
			return nil, fmt.Errorf("workspace: bridge %s: folder %s names no repository mount", name, worktree.Folder)
		}
		for _, a := range gitAttachments(rec.Attachments) {
			for _, dest := range []string{repo, objects} {
				if dest == a.Target || strings.HasPrefix(dest, a.Target+"/") || strings.HasPrefix(a.Target, dest+"/") {
					return nil, fmt.Errorf("workspace: bridge %s: git %s overlaps a managed Git mount", name, a.Git)
				}
			}
		}
		options = append(options,
			map[string]any{"bind": []any{v.RepoMount, repo}},
			map[string]any{"ro-bind": []any{filepath.Join(store.Source, "objects"), objects}})
	}

	for _, c := range rec.Caches {
		sock, err := workspaceCacheSocket(c.Cache, "bridge "+name)
		if err != nil {
			return nil, err
		}
		if sock != c.Socket {
			return nil, fmt.Errorf("workspace: bridge %s: cache %s now names another socket than at up", name, c.Cache)
		}
		// Only the socket itself: the service's directory and data stay
		// outside the container. ro-bind keeps the target from being
		// replaced; it does not limit what clients send.
		options = append(options, map[string]any{"ro-bind": []any{c.Socket, c.Target}})
	}

	doc["options"] = options
	return json.Marshal(doc)
}

// workspaceGitWorktree is the git attachment whose target contains the
// document's last chdir: the only one when there is one git base, else the one
// the chdir names, and none when the chdir names no git base. Its argument is
// gitAttachments, never the whole attachment list: with one git base beside an
// overlay base the old "the only one" rule picked the OVERLAY (git) attachment,
// and the repository bind, its gitfile check and /git-store went to a folder
// that has none, leaving the git base without its repository (measured: a
// container with overlays: + gits: got its overlay folder mounted and no git
// bind, a stray /a/git-store in the sandbox, and the bridge refused
// "/a/.git names no repository" once a client ran git there).
func workspaceGitWorktree(attachments []workspaceAttachment, options []any) *workspaceAttachment {
	chdir := ""
	for _, op := range options {
		m, ok := op.(map[string]any)
		if !ok {
			continue
		}
		if args, ok := m["chdir"].([]any); ok && len(args) > 0 {
			if s, ok := args[0].(string); ok {
				chdir = s
			}
		}
	}
	normalized := filepath.Clean(chdir)
	for i := range attachments {
		a := &attachments[i]
		if len(attachments) == 1 || normalized == a.Target || strings.HasPrefix(normalized, a.Target+"/") {
			return a
		}
	}
	return nil
}

// gitAttachments is the attachments that are git bases: the ones whose folder
// has a repository and gets the repository and /git-store binds. An overlay
// folder is bound at its target and nothing else.
func gitAttachments(attachments []workspaceAttachment) []workspaceAttachment {
	var out []workspaceAttachment
	for _, a := range attachments {
		if a.kind() == attachmentGit {
			out = append(out, a)
		}
	}
	return out
}

// workspaceRunSandbox starts bwrap with the run document, reports READY once it
// runs, and waits for it; the exit status is the sandbox's, or 128 + N when the
// bridge was stopped by signal N.
func workspaceRunSandbox(ctx context.Context, bwrapBin, runFile, ready string) error {
	cmd := exec.Command(bwrapBin, runFile)
	// The sandbox is a session leader of its own: a terminal signal reaches
	// the sandbox's foreground job, not something it shares with the bridge
	// (spawn_test.go's TestSpawnsLeadSessions is the rule this follows).
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	cmd.Stdin, cmd.Stdout, cmd.Stderr = os.Stdin, os.Stdout, os.Stderr

	// SIGINT belongs to the job in the sandbox, not to the bridge: it is
	// ignored here (a Ctrl-C at a terminal reaches the sandbox directly).
	signal.Ignore(syscall.SIGINT)
	defer signal.Reset(syscall.SIGINT)
	sigs := make(chan os.Signal, 1)
	signal.Notify(sigs, syscall.SIGTERM, syscall.SIGHUP)
	defer signal.Stop(sigs)

	if err := cmd.Start(); err != nil {
		return fmt.Errorf("workspace: spawning %s: %w", bwrapBin, err)
	}
	if err := os.WriteFile(ready, []byte(fmt.Sprintf("%d\n", os.Getpid())), 0600); err != nil {
		_ = cmd.Process.Kill()
		_ = cmd.Wait()
		return fmt.Errorf("workspace: reporting READY in %s: %w", ready, err)
	}

	wait := make(chan error, 1)
	go func() { wait <- cmd.Wait() }()

	var stopped syscall.Signal
	stop := func(s syscall.Signal) {
		if stopped == 0 {
			stopped = s
		}
		_ = cmd.Process.Signal(syscall.SIGTERM)
	}
	for {
		select {
		case s := <-sigs:
			if sig, ok := s.(syscall.Signal); ok {
				stop(sig)
			}
		case <-ctx.Done():
			// main cancels on SIGTERM and Ctrl-C: a stop of the unit, which
			// must take the sandbox with it.
			stop(syscall.SIGTERM)
		case err := <-wait:
			if stopped != 0 {
				return exitStatus(128 + int(stopped))
			}
			if err == nil {
				return exitStatus(0)
			}
			var exit *exec.ExitError
			if errors.As(err, &exit) {
				return exitStatus(exit.ExitCode())
			}
			return err
		}
	}
}
